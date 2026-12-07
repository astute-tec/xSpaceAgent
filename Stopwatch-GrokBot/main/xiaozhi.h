/*
 * WiFi + 小智问答（Waveshare 1.75C）：
 *  - STA 模式连家里的 AP（凭据 hardcode 在此文件，改这里）
 *  - 按住 BOOT 键说话 → 松手 → /v1/ask 提交 → 播 TTS 回答
 *  - 回答期间 GrokBot 播放 talking/thinking 表情
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

// 阻塞直到 WiFi 拿到 IP。返回 true 表示已连接。
bool net_init(void);

// 启动一次问答：录音已用 mic 完成，直接用已录好的 PCM。
// pcm: 16kHz 16bit 单声道；len 字节。阻塞直到播放完成或失败。
// 返回 true = 播放了回答。
bool ask_submit_and_play(const uint8_t *pcm, size_t len);

// WiFi 是否就绪
bool net_ready(void);

// Agent 阶段（问答过程中自动回调，供表情联动）：
//   0 = received（已收到）
//   1 = transcribing（语音转写中）
//   2 = tangseng（唐僧思考中）
//   3 = fallback（DeepSeek 降级）
//   4 = tts（语音合成中）
void ask_set_stage_callback(void (*cb)(int stage));

// 取消在途的问答（下面键）
void ask_cancel_current();

// ==== 设置菜单用的 WiFi 记忆列表 API ====
bool xiaozhi_wifi_list(char names[][33], int max);
bool xiaozhi_wifi_connect_idx(int idx);
const char *xiaozhi_wifi_current();
int xiaozhi_wifi_status();        // 0=空闲 1=连接中 2=已连接 3=失败
const char *xiaozhi_wifi_target();

// 扫描周围 WiFi（同步，需要 WiFi 已启动）。返回数量；rssi 数组同长度。
int xiaozhi_wifi_scan(char names[][33], int *rssi, int max);

// 连接到指定 SSID（弹出键盘输入密码后调用）。保存到 NVS 记忆列表。
bool xiaozhi_wifi_connect_ssid(const char *ssid, const char *password);

// 最近一次回答的文字（跑马灯显示用）
const char *ask_last_answer();

// 常态监听上传：16k 单声道 PCM，异步发送给唐僧
bool monitor_upload(const uint8_t *pcm, size_t len);
