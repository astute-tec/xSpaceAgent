/*
 * 音频（Waveshare ESP32-S3-Touch-AMOLED-1.75C）：
 *  - I2S 双工：TX(标准双声道 16kHz) + RX(TDM 4 槽 16kHz)
 *  - ES8311(DAC) 输出，PA = GPIO46
 *  - ES7210(ADC) 4 麦 TDM，增益 30dB
 *  与 xSpaceAgent 固件 mic.c 相同的拓扑，引脚同 board.h。
 */
#include "mic.h"

#include <string.h>
#include "esp_log.h"
#include "driver/i2s_std.h"
#include "driver/i2s_tdm.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "board.h"

// ---- Waveshare 1.75C 音频引脚（与 xSpaceAgent board.h 相同）----
#define AUDIO_MCLK GPIO_NUM_16
#define AUDIO_BCLK GPIO_NUM_9
#define AUDIO_WS   GPIO_NUM_45
#define AUDIO_DIN  GPIO_NUM_10
#define AUDIO_DOUT GPIO_NUM_8
#define AUDIO_PA   GPIO_NUM_46

namespace {
constexpr const char *TAG = "mic";
constexpr int kSampleRate = 16000;

i2s_chan_handle_t s_tx = nullptr;
i2s_chan_handle_t s_rx = nullptr;
esp_codec_dev_handle_t s_out = nullptr;
esp_codec_dev_handle_t s_in = nullptr;
}  // namespace

int mic_init()
{
    if (s_out && s_in) return ESP_OK;

    /* 1. I2S 双工通道 */
    i2s_chan_config_t chan_cfg =
        I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &s_tx, &s_rx));

    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = kSampleRate,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
            .bclk_div = 8,
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = I2S_STD_SLOT_BOTH,
            .ws_width = I2S_DATA_BIT_WIDTH_16BIT,
            .ws_pol = false,
            .bit_shift = true,
            .left_align = true,
            .big_endian = false,
            .bit_order_lsb = false,
        },
        .gpio_cfg = {
            .mclk = AUDIO_MCLK,
            .bclk = AUDIO_BCLK,
            .ws = AUDIO_WS,
            .dout = AUDIO_DOUT,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {.mclk_inv = false, .bclk_inv = false, .ws_inv = false},
        },
    };

    i2s_tdm_config_t tdm_cfg = {
        .clk_cfg = {
            .sample_rate_hz = kSampleRate,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
            .bclk_div = 8,
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = (i2s_tdm_slot_mask_t)(I2S_TDM_SLOT0 | I2S_TDM_SLOT1 |
                                               I2S_TDM_SLOT2 | I2S_TDM_SLOT3),
            .ws_width = I2S_TDM_AUTO_WS_WIDTH,
            .ws_pol = false,
            .bit_shift = true,
            .left_align = false,
            .big_endian = false,
            .bit_order_lsb = false,
            .skip_mask = false,
            .total_slot = I2S_TDM_AUTO_SLOT_NUM,
        },
        .gpio_cfg = {
            .mclk = AUDIO_MCLK,
            .bclk = AUDIO_BCLK,
            .ws = AUDIO_WS,
            .dout = I2S_GPIO_UNUSED,
            .din = AUDIO_DIN,
            .invert_flags = {.mclk_inv = false, .bclk_inv = false, .ws_inv = false},
        },
    };

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_tx, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_init_tdm_mode(s_rx, &tdm_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(s_tx));
    ESP_ERROR_CHECK(i2s_channel_enable(s_rx));
    ESP_LOGI(TAG, "duplex channels ready");

    /* 2. 数据/控制接口 */
    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = I2S_NUM_0,
        .rx_handle = s_rx,
        .tx_handle = s_tx,
        .clk_src = I2S_CLK_SRC_DEFAULT,
    };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);
    if (!data_if) return ESP_FAIL;

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = I2C_NUM_0,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = board_i2c_bus(),
        .clock_speed_hz = 100000,
    };
    const audio_codec_ctrl_if_t *out_ctrl = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (!out_ctrl) return ESP_FAIL;
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    if (!gpio_if) return ESP_FAIL;

    /* 3. ES8311（DAC） */
    es8311_codec_cfg_t es8311_cfg = {};   // C++ 下 = {} 对 memset 清零，非聚合初始化
    memset(&es8311_cfg, 0, sizeof(es8311_cfg));
    es8311_cfg.ctrl_if = out_ctrl;
    es8311_cfg.gpio_if = gpio_if;
    es8311_cfg.codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC;
    es8311_cfg.pa_pin = AUDIO_PA;
    es8311_cfg.use_mclk = true;
    es8311_cfg.hw_gain.pa_voltage = 5.0;
    es8311_cfg.hw_gain.codec_dac_voltage = 3.3;
    const audio_codec_if_t *out_codec = es8311_codec_new(&es8311_cfg);
    if (!out_codec) return ESP_FAIL;

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = out_codec,
        .data_if = data_if,
    };
    s_out = esp_codec_dev_new(&dev_cfg);
    if (!s_out) return ESP_FAIL;

    /* 4. ES7210（ADC） */
    i2c_cfg.addr = ES7210_CODEC_DEFAULT_ADDR;
    const audio_codec_ctrl_if_t *in_ctrl = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (!in_ctrl) return ESP_FAIL;

    es7210_codec_cfg_t es7210_cfg;
    memset(&es7210_cfg, 0, sizeof(es7210_cfg));
    es7210_cfg.ctrl_if = in_ctrl;
    es7210_cfg.mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 |
                              ES7210_SEL_MIC3 | ES7210_SEL_MIC4;
    const audio_codec_if_t *in_codec = es7210_codec_new(&es7210_cfg);
    if (!in_codec) return ESP_FAIL;

    dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_IN;
    dev_cfg.codec_if = in_codec;
    s_in = esp_codec_dev_new(&dev_cfg);
    if (!s_in) return ESP_FAIL;

    /* 5. 输入按 ES7210 4-slot TDM 描述，防止 16-bit 被折半失真 */
    esp_codec_dev_sample_info_t out_fs;
    memset(&out_fs, 0, sizeof(out_fs));
    out_fs.bits_per_sample = 16;
    out_fs.channel = 2;
    out_fs.sample_rate = kSampleRate;
    if (esp_codec_dev_open(s_out, &out_fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "out open failed");
    }
    esp_codec_dev_sample_info_t in_fs;
    memset(&in_fs, 0, sizeof(in_fs));
    in_fs.bits_per_sample = 16;
    in_fs.channel = 4;
    in_fs.channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0) |
                         ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1);
    in_fs.sample_rate = kSampleRate;
    if (esp_codec_dev_open(s_in, &in_fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "in open failed");
        return ESP_FAIL;
    }
    if (esp_codec_dev_set_in_channel_gain(
            s_in, ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0), 40.0) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "main mic gain setup failed");
    }
    esp_codec_dev_set_out_vol(s_out, 0);

    ESP_LOGI(TAG, "mic ready: %d Hz / TDM slots 0+1, main gain 30dB", kSampleRate);
    return ESP_OK;
}

// 供 afe.cpp 使用：ES7210 输入设备句柄
esp_codec_dev_handle_t mic_input_dev() { return s_in; }

void mic_set_playback_vol(int vol)
{
    if (s_out) esp_codec_dev_set_out_vol(s_out, vol);
}

int mic_play(const void *buf, int len)
{
    if (!s_out) return -1;
    if (esp_codec_dev_write(s_out, (void *)buf, len) != ESP_CODEC_DEV_OK) return -1;
    return len;
}

int mic_read(void *buf, int len)
{
    // 走 AFE 增强路径（降噪 + AGC）：唤醒词检测和录音共用同一路数据
    extern bool afe_read(int16_t *dest, int byte_count);
    extern bool afe_is_ready();
    if (afe_is_ready()) {
        return afe_read((int16_t *)buf, len) ? len : 0;
    }
    if (!s_rx) return -1;
    size_t got = 0;
    esp_err_t err = i2s_channel_read(s_rx, buf, len, &got, pdMS_TO_TICKS(300));
    if (err != ESP_OK) return 0;
    return (int)got;
}
