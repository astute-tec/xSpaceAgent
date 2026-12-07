#pragma once

#include <cstdint>
#include <cstddef>
#include <cstdio>

// 下滑调出的系统设置菜单（WiFi / 声音 / 屏幕）
namespace settings_menu {

bool active();
void open();
void close();
void handle_tap(int x, int y);
void draw_page();
void load_settings();   // 启动时从 NVS 恢复音量/亮度
int get_brightness();   // 当前亮度（0-255）

}  // namespace settings_menu

// xiaozhi.cpp 提供的 WiFi 记忆列表 API（全局命名空间）
bool xiaozhi_wifi_list(char names[][33], int max);
bool xiaozhi_wifi_connect_idx(int idx);
const char *xiaozhi_wifi_current();
int xiaozhi_wifi_status();        // 0=空闲 1=连接中 2=已连接 3=失败
const char *xiaozhi_wifi_target();
