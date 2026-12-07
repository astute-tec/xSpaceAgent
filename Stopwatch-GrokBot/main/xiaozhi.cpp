/* WiFi + 小智问答实现（异步 job 协议 + Agent 阶段 → 表情联动） */
#include "xiaozhi.h"

#include <cstring>
#include <cstdio>
#include "esp_log.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_netif.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "cJSON.h"

#include "mic.h"

namespace {
constexpr const char *TAG = "xiaozhi";

// ==== 改这里：家里 WiFi 与中继 ====
constexpr const char *kWifiSsid = "Astute";
constexpr const char *kWifiPass = "zh123456";
constexpr const char *kAskBase = "http://192.168.3.194:8787/v1/ask";
constexpr const char *kUploadBase = "http://192.168.3.194:8787/v1/upload";
constexpr const char *kToken =
    "f9b6936cb9a48b94efe5eca73d92e4e4a753eb59001dc50d";

SemaphoreHandle_t s_wifi_sem = nullptr;
volatile bool s_wifi_got_ip = false;
volatile bool s_wifi_failed = false;
volatile bool s_connecting = false;
volatile bool s_wifi_started = false;

void wifi_event_cb(void *, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        s_wifi_got_ip = true;
        s_connecting = false;
        xSemaphoreGive(s_wifi_sem);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (!s_wifi_got_ip) {
            s_wifi_failed = true;
            s_connecting = false;
            xSemaphoreGive(s_wifi_sem);
        }
        esp_wifi_connect();
    }
}
}  // namespace


// =================== 周围 WiFi 扫描（供设置页展示） ===================
// 同步扫描；返回数量，结果按 RSSI 降序。需要 WiFi 已初始化。
int xiaozhi_wifi_scan(char names[][33], int *rssi, int max)
{
    if (!s_wifi_started) return -1;
    wifi_scan_config_t sc = {};
    sc.show_hidden = false;
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) return -1;
    uint16_t n = 0;
    wifi_ap_record_t recs[16];
    if (esp_wifi_scan_get_ap_records(&n, recs) != ESP_OK) return 0;
    // 按 RSSI 降序排序（简单冒泡）
    for (uint16_t i = 0; i + 1 < n; ++i) {
        for (uint16_t j = 0; j + 1 < n - i; ++j) {
            if (recs[j].rssi < recs[j + 1].rssi) {
                wifi_ap_record_t tmp = recs[j];
                recs[j] = recs[j + 1];
                recs[j + 1] = tmp;
            }
        }
    }
    int cnt = 0;
    for (uint16_t i = 0; i < n && cnt < max; ++i) {
        snprintf(names[cnt], 33, "%s", recs[i].ssid);
        rssi[cnt] = recs[i].rssi;
        ++cnt;
    }
    return cnt;
}

bool net_init()
{
    if (s_wifi_sem == nullptr) {
        s_wifi_sem = xSemaphoreCreateBinary();
    }
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_cb, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_cb, nullptr));

    wifi_config_t wifi_config = {};
    strncpy((char *)wifi_config.sta.ssid, kWifiSsid, sizeof(wifi_config.sta.ssid) - 1);
    if (kWifiPass[0]) {
        strncpy((char *)wifi_config.sta.password, kWifiPass, sizeof(wifi_config.sta.password) - 1);
    }
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    s_connecting = true;
    ESP_ERROR_CHECK(esp_wifi_start());
    s_wifi_started = true;

    if (xSemaphoreTake(s_wifi_sem, pdMS_TO_TICKS(30000)) == pdTRUE && s_wifi_got_ip) {
        ESP_LOGI(TAG, "wifi ready");
        return true;
    }
    ESP_LOGE(TAG, "wifi connect failed");
    return false;
}

bool net_ready() { return s_wifi_got_ip; }

// ============ Agent 阶段 → 表情回调 ============
// xiaozhi.h 里的枚举：0=received 1=transcribing 2=tangseng 3=fallback 4=tts
void ask_set_stage_callback(void (*cb)(int stage));

namespace {
void (*s_stage_cb)(int) = nullptr;
}

void ask_set_stage_callback(void (*cb)(int stage))
{
    s_stage_cb = cb;
}

namespace {

char g_job[40] = {0};
volatile bool s_ask_cancel = false;   // 下面键取消
char g_last_answer[192] = "";          // 最近回答文字

// 查询 job 状态；返回 -1 失败，0 进行中；stage_out 是阶段（收到/转写/唐僧/降级/合成）
int poll_job(int *stage_out, bool *stream_ready, char *answer, size_t answer_len)
{
    char url[160];
    snprintf(url, sizeof(url), "%s/%s", kAskBase, g_job);
    esp_http_client_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = url;
    cfg.method = HTTP_METHOD_GET;
    cfg.timeout_ms = 8000;
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return -1;
    char auth[128];
    snprintf(auth, sizeof(auth), "Bearer %s", kToken);
    esp_http_client_set_header(cli, "Authorization", auth);
    esp_http_client_set_header(cli, "X-Ask-Status", "1");
    esp_http_client_open(cli, 0);
    esp_http_client_fetch_headers(cli);
    int status = esp_http_client_get_status_code(cli);
    if (status != 202) {
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        return -1;
    }
    char body[1024] = {0};
    int n = esp_http_client_read_response(cli, body, sizeof(body) - 1);
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    if (n <= 0) return -1;
    cJSON *json = cJSON_Parse(body);
    if (!json) return -1;
    const cJSON *stage = cJSON_GetObjectItem(json, "stage");
    const cJSON *ready = cJSON_GetObjectItem(json, "stream_ready");
    const cJSON *ans = cJSON_GetObjectItem(json, "answer");
    const cJSON *state = cJSON_GetObjectItem(json, "state");
    int ret = 0;
    if (cJSON_IsString(state) && strcmp(state->valuestring, "done") == 0) ret = 1;
    if (stage_out && cJSON_IsString(stage)) {
        if (!strcmp(stage->valuestring, "transcribing")) *stage_out = 1;
        else if (!strcmp(stage->valuestring, "tangseng")) *stage_out = 2;
        else if (!strcmp(stage->valuestring, "fallback")) *stage_out = 3;
        else if (!strcmp(stage->valuestring, "tts")) *stage_out = 4;
        else *stage_out = 0;
    }
    if (stream_ready) *stream_ready = cJSON_IsTrue(ready);
    if (answer && cJSON_IsString(ans)) snprintf(answer, answer_len, "%s", ans->valuestring);
    cJSON_Delete(json);
    return ret;
}

}  // namespace

bool ask_submit_and_play(const uint8_t *pcm, size_t len)
{
    if (!s_wifi_got_ip || pcm == nullptr || len == 0) return false;

    // WAV 头：16kHz 单声道 16bit
    size_t total = 44 + len;
    uint8_t *wav = static_cast<uint8_t *>(malloc(total));
    if (wav == nullptr) return false;
    uint32_t file_len = static_cast<uint32_t>(total - 8);
    uint32_t dlen = static_cast<uint32_t>(len);
    memcpy(wav, "RIFF", 4);
    memcpy(wav + 4, &file_len, 4);
    memcpy(wav + 8, "WAVEfmt ", 8);
    uint32_t fmt = 16;
    memcpy(wav + 16, &fmt, 4);
    uint16_t pcmf = 1, ch = 1, bits = 16;
    memcpy(wav + 20, &pcmf, 2);
    memcpy(wav + 22, &ch, 2);
    uint32_t rate = 16000;
    memcpy(wav + 24, &rate, 4);
    uint32_t byterate = 16000 * 2;
    memcpy(wav + 28, &byterate, 4);
    uint16_t align = 2;
    memcpy(wav + 32, &align, 2);
    memcpy(wav + 34, &bits, 2);
    memcpy(wav + 36, "data", 4);
    memcpy(wav + 40, &dlen, 4);
    memcpy(wav + 44, pcm, len);

    // POST /v1/ask with X-Async-Response=1 → 202 + job id
    esp_http_client_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = kAskBase;
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = 30000;
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (cli == nullptr) {
        free(wav);
        return false;
    }
    char auth[128];
    snprintf(auth, sizeof(auth), "Bearer %s", kToken);
    esp_http_client_set_header(cli, "Authorization", auth);
    esp_http_client_set_header(cli, "Content-Type", "audio/wav");
    esp_http_client_set_header(cli, "X-Async-Response", "1");
    esp_http_client_set_header(cli, "X-Stream-Audio", "1");
    esp_http_client_open(cli, (int)total);
    int sent = 0;
    while (sent < (int)total) {
        int part = total - sent < 4096 ? total - sent : 4096;
        int wrote = esp_http_client_write(cli, (const char *)wav + sent, part);
        if (wrote <= 0) break;
        sent += wrote;
    }
    free(wav);
    if (sent != (int)total) {
        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        return false;
    }
    esp_http_client_fetch_headers(cli);
    int status = esp_http_client_get_status_code(cli);
    char body[256] = {0};
    esp_http_client_read_response(cli, body, sizeof(body) - 1);
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    if (status != 202) {
        ESP_LOGW(TAG, "ask submit http=%d", status);
        return false;
    }
    cJSON *json = cJSON_Parse(body);
    const cJSON *ok = cJSON_GetObjectItem(json, "ok");
    const cJSON *job = cJSON_GetObjectItem(json, "job");
    bool valid = cJSON_IsTrue(ok) && cJSON_IsString(job);
    if (valid) snprintf(g_job, sizeof(g_job), "%s", job->valuestring);
    cJSON_Delete(json);
    if (!valid) return false;
    ESP_LOGI(TAG, "job=%s", g_job);

    // 轮询：每个阶段回调 → 上层切表情
    int last_stage = -1;
    bool stream_ready = false;
    char answer[384];
    int64_t deadline = esp_timer_get_time() / 1000 + 180000;  // 3 分钟
    while (esp_timer_get_time() / 1000 < deadline) {
        if (s_ask_cancel) { s_ask_cancel = false; ESP_LOGI(TAG, "ask cancelled by user"); return false; }
        vTaskDelay(pdMS_TO_TICKS(700));
        int stage = 0;
        int ret = poll_job(&stage, &stream_ready, answer, sizeof(answer));
        if (ret < 0) {
            ESP_LOGW(TAG, "poll failed");
            return false;
        }
        if (stage != last_stage && s_stage_cb) {
            s_stage_cb(stage);
            last_stage = stage;
        }
        if (ret == 1 && stream_ready) break;
    }
    if (!stream_ready) return false;
    // 记录回答文字（供跑马灯显示）
    if (answer[0]) {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
        snprintf(g_last_answer, sizeof(g_last_answer), "%s", answer);
#pragma GCC diagnostic pop
    }

    // GET /v1/ask/{job}/audio 流式播放（16k 单声道 WAV）
    char url[160];
    snprintf(url, sizeof(url), "%s/%s/audio", kAskBase, g_job);
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = url;
    cfg.method = HTTP_METHOD_GET;
    cfg.timeout_ms = 60000;
    cli = esp_http_client_init(&cfg);
    if (!cli) return false;
    snprintf(auth, sizeof(auth), "Bearer %s", kToken);
    esp_http_client_set_header(cli, "Authorization", auth);
    esp_http_client_open(cli, 0);
    esp_http_client_fetch_headers(cli);
    status = esp_http_client_get_status_code(cli);
    ESP_LOGI(TAG, "audio http=%d", status);
    bool played = false;
    if (status == 200) {
        mic_set_playback_vol(90);
        static uint8_t buf[4096];
        // 跳过 WAV 头 44 字节（如果服务端返回 WAV）
        int skipped = 0;
        while (skipped < 44) {
            int n = esp_http_client_read(cli, (char *)buf, 44 - skipped);
            if (n <= 0) break;
            skipped += n;
        }
        while (true) {
            int n = esp_http_client_read(cli, (char *)buf, sizeof(buf));
            if (n < 0) break;
            if (n == 0) { played = true; break; }
            if (mic_play(buf, n) != n) break;
        }
        mic_set_playback_vol(0);
        played = true;
    }
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    return played;
}

// 常态监听：把一段 16k 单声道 PCM 上传给唐僧（不等待回答）
bool monitor_upload(const uint8_t *pcm, size_t len)
{
    if (!s_wifi_got_ip || pcm == nullptr || len < 1000) return false;
    size_t total = 44 + len;
    uint8_t *wav = static_cast<uint8_t *>(malloc(total));
    if (wav == nullptr) return false;
    uint32_t file_len = static_cast<uint32_t>(total - 8);
    uint32_t dlen = static_cast<uint32_t>(len);
    memcpy(wav, "RIFF", 4);
    memcpy(wav + 4, &file_len, 4);
    memcpy(wav + 8, "WAVEfmt ", 8);
    uint32_t fmt = 16;
    memcpy(wav + 16, &fmt, 4);
    uint16_t pcmf = 1, ch = 1, bits = 16;
    memcpy(wav + 20, &pcmf, 2);
    memcpy(wav + 22, &ch, 2);
    uint32_t rate = 16000;
    memcpy(wav + 24, &rate, 4);
    uint32_t byterate = 32000;
    memcpy(wav + 28, &byterate, 4);
    uint16_t align = 2;
    memcpy(wav + 32, &align, 2);
    memcpy(wav + 34, &bits, 2);
    memcpy(wav + 36, "data", 4);
    memcpy(wav + 40, &dlen, 4);
    memcpy(wav + 44, pcm, len);

    esp_http_client_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = kUploadBase;
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = 30000;
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) { free(wav); return false; }
    char auth[128];
    snprintf(auth, sizeof(auth), "Bearer %s", kToken);
    esp_http_client_set_header(cli, "Authorization", auth);
    esp_http_client_set_header(cli, "Content-Type", "audio/wav");
    esp_http_client_open(cli, (int)total);
    int sent = 0;
    while (sent < (int)total) {
        int part = total - sent < 4096 ? total - sent : 4096;
        int wrote = esp_http_client_write(cli, (const char *)wav + sent, part);
        if (wrote <= 0) break;
        sent += wrote;
    }
    free(wav);
    esp_http_client_fetch_headers(cli);
    int status = esp_http_client_get_status_code(cli);
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    ESP_LOGI(TAG, "monitor upload http=%d bytes=%d", status, sent);
    return status == 202 || status == 200;
}

// 取消在途问答（下面键）
void ask_cancel_current()
{
    s_ask_cancel = true;
}

// 最近一次回答的文字
const char *ask_last_answer()
{
    return g_last_answer;
}

// =================== 设置菜单用的 WiFi 记忆列表 ===================
// 记忆格式与 xSpaceAgent 固件一致（NVS "wifi" 命名空间），
// 所以两边固件互通保存过的网络。
bool xiaozhi_wifi_list(char names[][33], int max)
{
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READONLY, &h) != ESP_OK) return 0;
    uint8_t n = 0;
    nvs_get_u8(h, "n", &n);
    int cnt = 0;
    for (int i = 0; i < n && cnt < max; ++i) {
        char key[12], ss[33] = {0};
        snprintf(key, sizeof(key), "s%d", i);
        size_t ls = sizeof(ss);
        if (nvs_get_str(h, key, ss, &ls) == ESP_OK && ss[0]) {
            snprintf(names[cnt], 33, "%s", ss);
            ++cnt;
        }
    }
    nvs_close(h);
    return cnt;
}


bool xiaozhi_wifi_connect_ssid(const char *ssid, const char *password)
{
    if (!ssid || !ssid[0]) return false;
    // 保存到 NVS 记忆列表（append，最多 4 条）
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READWRITE, &h) == ESP_OK) {
        uint8_t n = 0;
        nvs_get_u8(h, "n", &n);
        // 已存在同名则更新密码
        int found = -1;
        for (int i = 0; i < n; ++i) {
            char key[12], ss[33] = {0};
            snprintf(key, sizeof(key), "s%d", i);
            size_t ls = sizeof(ss);
            if (nvs_get_str(h, key, ss, &ls) == ESP_OK && strcmp(ss, ssid) == 0) { found = i; break; }
        }
        if (found < 0 && n < 4) { found = n; ++n; nvs_set_u8(h, "n", n); }
        if (found >= 0) {
            char key[12];
            snprintf(key, sizeof(key), "s%d", found);
            nvs_set_str(h, key, ssid);
            snprintf(key, sizeof(key), "p%d", found);
            nvs_set_str(h, key, password ? password : "");
            nvs_commit(h);
        }
        nvs_close(h);
    }
    // 应用并连接
    s_wifi_got_ip = false;
    s_connecting = true;
    wifi_config_t wc = {};
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-truncation"
    strncpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid) - 1);
    wc.sta.ssid[sizeof(wc.sta.ssid) - 1] = 0;
    strncpy((char *)wc.sta.password, password ? password : "", sizeof(wc.sta.password) - 1);
    wc.sta.password[sizeof(wc.sta.password) - 1] = 0;
#pragma GCC diagnostic pop
    esp_wifi_disconnect();
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    esp_wifi_connect();
    ESP_LOGI(TAG, "connect to ssid: %s", ssid);
    return true;
}

bool xiaozhi_wifi_connect_idx(int idx)
{
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READONLY, &h) != ESP_OK) return false;
    char key[12], ss[33] = {0}, pp[65] = {0};
    snprintf(key, sizeof(key), "s%d", idx);
    size_t ls = sizeof(ss);
    bool ok = false;
    if (nvs_get_str(h, key, ss, &ls) == ESP_OK && ss[0]) {
        snprintf(key, sizeof(key), "p%d", idx);
        size_t lp = sizeof(pp);
        nvs_get_str(h, key, pp, &lp);
        s_wifi_got_ip = false;
        s_connecting = true;
        wifi_config_t wc = {};
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-truncation"
        strncpy((char *)wc.sta.ssid, ss, sizeof(wc.sta.ssid) - 1);
        wc.sta.ssid[sizeof(wc.sta.ssid) - 1] = 0;
        strncpy((char *)wc.sta.password, pp, sizeof(wc.sta.password) - 1);
        wc.sta.password[sizeof(wc.sta.password) - 1] = 0;
#pragma GCC diagnostic pop
        esp_wifi_disconnect();
        esp_wifi_set_config(WIFI_IF_STA, &wc);
        esp_wifi_connect();
        ESP_LOGI(TAG, "connect saved wifi #%d: %s", idx, ss);
        ok = true;
    }
    nvs_close(h);
    return ok;
}

const char *xiaozhi_wifi_current() { return kWifiSsid; }

int xiaozhi_wifi_status()
{
    if (s_wifi_got_ip) return 2;
    if (s_connecting) return 1;
    if (s_wifi_failed) return 3;
    return 0;
}

const char *xiaozhi_wifi_target() { return kWifiSsid; }
