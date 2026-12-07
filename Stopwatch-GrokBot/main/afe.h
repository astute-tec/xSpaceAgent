#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

// 音频前端：降噪 + AGC + "你好小智"唤醒词
esp_err_t afe_init(void);
bool afe_is_ready(void);
// 读增强后的单声道音频（byte_count 为字节数）
bool afe_read(int16_t *dest, int byte_count);
// 清空输出环形队列（问答前调用防串音）
bool afe_reset_output(uint32_t timeout_ms);
