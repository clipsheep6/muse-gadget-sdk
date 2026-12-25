/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once

#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * PCF85063A RTC on the 216's shared I2C bus (0x51; SPEC §3.2/§7.2 — the SDK
 * has no driver for it). Backup-rail powered: it keeps counting across ESP32
 * resets and power-offs only while that rail is alive. Time is UTC; the
 * caller applies the zone (muse_clock.c).
 *
 * Reads and writes are single I2C transactions on the bus-locked master
 * driver, so the LVGL task (boot restore) and the input/BLE task (phone set)
 * may both call without an extra lock.
 */

/* Adds the device and forces 24-hour mode. ESP error: no chip at 0x51;
 * read/write then return ESP_ERR_INVALID_STATE (software clock fallback). */
esp_err_t pcf85063_init(i2c_master_bus_handle_t bus);
/* ESP_ERR_INVALID_STATE: no chip, or the oscillator-stopped flag says the
 * time is not trustworthy (backup rail was dead). Range-checked BCD. */
esp_err_t pcf85063_read_time(int64_t *unix_ms);
/* Writes the time and clears the oscillator-stopped flag. */
esp_err_t pcf85063_write_time(int64_t unix_ms);

#ifdef __cplusplus
}
#endif