/*
 * 系统设置（下滑调出）：WiFi / 声音 / 屏幕
 *
 * 设计语言（现代卡片式，适配 466×466 圆屏）：
 *   - 深灰底，白色圆角卡片，内容避圆边
 *   - 每行 72-96px 高大触摸目标
 *   - WiFi：实时扫描列表 + 四格信号图标 + 锁图标；点击 → 键盘输密码
 *   - 声音：大滑条 + ± 大按钮 + 测试音
 *   - 屏幕：亮度条 + ± 大按钮
 */
#include "settings.h"

#include <cstdio>
#include <cstring>
#include <cctype>
#include <cstdint>
#include <cmath>
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "display.h"
#include "mic.h"
#include "xiaozhi.h"
#include "board.h"
#include "font_cn.h"
#include "M5GFX.h"

extern M5StopWatch gfx;
extern M5Canvas canvas;

// 供 font_cn.c 调用（C 链接）
extern "C" void settings_ui_fill_rect(int x, int y, int w, int h, uint16_t color)
{
    canvas.fillRect(x, y, w, h, color);
}

namespace settings_menu {

constexpr const char *TAG = "settings";
constexpr int W = 400;
constexpr int H = 400;

// ---- 调色板 ----
constexpr uint16_t BG        = 0x18E3;
constexpr uint16_t CARD      = 0xFFFF;
constexpr uint16_t TXT_MAIN  = 0x0000;
constexpr uint16_t TXT_INV   = 0xFFFF;
constexpr uint16_t ACCENT    = 0x3BB9;
constexpr uint16_t ACCENT_DK = 0x1C62;
constexpr uint16_t MUTE      = 0x8C51;
constexpr uint16_t GOOD      = 0x2F66;
constexpr uint16_t WARN      = 0xFD03;
constexpr uint16_t BAD       = 0xF9C1;
constexpr uint16_t GRAY      = 0xC638;
constexpr uint16_t CARD_TEAL = 0xE71C;

enum Page { NONE = 0, SETTINGS, WIFI, SOUND, SCREEN, KEYBOARD };
Page s_page = NONE;

int s_volume = 60;
int s_brightness = 160;

struct WifiEntry {
    char ssid[33];
    int rssi;
    bool saved;
};
static WifiEntry s_scan[8];
static int s_scan_count = 0;
static int64_t s_last_scan_ms = 0;
static int s_selected = -1;
static char s_pass_buf[65] = "";
static bool s_pass_hidden = true;

bool active() { return s_page != NONE; }
void close() { s_page = NONE; }
void open() { if (s_page == NONE) s_page = SETTINGS; }

int get_brightness() { return s_brightness; }

void load_settings()
{
    nvs_handle_t h;
    if (nvs_open("cfg", NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, "vol", &v) == ESP_OK && v <= 100) s_volume = v;
        if (nvs_get_u8(h, "brt", &v) == ESP_OK) s_brightness = v;
        nvs_close(h);
    }
    mic_set_playback_vol(s_volume * 255 / 100);
    gfx.setBrightness(static_cast<uint8_t>(s_brightness));
}

static void save_volume()
{
    nvs_handle_t h;
    if (nvs_open("cfg", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "vol", static_cast<uint8_t>(s_volume));
        nvs_commit(h);
        nvs_close(h);
    }
}
static void save_brightness()
{
    nvs_handle_t h;
    if (nvs_open("cfg", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "brt", static_cast<uint8_t>(s_brightness));
        nvs_commit(h);
        nvs_close(h);
    }
}

// ===================== 绘图原语 =====================

static void card(int x, int y, int w, int h, int r, uint16_t c)
{
    canvas.fillRoundRect(x, y, w, h, r, c);
}

static void icon_signal(int x, int y, uint16_t color, int value)
{
    for (int i = 0; i < 4; ++i) {
        int h = 5 + i * 4;
        uint16_t c = (i < value) ? color : GRAY;
        canvas.fillRect(x + i * 9, y + 17 - h, 6, h, c);
    }
}

static void icon_lock(int x, int y, uint16_t color)
{
    canvas.fillRect(x - 1, y - 6, 14, 3, color);
    canvas.fillRect(x - 4, y - 6, 4, 2, color);
    canvas.fillRect(x + 11, y - 6, 4, 2, color);
    canvas.fillRoundRect(x - 4, y - 5, 20, 14, 3, color);
    canvas.fillRect(x + 3, y - 2, 3, 5, BG);
}

static void icon_back(int x, int y, uint16_t color)
{
    for (int i = 0; i < 10; ++i) {
        canvas.fillRect(x + 8 - i, y - 10 + i, 4, 1, color);
        canvas.fillRect(x + 8 - i, y + 10 - i, 4, 1, color);
    }
}

static void circle_btn(int cx, int cy, int r, uint16_t fill, const char *label, uint16_t txt_c)
{
    canvas.fillCircle(cx, cy, r, fill);
    if (label && label[0]) {
        constexpr int cell = 24;
        int w = static_cast<int>(strlen(label)) * cell;
        ui_text(cx - w / 2, cy - cell / 2, label, txt_c, 1);
    }
}

static void draw_header(const char *title)
{
    icon_back(30, 34, TXT_INV);
    constexpr int cell = 24;
    int tw = static_cast<int>(strlen(title)) * cell;
    ui_text((W - tw) / 2, 22, title, TXT_INV, 1);
    int st = xiaozhi_wifi_status();
    uint16_t dot = st == 2 ? GOOD : st == 1 ? WARN : st == 3 ? BAD : MUTE;
    canvas.fillCircle(W - 30, 34, 7, dot);
}

// ===================== 页面绘制 =====================

void draw_page()
{
    // 先清真实屏幕（canvas 只有 400x400 居中，四周会露出旧内容）
    gfx.fillScreen(BG);
    canvas.fillScreen(BG);
    constexpr int cell = 24;

    switch (s_page) {
    case SETTINGS: {
        draw_header("设置");
        struct Row { const char *label; int y; };
        const Row rows[] = {{"WiFi", 100}, {"声音", 220}, {"屏幕", 340}};
        for (auto &r : rows) {
            card(60, r.y, 280, 96, 20, CARD);
            int cy = r.y + 48;
            int icon_x = 92;
            if (strcmp(r.label, "WiFi") == 0) {
                int st = xiaozhi_wifi_status();
                icon_signal(icon_x, cy - 10, st == 2 ? ACCENT : MUTE, st == 2 ? 4 : 2);
            } else if (strcmp(r.label, "声音") == 0) {
                canvas.fillTriangle(icon_x, cy - 10, icon_x, cy + 10, icon_x + 16, cy, MUTE);
                canvas.fillRect(icon_x + 16, cy - 8, 4, 16, MUTE);
            } else {
                canvas.drawRoundRect(icon_x - 6, cy - 12, 32, 24, 4, MUTE);
                canvas.fillCircle(icon_x + 10, cy, 2, MUTE);
            }
            int tw = 2 * cell;
            ui_text(150, cy - cell / 2, r.label, TXT_MAIN, 1);
            if (strcmp(r.label, "WiFi") == 0) {
                const char *cur = xiaozhi_wifi_current();
                if (xiaozhi_wifi_status() == 2 && cur) {
                    int w = static_cast<int>(strlen(cur)) * 12;
                    if (w > 120) w = 120;
                    ui_text(318 - w, cy - 8, cur, ACCENT_DK, 1);
                }
            }
        }
        break;
    }
    case WIFI: {
        draw_header("选择网络");
        int64_t now = esp_timer_get_time() / 1000;
        if (now - s_last_scan_ms > 6000) {
            char tmp[8][33];
            int rs[8];
            int n = xiaozhi_wifi_scan(tmp, rs, 8);
            if (n >= 0) {
                char saved_names[4][33];
                int sn = xiaozhi_wifi_list(saved_names, 4);
                s_scan_count = 0;
                for (int i = 0; i < n && s_scan_count < 8; ++i) {
                    if (!tmp[i][0]) continue;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-truncation"
                    strncpy(s_scan[s_scan_count].ssid, tmp[i], 32);
#pragma GCC diagnostic pop
                    s_scan[s_scan_count].ssid[32] = 0;
                    s_scan[s_scan_count].rssi = rs[i];
                    s_scan[s_scan_count].saved = false;
                    for (int k = 0; k < sn; ++k) {
                        if (strcmp(saved_names[k], tmp[i]) == 0) s_scan[s_scan_count].saved = true;
                    }
                    ++s_scan_count;
                }
            }
            s_last_scan_ms = now;
        }
        const char *cur = xiaozhi_wifi_current();
        int cur_y = 78;
        if (xiaozhi_wifi_status() == 2 && cur) {
            card(50, cur_y, 300, 88, 20, CARD_TEAL);
            int cy = cur_y + 44;
            icon_signal(74, cy - 10, ACCENT_DK, 4);
            int tw = static_cast<int>(strlen(cur)) * 12;
            ui_text(118, cy - 8, cur, TXT_MAIN, 1);
            ui_text(280, cy - 8, "已连接", ACCENT_DK, 1);
            cur_y += 100;
        }
        int y = cur_y;
        for (int i = 0; i < s_scan_count && y < 400; ++i) {
            if (xiaozhi_wifi_status() == 2 && cur && strcmp(cur, s_scan[i].ssid) == 0) continue;
            card(50, y, 300, 72, 18, CARD);
            int cy = y + 36;
            int bars = s_scan[i].rssi > -55 ? 4 : s_scan[i].rssi > -67 ? 3 : s_scan[i].rssi > -78 ? 2 : 1;
            icon_signal(74, cy - 10, TXT_MAIN, bars);
            int tw = static_cast<int>(strlen(s_scan[i].ssid)) * 12;
            ui_text(118, cy - 8, s_scan[i].ssid, TXT_MAIN, 1);
            if (s_scan[i].saved) icon_lock(280, cy - 6, MUTE);
            y += 82;
        }
        break;
    }
    case SOUND: {
        draw_header("声音");
        card(50, 100, 300, 180, 24, CARD);
        ui_text((W - 2 * cell) / 2, 110, "音量", TXT_MAIN, 1);
        int bar_x = 78, bar_y = 210, bar_w = 244;
        canvas.fillRoundRect(bar_x, bar_y - 6, bar_w, 12, 6, GRAY);
        int filled = s_volume * bar_w / 100;
        canvas.fillRoundRect(bar_x, bar_y - 6, filled, 12, 6, ACCENT);
        canvas.fillCircle(bar_x + filled, bar_y, 14, ACCENT);
        char val[8];
        snprintf(val, sizeof(val), "%d", s_volume);
        int vw = static_cast<int>(strlen(val)) * cell;
        ui_text((W - vw) / 2, 150, val, TXT_MAIN, 1);
        circle_btn(110, 350, 44, CARD, "+", TXT_MAIN);
        circle_btn(200, 350, 44, CARD, "-", TXT_MAIN);
        circle_btn(290, 350, 44, 0x2AB6, "测试", TXT_INV);
        break;
    }
    case SCREEN: {
        draw_header("屏幕");
        card(50, 100, 300, 180, 24, CARD);
        ui_text((W - 2 * cell) / 2, 110, "亮度", TXT_MAIN, 1);
        int bar_x = 78, bar_y = 210, bar_w = 244;
        canvas.fillRoundRect(bar_x, bar_y - 6, bar_w, 12, 6, GRAY);
        int filled = s_brightness * bar_w / 255;
        canvas.fillRoundRect(bar_x, bar_y - 6, filled, 12, 6, WARN);
        canvas.fillCircle(bar_x + filled, bar_y, 14, WARN);
        char val[8];
        snprintf(val, sizeof(val), "%d", s_brightness);
        int vw = static_cast<int>(strlen(val)) * cell;
        ui_text((W - vw) / 2, 150, val, TXT_MAIN, 1);
        circle_btn(110, 350, 44, CARD, "+", TXT_MAIN);
        circle_btn(200, 350, 44, CARD, "-", TXT_MAIN);
        break;
    }
    case KEYBOARD: {
        draw_header("输入密码");
        int tw = static_cast<int>(strlen(s_scan[s_selected].ssid)) * 12;
        ui_text((W - tw) / 2, 60, s_scan[s_selected].ssid, TXT_INV, 1);
        card(50, 90, 300, 54, 14, CARD);
        char masked[70];
        if (s_pass_hidden) {
            int n = static_cast<int>(strlen(s_pass_buf));
            for (int i = 0; i < n && i < 32; ++i) masked[i] = '*';
            masked[n] = 0;
        } else {
            snprintf(masked, sizeof(masked), "%s", s_pass_buf);
        }
        int mw = static_cast<int>(strlen(masked)) * 12;
        ui_text((W - mw) / 2, 110, masked[0] ? masked : " ", TXT_MAIN, 1);
        const char *keys[12] = {"1", "2", "3", "4", "5", "6", "7", "8", "9", "<", "0", "OK"};
        int key_w = 96, key_h = 44, gap = 8;
        int kx0 = (W - (3 * key_w + 2 * gap)) / 2;
        int ky0 = 160;
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 3; ++c) {
                int idx = r * 3 + c;
                int kx = kx0 + c * (key_w + gap);
                int ky = ky0 + r * (key_h + gap);
                uint16_t fill = (strcmp(keys[idx], "OK") == 0) ? ACCENT : CARD;
                card(kx, ky, key_w, key_h, 10, fill);
                uint16_t tc = (strcmp(keys[idx], "OK") == 0) ? TXT_INV : TXT_MAIN;
                int tw2 = static_cast<int>(strlen(keys[idx])) * cell;
                ui_text(kx + (key_w - tw2) / 2, ky + (key_h - cell) / 2, keys[idx], tc, 1);
            }
        }
        break;
    }
    default:
        break;
    }
    canvas.pushSprite(&gfx, (gfx.width() - canvas.width()) / 2,
                      (gfx.height() - canvas.height()) / 2);
}

// 点击处理
void handle_tap(int x, int y)
{
    auto hit = [](int px, int py, int cx, int cy, int r) {
        int dx = px - cx, dy = py - cy;
        return dx * dx + dy * dy <= r * r;
    };
    auto in = [](int px, int py, int rx, int ry, int rw, int rh) {
        return px >= rx && px < rx + rw && py >= ry && py < ry + rh;
    };
    switch (s_page) {
    case SETTINGS: {
        if (in(x, y, 60, 100, 280, 96)) { s_page = WIFI; s_last_scan_ms = 0; return; }
        if (in(x, y, 60, 220, 280, 96)) { s_page = SOUND; return; }
        if (in(x, y, 60, 340, 280, 96)) { s_page = SCREEN; return; }
        if (y < 70) { close(); return; }
        break;
    }
    case WIFI: {
        if (y < 70) { s_page = SETTINGS; return; }
        int y0 = (xiaozhi_wifi_status() == 2) ? 178 : 78;
        int idx = 0;
        for (int i = 0; i < s_scan_count && y0 + idx * 82 < 400; ++i) {
            if (xiaozhi_wifi_status() == 2 && xiaozhi_wifi_current() &&
                strcmp(xiaozhi_wifi_current(), s_scan[i].ssid) == 0) continue;
            if (in(x, y, 50, y0 + idx * 82, 300, 72)) {
                s_selected = i;
                s_pass_buf[0] = 0;
                s_pass_hidden = true;
                s_page = KEYBOARD;
                return;
            }
            ++idx;
        }
        break;
    }
    case SOUND: {
        if (y < 70) { s_page = SETTINGS; return; }
        if (hit(x, y, 110, 350, 50)) { if (s_volume < 100) s_volume += 10; mic_set_playback_vol(s_volume * 255 / 100); save_volume(); return; }
        if (hit(x, y, 200, 350, 50)) { if (s_volume > 0) s_volume -= 10; mic_set_playback_vol(s_volume * 255 / 100); save_volume(); return; }
        if (hit(x, y, 290, 350, 50)) {
            // 播 1 秒 1kHz 测试音
            mic_set_playback_vol(s_volume * 255 / 100);
            static int16_t t[8000];
            for (int i = 0; i < 8000; ++i)
                t[i] = static_cast<int16_t>(2400 * sin(2 * 3.14159 * 1000 * i / 16000.0));
            mic_play(t, sizeof(t));
            return;
        }
        break;
    }
    case SCREEN: {
        if (y < 70) { s_page = SETTINGS; return; }
        if (hit(x, y, 110, 350, 50)) { if (s_brightness < 255) s_brightness += 25; gfx.setBrightness(static_cast<uint8_t>(s_brightness)); save_brightness(); return; }
        if (hit(x, y, 200, 350, 50)) { if (s_brightness > 0) s_brightness -= 25; gfx.setBrightness(static_cast<uint8_t>(s_brightness)); save_brightness(); return; }
        break;
    }
    case KEYBOARD: {
        if (y < 70) { s_page = WIFI; return; }
        int key_w = 96, key_h = 44, gap = 8;
        int kx0 = (W - (3 * key_w + 2 * gap)) / 2;
        int ky0 = 160;
        const char *keys[12] = {"1", "2", "3", "4", "5", "6", "7", "8", "9", "<", "0", "OK"};
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 3; ++c) {
                int idx = r * 3 + c;
                int kx = kx0 + c * (key_w + gap);
                int ky = ky0 + r * (key_h + gap);
                if (in(x, y, kx, ky, key_w, key_h)) {
                    if (strcmp(keys[idx], "OK") == 0) {
                        if (s_selected >= 0 && s_selected < s_scan_count) {
                            xiaozhi_wifi_connect_ssid(s_scan[s_selected].ssid, s_pass_buf);
                        }
                        s_page = WIFI;
                        s_last_scan_ms = 0;
                        return;
                    }
                    if (strcmp(keys[idx], "<") == 0) {
                        size_t n = strlen(s_pass_buf);
                        if (n > 0) s_pass_buf[n - 1] = 0;
                        return;
                    }
                    size_t n = strlen(s_pass_buf);
                    if (n < 63) { s_pass_buf[n] = keys[idx][0]; s_pass_buf[n + 1] = 0; }
                    return;
                }
            }
        }
        break;
    }
    default:
        break;
    }
}

}  // namespace settings_menu
