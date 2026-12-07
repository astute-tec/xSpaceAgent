#pragma once

#include <stdint.h>

// Waveshare audio (ES8311 DAC + ES7210 ADC via TDM), 16 kHz.
// Returns ESP_OK on success.
int mic_init(void);

void mic_set_playback_vol(int vol);
int mic_play(const void *buf, int len);
int mic_read(void *buf, int len);
