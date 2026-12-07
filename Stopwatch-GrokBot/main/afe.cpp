/*
 * 音频前端（AFE）：单麦降噪 + AGC + 唤醒词"你好小智"
 * 移植自 xSpaceAgent 固件 afe.c（已在该板验证）。
 *
 *   feed 任务：esp_codec_dev_read 读 ES7210 → 取左声道 → AFE
 *   fetch 任务：esp_afe_sr_v1.fetch → 增强后单声道 → 唤醒检测 → 环形队列
 *
 * GrokBot 侧 mic_read() 保留给"无声直采"路径（未用），实际录音走 afe_read。
 */
#include "afe.h"

#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/ringbuf.h"
#include "esp_log.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_afe_config.h"
#include "esp_nsn_models.h"
#include "model_path.h"
#include "esp_codec_dev.h"

#include "mic.h"

#include "esp_codec_dev.h"

extern esp_codec_dev_handle_t mic_input_dev();   // mic.cpp
extern "C" void recorder_ask_wake(void);          // main.cpp

namespace {
constexpr const char *TAG = "afe";

esp_afe_sr_iface_t *s_afe;
esp_afe_sr_data_t *s_afe_data;
RingbufHandle_t s_ring;
SemaphoreHandle_t s_reset_done;
volatile bool s_running = false;
volatile bool s_ready = false;
volatile bool s_reset_requested = false;
volatile uint32_t s_overflows = 0;

constexpr int RING_SIZE = 16000 * 2;   /* ~1 秒最新音频 */


void drain_output_ring()
{
    if (!s_ring) return;
    for (;;) {
        size_t item_size = 0;
        void *item = xRingbufferReceiveUpTo(s_ring, &item_size, 0, RING_SIZE);
        if (!item) break;
        vRingbufferReturnItem(s_ring, item);
    }
}

void feed_task(void *arg)
{
    const int chunk = s_afe->get_feed_chunksize(s_afe_data);
    int16_t *stereo = (int16_t *)heap_caps_malloc(chunk * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int16_t *mono = (int16_t *)heap_caps_malloc(chunk * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!stereo || !mono) {
        ESP_LOGE(TAG, "feed buf no mem");
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "feed ready: chunk=%d (2ch 取左声道)", chunk);
    for (;;) {
        int rc = esp_codec_dev_read(mic_input_dev(), stereo, chunk * 2 * sizeof(int16_t));
        if (rc != ESP_CODEC_DEV_OK) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        for (int f = 0; f < chunk; f++) mono[f] = stereo[f * 2];
        s_afe->feed(s_afe_data, mono);
    }
}

void fetch_task(void *arg)
{
    while (s_running) {
        if (s_reset_requested) {
            s_reset_requested = false;
            drain_output_ring();
            s_afe->reset_buffer(s_afe_data);
            drain_output_ring();
            xSemaphoreGive(s_reset_done);
            continue;
        }
        afe_fetch_result_t *res = s_afe->fetch(s_afe_data);
        if (!res || res->ret_value != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        // 唤醒检测
        if (res->wakeup_state == WAKENET_DETECTED) {
            ESP_LOGI(TAG, "WAKE WORD detected (你好小智)");
            recorder_ask_wake();
}
        // 增强后单声道入环形队列
        if (xRingbufferSend(s_ring, res->data, res->data_size, 0) != pdTRUE) {
            size_t old_size = 0;
            void *old = xRingbufferReceiveUpTo(s_ring, &old_size, 0, res->data_size);
            if (old) vRingbufferReturnItem(s_ring, old);
            uint32_t overflows = s_overflows + 1;
            s_overflows = overflows;
            if (xRingbufferSend(s_ring, res->data, res->data_size, 0) != pdTRUE &&
                (overflows % 100) == 1) {
                ESP_LOGW(TAG, "output ring full overflow=%lu", (unsigned long)s_overflows);
            }
        }
    }
    vTaskDelete(NULL);
}
}  // namespace

bool afe_is_ready() { return s_ready; }

bool afe_reset_output(uint32_t timeout_ms)
{
    if (!s_ready || !s_reset_done) return false;
    while (xSemaphoreTake(s_reset_done, 0) == pdTRUE) {}
    s_reset_requested = true;
    return xSemaphoreTake(s_reset_done, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

bool afe_read(int16_t *dest, int byte_count)
{
    if (!s_ready || !s_ring || !dest || byte_count <= 0) return false;
    size_t need = (size_t)byte_count;
    size_t got = 0;
    int wait = 0;
    while (got < need && wait < 4000) {
        size_t item_size;
        uint8_t *data = (uint8_t *)xRingbufferReceiveUpTo(s_ring, &item_size,
                                                          pdMS_TO_TICKS(50), need - got);
        if (data) {
            memcpy((uint8_t *)dest + got, data, item_size);
            vRingbufferReturnItem(s_ring, data);
            got += item_size;
        } else {
            wait += 50;
        }
    }
    if (got < need) {
        memset((uint8_t *)dest + got, 0, need - got);
    }
    return got == need;
}

esp_err_t afe_init()
{
    srmodel_list_t *models = esp_srmodel_init("model");
    char *wake_model = models ? esp_srmodel_filter(models, "wn", "nihaoxiaozhi") : NULL;
    ESP_LOGI(TAG, "wake model=%s", wake_model ? wake_model : "(missing)");

    afe_config_t *cfg = afe_config_init("M", models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
    if (!cfg) {
        ESP_LOGE(TAG, "afe_config_init failed");
        return ESP_FAIL;
    }
    cfg->aec_init = false;
    cfg->wakenet_init = wake_model != NULL;
    cfg->wakenet_model_name = wake_model;
    cfg->ns_init = false;
    cfg->vad_init = false;
    cfg->agc_init = true;
    cfg->agc_compression_gain_db = 12;

    s_afe = (esp_afe_sr_iface_t *)esp_afe_handle_from_config(cfg);
    s_afe_data = s_afe->create_from_config(cfg);
    if (!s_afe_data) {
        ESP_LOGE(TAG, "afe create failed");
        return ESP_FAIL;
    }
    s_ring = xRingbufferCreate(RING_SIZE, RINGBUF_TYPE_BYTEBUF);
    if (!s_ring) return ESP_ERR_NO_MEM;
    s_reset_done = xSemaphoreCreateBinary();
    if (!s_reset_done) return ESP_ERR_NO_MEM;
    s_running = true;
    if (xTaskCreatePinnedToCore(feed_task, "afe_feed", 4096, NULL, 8, NULL, 0) != pdPASS)
        return ESP_FAIL;
    if (xTaskCreatePinnedToCore(fetch_task, "afe_fetch", 8192, NULL, 10, NULL, 1) != pdPASS)
        return ESP_FAIL;
    s_ready = true;
    ESP_LOGI(TAG, "AFE ready: mono+ns+agc+wakenet, ring=%d bytes", RING_SIZE);
    return ESP_OK;
}
