#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <strings.h>

#include "board.h"
#include "display.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "miniz.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "grokbot_player.h"
#include "mic.h"
#include "afe.h"
#include "xiaozhi.h"
#include "settings.h"

extern "C" const uint8_t grokbot_atlas_start[] asm("_binary_grokbot_atlas_start");
extern "C" const uint8_t grokbot_atlas_end[] asm("_binary_grokbot_atlas_end");

namespace {
constexpr const char *TAG = "grokbot";
// 按键定义（微雪 1.75C，物理布局）：
//   上面键 = AXP2101 PWRKEY (I2C 0x34, IRQ 0x49 bit3) —— 单击回主页；双击聆听
//   下面键 = BOOT (GPIO0，靠近 Type-C) —— 取消/返回
constexpr gpio_num_t kButtonBottom = GPIO_NUM_0;   // BOOT 键 = 下面键
constexpr uint32_t kDebounceMs = 180;
constexpr uint32_t kTapMaxMs = 500;         // 单击的最长触屏时间
constexpr uint32_t kSwitchCooldownMs = 350; // 两次切换之间的最小间隔

// ---- 小智问答：按住 BOOT 说话，松手提交 ----
constexpr size_t kAskMaxBytes = 16000 * 2 * 20;   // 最长 20 秒
constexpr size_t kAskMinBytes = 16000 * 2 / 2;    // 最短 0.5 秒（有效语音）
// ---- 常态监听（对话采集）----
constexpr size_t kMonChunkBytes = 16000 * 2 * 30;  // 30 秒一段
constexpr int kMonRmsOn = 1500;                     // 有效语音阈值
constexpr int kMonRmsOff = 400;                     // 静音阈值
constexpr int kMonSilenceEndMs = 2500;              // 静音多久算段结束
volatile bool g_monitor_on = true;                  // 常态监听开关
volatile bool g_monitor_request = false;            // 请求重新开始监听
uint8_t *g_mon_buf = nullptr;
uint8_t *g_ask_buf = nullptr;
volatile size_t g_ask_len = 0;
volatile bool g_recording = false;
volatile bool g_asking = false;
volatile bool g_wake_requested = false;   // 唤醒词检测投递的事件
volatile bool g_wake_listen = false;      // 唤醒后的聆听窗口（说问题）
volatile int g_ask_state = 0;      // 0=无, 1=聆听中, 2=思考, 3=播放
int64_t g_ask_silence_ms = 0;      // 连续静音起点（自动断句）
int64_t g_last_tap_ms = 0;         // 上一次轻点的时间（双击检测）
int64_t g_wake_start_ms = 0;       // 唤醒聆听窗口起点
int64_t g_top_press_ms = 0;        // 上面键按下时间
int64_t g_last_top_ms = 0;         // 上次上面键单击时间（双击窗口）
bool g_top_last = false;           // 上面键上次状态
int64_t g_last_bottom_ms = 0;      // 下面键单击时间（双击窗口）
bool g_top_double_pending = false; // （保留扩展）

GrokBotPlayer g_player;
uint16_t g_palette[16];
uint32_t g_pair_lut[256];
uint8_t *g_packed = nullptr;
uint8_t *g_delta = nullptr;
bool g_reverse = false;
bool g_rebuild_pending = false;
bool g_screen_dirty = false;   // 设置菜单退出后需整屏清黑一次
bool g_settings_was_open = false; // 主循环检测菜单刚退出的标志
bool g_button_a_last = true;
bool g_button_b_last = true;
bool g_touch_last = false;
uint16_t g_touch_start_x = 0;
uint16_t g_touch_start_y = 0;
uint16_t g_touch_last_x = 0;
uint16_t g_touch_last_y = 0;
int64_t g_touch_start_ms = 0;
int64_t g_last_switch_ms = 0;   // 上次切换状态的时间，用于冷却
int64_t g_button_a_edge = 0;
int64_t g_button_b_edge = 0;
int64_t g_decode_us = 0;
int64_t g_push_us = 0;
int g_manual_index = 0;
const char *g_overlay_name = nullptr;
char g_answer_text[192] = "";   // 唐僧回答（底部跑马灯）

void expand_packed_to_canvas()
{
    auto *pixels = static_cast<uint32_t *>(canvas.getBuffer());
    if (pixels == nullptr) {
        return;
    }
    const size_t packed_size = g_player.packed_frame_size();
    for (size_t i = 0; i < packed_size; ++i) {
        pixels[i] = g_pair_lut[g_packed[i]];
    }
}

bool decode_frame(const GrokBotPlayer::FrameInfo &frame, bool expand)
{
    if (frame.data == nullptr || frame.compressed_size == 0 ||
        g_packed == nullptr || g_delta == nullptr) {
        return false;
    }

    const size_t packed_size = g_player.packed_frame_size();
    const size_t unpacked = tinfl_decompress_mem_to_mem(
        g_delta, packed_size, frame.data, frame.compressed_size,
        TINFL_FLAG_PARSE_ZLIB_HEADER);
    if (unpacked != packed_size) {
        ESP_LOGE(TAG, "inflate failed: %u/%u", static_cast<unsigned>(unpacked),
                 static_cast<unsigned>(packed_size));
        return false;
    }

    auto *pixels = static_cast<uint32_t *>(canvas.getBuffer());
    if (pixels == nullptr) {
        return false;
    }
    for (size_t i = 0; i < packed_size; ++i) {
        g_packed[i] = frame.delta ? (g_packed[i] ^ g_delta[i]) : g_delta[i];
    }
    if (expand) {
        expand_packed_to_canvas();
    }
    return true;
}

bool decode_backward_frame(const GrokBotPlayer::FrameInfo &frame)
{
    if (!frame.delta || frame.data == nullptr || frame.compressed_size == 0) {
        return false;
    }
    const size_t packed_size = g_player.packed_frame_size();
    const size_t unpacked = tinfl_decompress_mem_to_mem(
        g_delta, packed_size, frame.data, frame.compressed_size,
        TINFL_FLAG_PARSE_ZLIB_HEADER);
    if (unpacked != packed_size) {
        return false;
    }
    for (size_t i = 0; i < packed_size; ++i) {
        g_packed[i] ^= g_delta[i];
    }
    return true;
}

void draw_overlay()
{
    const char *name = g_overlay_name != nullptr ? g_overlay_name : g_player.selected_name();
    char label[16] = {};
    size_t n = 0;
    while (name[n] != '\0' && n + 1 < sizeof(label)) {
        label[n] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[n])));
        ++n;
    }
    label[n] = '\0';

    canvas.setTextDatum(textdatum_t::middle_center);
    canvas.setFont(&fonts::Font0);
    canvas.fillRect(0, canvas.height() - 38, canvas.width(), 38, TFT_BLACK);
    canvas.setTextSize(2);
    canvas.setTextColor(TFT_WHITE, TFT_BLACK);
    canvas.drawString(label, canvas.width() / 2, canvas.height() - 29);

    canvas.setTextSize(1);
    if (g_answer_text[0]) {
        // 有回答 → 跑马灯轮播回答文字（每帧 4 像素滚动）
        static int px = 0;
        px += 4;
        if (px > canvas.width() + 300) px = -300;
        canvas.setTextColor(TFT_WHITE, TFT_BLACK);
        canvas.drawString(g_answer_text, canvas.width() - px, canvas.height() - 10);
    } else {
        canvas.setTextColor(0x8410, TFT_BLACK);
        canvas.drawString("A/B SWITCH  TAP NEXT", canvas.width() / 2, canvas.height() - 10);
    }
}

bool display_decoded_frame()
{
    draw_overlay();
    const int64_t push_start = esp_timer_get_time();
    canvas.pushSprite(&gfx, (gfx.width() - canvas.width()) / 2,
                      (gfx.height() - canvas.height()) / 2);
    g_push_us += esp_timer_get_time() - push_start;
    return true;
}

bool render_current_frame()
{
    GrokBotPlayer::FrameInfo frame = {};
    if (!g_player.current_frame(&frame)) {
        return false;
    }
    const int64_t decode_start = esp_timer_get_time();
    if (!decode_frame(frame, true)) {
        ESP_LOGE(TAG, "Atlas frame decode failed");
        return false;
    }
    g_decode_us += esp_timer_get_time() - decode_start;
    return display_decoded_frame();
}

bool render_rebuilt_current()
{
    const int target = g_player.current_index();
    if (!g_player.seek(0)) {
        return false;
    }
    for (int i = 0; i <= target; ++i) {
        GrokBotPlayer::FrameInfo frame = {};
        if (!g_player.frame_info(i, &frame)) {
            return false;
        }
        if (!decode_frame(frame, i == target)) {
            return false;
        }
    }
    if (!g_player.seek(target)) {
        return false;
    }
    g_rebuild_pending = false;
    return display_decoded_frame();
}

bool render_backward_frame()
{
    GrokBotPlayer::FrameInfo frame = {};
    if (!g_player.current_frame(&frame)) {
        return false;
    }
    const int64_t decode_start = esp_timer_get_time();
    if (!decode_backward_frame(frame)) {
        return false;
    }
    g_player.retreat();
    expand_packed_to_canvas();
    g_decode_us += esp_timer_get_time() - decode_start;
    return display_decoded_frame();
}


void apply_state(int index)
{
    if (index < 0 || index >= g_player.clip_count()) {
        return;
    }
    g_manual_index = index;
    g_reverse = false;
    if (!g_player.select(index)) {
        return;
    }
    g_player.seek(g_player.start_frame());
    g_rebuild_pending = true;
    g_overlay_name = g_player.clip_name(index);
    ESP_LOGI(TAG, "state -> %s", g_overlay_name);
}

// 按名字找状态（"idle"/"listening"/"thinking"/"happy"…）
bool apply_state_by_name(const char *name)
{
    const int count = g_player.clip_count();
    for (int i = 0; i < count; ++i) {
        const char *n = g_player.clip_name(i);
        if (n != nullptr && strcasecmp(n, name) == 0) {
            apply_state(i);
            return true;
        }
    }
    return false;
}

void switch_state(int delta)
{
    const int count = g_player.clip_count();
    const int next = (g_manual_index + delta + count) % count;
    apply_state(next);
}

// C 链接：afe.cpp fetch 线程检测到唤醒词后调用
extern "C" void recorder_ask_wake(void)
{
    g_wake_requested = true;
}

// ---- 上面键（AXP PWRKEY）轮询：从 PMIC 读 IRQ，检测到按下清标志 ----
static i2c_master_dev_handle_t s_axp_dev = nullptr;

static void pmic_key_init()
{
    i2c_device_config_t dc;
    memset(&dc, 0, sizeof(dc));
    dc.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dc.device_address = 0x34;
    dc.scl_speed_hz = 100000;
    i2c_master_bus_add_device(board_i2c_bus(), &dc, &s_axp_dev);
    if (!s_axp_dev) return;

    // AXP2101 初始化（与 xSpaceAgent display.c axp2101_init 一致，含 PWRON 配置）
    auto axp_write = [](uint8_t reg, uint8_t val) {
        uint8_t buf[2] = {reg, val};
        i2c_master_transmit(s_axp_dev, buf, sizeof(buf), 1000);
    };
    axp_write(0x22, 0x06);   /* PWRON 作为 PowerOff 源 */
    axp_write(0x27, 0x10);   /* 长按 4s 关机 */
    axp_write(0x80, 0x01);
    axp_write(0x90, 0x00);
    axp_write(0x91, 0x00);
    axp_write(0x82, 18);     /* DC1 = 3.3V —— 给屏/触摸供电 */
    axp_write(0x92, 28);     /* ALDO1 = 3.3V (MIC) */
    axp_write(0x90, 0x01);   /* 使能 ALDO1 */
    axp_write(0x64, 0x02);
    axp_write(0x61, 0x02);
    axp_write(0x62, 0x08);
    axp_write(0x63, 0x01);
    // 使能 PKEY 中断（官方方式：INTEN1-3 全 0xFF 全使能）
    axp_write(0x40, 0xFF);
    axp_write(0x41, 0xFF);
    axp_write(0x42, 0xFF);
    // 清历史 IRQ：写 0xFF
    axp_write(0x48, 0xFF);
    axp_write(0x49, 0xFF);
    axp_write(0x4A, 0xFF);
}

static bool pmic_key_pressed()
{
    if (!s_axp_dev) return false;
    const uint8_t r = 0x49;
    uint8_t v = 0;
    esp_err_t err = ESP_FAIL;
    for (int retry = 0; retry < 3; ++retry) {      // I2C 总线可能被其它设备占用，重试
        v = 0;
        err = i2c_master_transmit_receive(s_axp_dev, &r, 1, &v, 1, 50);
        if (err == ESP_OK) break;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (err != ESP_OK) {
        static uint32_t fail_cnt = 0;
        fail_cnt++;
        if (fail_cnt % 200 == 1) ESP_LOGE("grokbot", "AXP read fail %lu: %s", (unsigned long)fail_cnt, esp_err_to_name(err));
        return false;
    }
    // 先清 0x48 的 0x10（持续 pending，会挡住后续 IRQ）
    uint8_t w0[2] = {0x48, 0x10};
    i2c_master_transmit(s_axp_dev, w0, 2, 50);
    if (!(v & 0x08)) return false;
    uint8_t w[2] = {0x48, 0xFF};   // 官方式清除：INTSTS1-3 全写 1
    i2c_master_transmit(s_axp_dev, w, 2, 50);
    w[0] = 0x49;
    i2c_master_transmit(s_axp_dev, w, 2, 50);
    w[0] = 0x4A;
    i2c_master_transmit(s_axp_dev, w, 2, 50);
    return true;
}

void poll_inputs()
{
    const int64_t now_ms = esp_timer_get_time() / 1000;
    const bool top_down = pmic_key_pressed();   // 上面键 = PWRKEY IRQ
    // GPIO0 电平原始监控（每 2 秒打印一次电平变化）
    {
        static bool last_raw = true;
        bool cur = gpio_get_level(kButtonBottom) == 1;
        if (cur != last_raw) {
            last_raw = cur;
            ESP_LOGI(TAG, "GPIO0 level = %s", cur ? "HIGH" : "LOW");
        }
    }

    // ---- 唤醒词事件：AFE fetch 线程投递，这里消费 ----
    if (g_wake_requested && !g_asking && !g_recording) {
        g_wake_requested = false;
        g_wake_listen = true;
        g_monitor_on = false;
        afe_reset_output(1200);              // 清旧音频
        g_recording = true;
        g_ask_len = 0;
        g_ask_silence_ms = now_ms;
        g_ask_state = 1;
        g_wake_start_ms = now_ms;
        apply_state_by_name("waking");
        vTaskDelay(pdMS_TO_TICKS(400));
        apply_state_by_name("listening");
        ESP_LOGI(TAG, "wake word -> listening 8s window");
    }
    // 唤醒聆听窗口：录音结束（静音/8 秒超时）后自动提交
    if (g_wake_listen && !g_recording) {
        g_wake_listen = false;
        if (g_ask_len >= kAskMinBytes && !g_asking) {
            // 有语音 → 提交
            g_ask_state = 2;
            xTaskCreate([](void *){
                g_asking = true;
                ask_set_stage_callback([](int stage){
                    switch (stage) {
                    case 1: apply_state_by_name("listening"); break;
                    case 2: apply_state_by_name("computing"); break;
                    case 3: apply_state_by_name("thinking"); break;
                    case 4: apply_state_by_name("dictating"); break;
                    default: break;
                    }
                });
                apply_state_by_name("thinking");
                const size_t len = g_ask_len;
                const bool ok = ask_submit_and_play(g_ask_buf, len);
                if (ok) {
                    // 回答文字写入跑马灯（底部轮播）
                    snprintf(g_answer_text, sizeof(g_answer_text), "%s", ask_last_answer());
                    apply_state_by_name("happy");
                    vTaskDelay(pdMS_TO_TICKS(2500));
                } else {
                    apply_state_by_name("failed");
                    vTaskDelay(pdMS_TO_TICKS(2000));
                }
                g_ask_state = 0;
                g_asking = false;
                apply_state_by_name("idle");
                g_monitor_request = true;
                vTaskDelete(nullptr);
            }, "asksub2", 16384, nullptr, 5, nullptr);
        } else if (!g_asking) {
            apply_state_by_name("idle");
        }
    }

    // ---- 上面键（PWRKEY 脉冲式）：单击回主页；400ms 内两击开始聆听 ----
    if (top_down) {
        if (now_ms - g_last_top_ms <= 400) {
            g_last_top_ms = 0;
            if (!g_recording && !g_asking) {
                ESP_LOGI(TAG, "top key DOUBLE -> start listening");
                afe_reset_output(1200);      // 清 AFE ring 旧音频
                g_recording = true;
                g_ask_len = 0;
                g_ask_silence_ms = now_ms;
                g_ask_state = 1;
                xTaskCreate([](void *){
                    apply_state_by_name("listening");
                    static uint8_t chunks[8][960];
                    int chunk = 0;
                    int empty_ms = 0;   // 连续读不到音频的计时
                    while (g_recording && g_ask_len < kAskMaxBytes) {
                        const int64_t now = esp_timer_get_time() / 1000;
                        int got = mic_read(chunks[chunk % 8], 960);
                        if (got > 0) {
                            empty_ms = 0;
                            memcpy(g_ask_buf + g_ask_len, chunks[chunk % 8], got);
                            g_ask_len += got;
                            chunk++;
                            int32_t acc = 0;
                            const int16_t *p = (const int16_t *)chunks[(chunk - 1) % 8];
                            for (int i = 0; i < got / 2; i += 4) acc += p[i] * p[i];
                            const int rms = acc / (got / 8);
                            if (rms < 3000) {
                                if (g_ask_silence_ms == 0) g_ask_silence_ms = now;
                                if (now - g_ask_silence_ms > 1500 && g_ask_len > kAskMinBytes) break;
                            } else {
                                g_ask_silence_ms = 0;
                            }
                        } else {
                            empty_ms += 10;
                            if (empty_ms > 3000) {
                                ESP_LOGE(TAG, "askrec: no audio 3s, abort");
                                break;
                            }
                            vTaskDelay(pdMS_TO_TICKS(10));
                        }
                    }
                    g_recording = false;
                    vTaskDelete(nullptr);
                }, "askrec2", 8192, nullptr, 5, nullptr);
            }
        } else {
            g_last_top_ms = now_ms;
            ESP_LOGI(TAG, "top key pressed (first)");
        }
    } else if (g_last_top_ms != 0 && now_ms - g_last_top_ms > 400) {
        ESP_LOGI(TAG, "top key SINGLE -> home");
        g_last_top_ms = 0;
        if (!g_recording && !g_asking) {
            g_manual_index = 0;
            g_rebuild_pending = true;
            g_overlay_name = nullptr;
            apply_state(0);
        }
    }

    // ---- 下面键 = BOOT(GPIO0)：按下/松开沿 + 长按判定 ----
    static bool s_bottom_last = false;
    static int64_t s_bottom_down_ms = 0;
    static bool s_bottom_hold_done = false;
    const bool bottom_pressed = gpio_get_level(kButtonBottom) == 0;
    if (bottom_pressed && !s_bottom_last) {
        s_bottom_down_ms = now_ms;
        s_bottom_hold_done = false;
    } else if (!bottom_pressed && s_bottom_last) {
        // 松手：短按 = 双击判定窗口
        const int64_t held = now_ms - s_bottom_down_ms;
        if (!s_bottom_hold_done && held < 500) {
            if (now_ms - g_last_bottom_ms <= 400) {
                // 双击 → 开始聆听
                g_last_bottom_ms = 0;
                if (!g_recording && !g_asking) {
                    ESP_LOGI(TAG, "bottom key DOUBLE -> start listening");
                    g_monitor_on = false;
                    afe_reset_output(1200);
                    g_recording = true;
                    g_ask_len = 0;
                    g_ask_silence_ms = now_ms;
                    g_ask_state = 1;
                    xTaskCreate([](void *){
                        apply_state_by_name("listening");
                        static uint8_t chunks[8][960];
                        int chunk = 0;
                        int empty_ms = 0;
                        while (g_recording && g_ask_len < kAskMaxBytes) {
                            const int64_t now = esp_timer_get_time() / 1000;
                            int got = mic_read(chunks[chunk % 8], 960);
                            if (got > 0) {
                                empty_ms = 0;
                                memcpy(g_ask_buf + g_ask_len, chunks[chunk % 8], got);
                                g_ask_len += got;
                                chunk++;
                                int32_t acc = 0;
                                const int16_t *p = (const int16_t *)chunks[(chunk - 1) % 8];
                                for (int i = 0; i < got / 2; i += 4) acc += p[i] * p[i];
                                const int rms = acc / (got / 8);
                                if (rms < 3000) {
                                    if (g_ask_silence_ms == 0) g_ask_silence_ms = now;
                                    if (now - g_ask_silence_ms > 1500 && g_ask_len > kAskMinBytes) break;
                                } else {
                                    g_ask_silence_ms = 0;
                                }
                            } else {
                                empty_ms += 10;
                                if (empty_ms > 3000) { ESP_LOGE(TAG, "askrec: no audio 3s, abort"); break; }
                                vTaskDelay(pdMS_TO_TICKS(10));
                            }
                        }
                        g_recording = false;
                        vTaskDelete(nullptr);
                    }, "askrecB", 12288, nullptr, 5, nullptr);
                }
            } else {
                // 单击 → 取消/返回（按当时场景）
                g_last_bottom_ms = now_ms;
                if (g_recording) {
                    g_recording = false;
                    g_wake_listen = false;
                    g_ask_len = 0;
                    g_monitor_request = true;
                    apply_state_by_name("idle");
                    ESP_LOGI(TAG, "bottom key -> cancel listening");
                } else if (g_asking) {
                    ask_cancel_current();
                    ESP_LOGI(TAG, "bottom key -> cancel ask");
                } else if (settings_menu::active()) {
                    settings_menu::close();
                    g_screen_dirty = true;
                    apply_state(0);
                    g_rebuild_pending = true;
                    ESP_LOGI(TAG, "bottom key -> close settings");
                }
            }
        }
    } else if (bottom_pressed && s_bottom_last) {
        // 按住：500ms 后长按 = 熄屏（只执行一次）
        if (!s_bottom_hold_done && now_ms - s_bottom_down_ms >= 500) {
            s_bottom_hold_done = true;
            if (!g_recording && !g_asking && !settings_menu::active()) {
                static bool s_screen_off = false;
                s_screen_off = !s_screen_off;
                gfx.setBrightness(s_screen_off ? 0 : static_cast<uint8_t>(settings_menu::get_brightness()));
                ESP_LOGI(TAG, "bottom key LONG -> screen %s", s_screen_off ? "off" : "on");
            }
        }
    }
    s_bottom_last = bottom_pressed;

    uint16_t tx = 0;
    uint16_t ty = 0;
    const bool touching = board_touch_read(&tx, &ty);

    // ---- 设置菜单激活时：接管触摸（tap 处理 + 菜单重绘）----
    if (settings_menu::active()) {
        if (touching && !g_touch_last) {
            g_touch_start_x = g_touch_last_x = tx;
            g_touch_start_y = g_touch_last_y = ty;
            g_touch_start_ms = now_ms;
        } else if (!touching && g_touch_last) {
            settings_menu::handle_tap(g_touch_last_x, g_touch_last_y);
            if (settings_menu::active()) {
                // 菜单页画在 M5Canvas 上：注意此时动画主循环也在画 canvas，
                // 简单起见：菜单直接把内容画到主 canvas 并 push，动画循环在
                // 菜单激活时跳过绘制。
                settings_menu::draw_page();
            }
        }
        g_touch_last = touching;
        return;
    }

    if (touching && !g_touch_last) {
        g_touch_start_x = g_touch_last_x = tx;
        g_touch_start_y = g_touch_last_y = ty;
        g_touch_start_ms = now_ms;
    } else if (touching) {
        g_touch_last_x = tx;
        g_touch_last_y = ty;
    } else if (!touching && g_touch_last) {
        const int dx = static_cast<int>(g_touch_last_x) - static_cast<int>(g_touch_start_x);
        const int dy = static_cast<int>(g_touch_last_y) - static_cast<int>(g_touch_start_y);
        const int dist_sq = dx * dx + dy * dy;
        // 顶部下滑（起始 y<140，向下拖 >60px）→ 调出设置菜单
        if (g_touch_start_y < 140 && dy > 60 && std::abs(dx) < 80) {
            settings_menu::open();
            settings_menu::draw_page();
        }
        // 下滑到屏幕下半部（起始 y>140，向下拖 >60px）→ 上/下切换状态（翻页手势）
        else if (g_touch_start_y >= 140 && dy > 60 && std::abs(dx) < 80) {
            if (now_ms - g_last_switch_ms >= kSwitchCooldownMs) {
                g_last_switch_ms = now_ms;
                switch_state(1);
            }
        }
        // 上滑（dy < -60）→ 上一个状态
        else if (dy < -60 && std::abs(dx) < 80) {
            if (now_ms - g_last_switch_ms >= kSwitchCooldownMs) {
                g_last_switch_ms = now_ms;
                switch_state(-1);
            }
        }
        // 轻点 → 记一次单击，等 300ms 内有没有第二击
        else if (now_ms - g_touch_start_ms < kTapMaxMs && dist_sq < 40 * 40) {
            if (g_last_tap_ms != 0 && now_ms - g_last_tap_ms <= 300) {
                // 双击 → 开始聆听（与上面键双击等效）
                g_last_tap_ms = 0;
                if (!g_recording && !g_asking) {
                    ESP_LOGI(TAG, "touch DOUBLE -> start listening");
                    g_monitor_on = false;
                    afe_reset_output(1200);  // 清旧音频
                    g_recording = true;
                    g_ask_len = 0;
                    g_ask_silence_ms = now_ms;
                    g_ask_state = 1;
                    xTaskCreate([](void *){
                        apply_state_by_name("listening");
                        static uint8_t chunks[8][960];
                        int chunk = 0;
                        int empty_ms = 0;
                        while (g_recording && g_ask_len < kAskMaxBytes) {
                            const int64_t now = esp_timer_get_time() / 1000;
                            int got = mic_read(chunks[chunk % 8], 960);
                            if (got > 0) {
                                empty_ms = 0;
                                memcpy(g_ask_buf + g_ask_len, chunks[chunk % 8], got);
                                g_ask_len += got;
                                chunk++;
                                int32_t acc = 0;
                                const int16_t *p = (const int16_t *)chunks[(chunk - 1) % 8];
                                for (int i = 0; i < got / 2; i += 4) acc += p[i] * p[i];
                                const int rms = acc / (got / 8);
                                if (rms < 3000) {
                                    if (g_ask_silence_ms == 0) g_ask_silence_ms = now;
                                    if (now - g_ask_silence_ms > 1500 && g_ask_len > kAskMinBytes) break;
                                } else {
                                    g_ask_silence_ms = 0;
                                }
                            } else {
                                empty_ms += 10;
                                if (empty_ms > 3000) {
                                    ESP_LOGE(TAG, "askrec3: no audio 3s, abort");
                                    break;
                                }
                                vTaskDelay(pdMS_TO_TICKS(10));
                            }
                        }
                        g_recording = false;
                        vTaskDelete(nullptr);
                    }, "askrec3", 12288, nullptr, 5, nullptr);
                }
            } else {
                // 第一击：记住，等第二击
                g_last_tap_ms = now_ms;
            }
        }
    }
    // 单击等待期内没有第二击 → 清除（超时后单击不再响应）
    if (!touching && g_last_tap_ms != 0 && now_ms - g_last_tap_ms > 300) {
        g_last_tap_ms = 0;
    }
    g_touch_last = touching;
}

}  // namespace

extern "C" void app_main(void)
{
    ESP_LOGI(TAG, "StopWatch GrokBot starting");
    (void)board_init();
    pmic_key_init();
    if (!display_init()) {
        ESP_LOGE(TAG, "Display initialization failed");
        while (true) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    // ---- 音频 + WiFi 后台启动（不阻塞动画）----
    settings_menu::load_settings();
    xTaskCreate([](void *){
        if (mic_init() == ESP_OK) {
            ESP_LOGI(TAG, "audio ready");
            // 唤醒词 AFE（"你好小智"）—— 初始化失败不影响按键问答
            if (afe_init() == ESP_OK) {
                ESP_LOGI(TAG, "wake word ready: say 你好小智");
            } else {
                ESP_LOGW(TAG, "AFE init failed; BOOT key still works");
            }
            if (net_init()) {
                g_ask_buf = static_cast<uint8_t *>(heap_caps_malloc(
                    kAskMaxBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (g_ask_buf == nullptr) {
                    ESP_LOGE(TAG, "ask buffer alloc failed");
                } else {
                    ESP_LOGI(TAG, "xiaozhi ready: say 你好小智 or hold BOOT");
                }
            }
        } else {
            ESP_LOGE(TAG, "audio init failed");
        }
        vTaskDelete(nullptr);
    }, "audio", 16384, nullptr, 3, nullptr);

    constexpr size_t kPackedFrameBytes = 400 * 400 / 2;
    g_packed = static_cast<uint8_t *>(heap_caps_malloc(
        kPackedFrameBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    g_delta = static_cast<uint8_t *>(heap_caps_malloc(
        kPackedFrameBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (g_packed == nullptr || g_delta == nullptr) {
        free(g_packed);
        free(g_delta);
        g_packed = static_cast<uint8_t *>(heap_caps_malloc(
            kPackedFrameBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        g_delta = static_cast<uint8_t *>(heap_caps_malloc(
            kPackedFrameBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (g_packed == nullptr || g_delta == nullptr) {
        ESP_LOGE(TAG, "4-bit frame buffers allocation failed");
        while (true) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    for (int i = 0; i < 16; ++i) {
        const uint8_t v = static_cast<uint8_t>(i * 17);
        g_palette[i] = lgfx::swap565(v, v, v);
    }
    for (int i = 0; i < 256; ++i) {
        const uint16_t c0 = g_palette[i >> 4];
        const uint16_t c1 = g_palette[i & 0x0f];
        g_pair_lut[i] = static_cast<uint32_t>(c0) | (static_cast<uint32_t>(c1) << 16);
    }

    if (!g_player.init(grokbot_atlas_start, static_cast<size_t>(grokbot_atlas_end - grokbot_atlas_start))) {
        ESP_LOGE(TAG, "Animation atlas initialization failed");
        while (true) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    g_player.seek(g_player.start_frame());
    g_rebuild_pending = true;
    g_overlay_name = g_player.clip_name(0);
    ESP_LOGI(TAG, "Atlas: %dx%d, %d states, %u fps",
             g_player.width(), g_player.height(), g_player.clip_count(),
             static_cast<unsigned>(g_player.fps()));
    ESP_LOGI(TAG, "GROKBOT_READY states=%d fps=%u",
             g_player.clip_count(), static_cast<unsigned>(g_player.fps()));

    const int64_t frame_us = 1000000LL / g_player.fps();
    int64_t next_frame = esp_timer_get_time();
    uint32_t frames_since_report = 0;
    int64_t report_time = next_frame;

    while (true) {
        poll_inputs();

        // 设置菜单激活时，动画循环不画帧（防止与菜单界面打架）
        if (settings_menu::active()) {
            g_settings_was_open = true;
            vTaskDelay(pdMS_TO_TICKS(30));
            continue;
        }
        if (g_settings_was_open) {
            // 菜单刚退出：整屏清黑 + 强制重绘动画帧（canvas 里还是菜单内容）
            gfx.fillScreen(TFT_BLACK);
            g_settings_was_open = false;
            g_rebuild_pending = true;
        }

        if (g_rebuild_pending) {
            render_rebuilt_current();
            g_player.advance();
        } else if (!g_reverse) {
            render_current_frame();
            const int count = g_player.selected_frame_count();
            if (g_player.current_index() + 1 >= count) {
                g_reverse = true;
            } else {
                g_player.advance();
            }
        } else {
            const int lower = g_player.start_frame();
            if (g_player.current_index() <= lower) {
                g_reverse = false;
                if (g_player.current_index() + 1 < g_player.selected_frame_count()) {
                    g_player.seek(g_player.current_index() + 1);
                }
                render_current_frame();
                g_player.advance();
            } else {
                render_backward_frame();
            }
        }

        next_frame += frame_us;
        const int64_t now = esp_timer_get_time();
        if (next_frame > now) {
            const int64_t wait_us = next_frame - now;
            if (wait_us >= 1000) {
                vTaskDelay(pdMS_TO_TICKS((wait_us + 500) / 1000));
            } else {
                esp_rom_delay_us(static_cast<uint32_t>(wait_us));
            }
        } else if (now - next_frame > frame_us) {
            next_frame = now;
        }

        ++frames_since_report;
        if (now - report_time >= 1000000) {
            const uint32_t frames = frames_since_report;
            ESP_LOGI(TAG, "fps=%lu state=%s frame=%d/%d loop=%d decode=%ldus push=%ldus",
                     static_cast<unsigned long>(frames),
                     g_overlay_name != nullptr ? g_overlay_name : g_player.selected_name(),
                     g_player.current_index(), g_player.selected_frame_count(),
                     g_player.start_frame(),
                     static_cast<long>(g_decode_us / (frames ? frames : 1)),
                     static_cast<long>(g_push_us / (frames ? frames : 1)));
            frames_since_report = 0;
            g_decode_us = 0;
            g_push_us = 0;
            report_time = now;
        }
    }
}
