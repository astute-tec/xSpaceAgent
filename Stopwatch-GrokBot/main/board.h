#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"

// Initializes touch controller and buttons on the Waveshare 1.75C board
// (no PMIC / no IO expander; display rail is always on).
bool board_init(void);

// Shared I2C master bus (used by audio codecs).
i2c_master_bus_handle_t board_i2c_bus(void);


// Returns true when a finger is down. Coordinates are controller-native.
bool board_touch_read(uint16_t *x, uint16_t *y);
