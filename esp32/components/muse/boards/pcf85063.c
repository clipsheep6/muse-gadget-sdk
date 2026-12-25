/*
 * Copyright (c) 2026 butter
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

/* PCF85063A RTC (pcf85063.h): the 216's backup-rail wall clock on the shared
 * I2C bus. Datasheet registers 0x04..0x0A, BCD; bit7 of Seconds is the
 * oscillator-stopped (OS) flag — set means the oscillator ran down (backup
 * rail dead) and the registers hold no trustworthy time. */

#include "pcf85063.h"

#include <time.h>

#include "esp_log.h"

static const char *TAG = "pcf85063";

#define PCF85063_ADDR 0x51

#define REG_CONTROL1 0x00   /* A layout: bit6 STOP, bit5 SR, bit3 12_24, bits[1:0] CAP_SEL */
#define CTRL1_STOP   0x40
#define REG_SECONDS  0x04   /* bit7 = OS (oscillator stopped) */
#define REG_MINUTES  0x05
#define REG_HOURS    0x06
#define REG_DAYS     0x07
#define REG_WEEKDAYS 0x08
#define REG_MONTHS   0x09
#define REG_YEARS    0x0A
#define TIME_REGS    7      /* seconds..years, one burst */

#define OS_FLAG 0x80

static i2c_master_dev_handle_t s_dev;

static uint8_t bcd(uint8_t v)
{
    return (uint8_t)(((v / 10) << 4) | (v % 10));
}

static int unbcd(uint8_t v)
{
    return (v >> 4) * 10 + (v & 0x0F);
}

esp_err_t pcf85063_init(i2c_master_bus_handle_t bus)
{
    if (s_dev) {
        return ESP_OK;
    }
    if (!bus) {
        return ESP_ERR_INVALID_STATE;
    }
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = PCF85063_ADDR,
        .scl_speed_hz = 400000,   /* as the PMU on the same bus */
    };
    esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &s_dev);
    if (err != ESP_OK) {
        return err;
    }
    /* Probe and force 24-hour mode (a prior firmware could have left 12-hour,
     * which this driver's BCD decode doesn't read). Control_1 0x00 also picks
     * the 7 pF oscillator load (power-on default; accuracy 待标定 on device). */
    const uint8_t ctl[2] = { REG_CONTROL1, 0x00 };
    err = i2c_master_transmit(s_dev, ctl, sizeof(ctl), 50);
    if (err != ESP_OK) {
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
    }
    return err;
}

esp_err_t pcf85063_read_time(int64_t *unix_ms)
{
    if (!s_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t reg = REG_SECONDS, v[TIME_REGS];
    esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, v, sizeof(v), 50);
    if (err != ESP_OK) {
        return err;
    }
    if (v[0] & OS_FLAG) {
        return ESP_ERR_INVALID_STATE;   /* oscillator ran down: no trustworthy time */
    }
    struct tm tm = {
        .tm_sec = unbcd(v[0] & 0x7F),
        .tm_min = unbcd(v[1] & 0x7F),
        .tm_hour = unbcd(v[2] & 0x3F),
        .tm_mday = unbcd(v[3] & 0x3F),
        .tm_mon = unbcd(v[5] & 0x1F) - 1,
        .tm_year = unbcd(v[6]) + 100,   /* 2000-based, as the chip counts */
    };
    if (tm.tm_sec > 59 || tm.tm_min > 59 || tm.tm_hour > 23 ||
        tm.tm_mday < 1 || tm.tm_mday > 31 || tm.tm_mon < 0 || tm.tm_mon > 11 ||
        tm.tm_year > 199) {
        ESP_LOGW(TAG, "registers out of range: time ignored");
        return ESP_ERR_INVALID_STATE;
    }
    time_t t = timegm(&tm);   /* the chip holds UTC */
    if (t == (time_t)-1) {
        return ESP_ERR_INVALID_STATE;
    }
    *unix_ms = (int64_t)t * 1000;
    return ESP_OK;
}

esp_err_t pcf85063_write_time(int64_t unix_ms)
{
    if (!s_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    time_t t = (time_t)(unix_ms / 1000);
    struct tm tm;
    if (!gmtime_r(&t, &tm) || tm.tm_year < 100 || tm.tm_year > 199) {
        return ESP_ERR_INVALID_ARG;   /* the chip counts 2000..2099 only */
    }
    uint8_t buf[1 + TIME_REGS] = {
        REG_SECONDS,
        bcd((uint8_t)tm.tm_sec),   /* bit7 written 0: clears OS */
        bcd((uint8_t)tm.tm_min),
        bcd((uint8_t)tm.tm_hour),
        bcd((uint8_t)tm.tm_mday),
        bcd((uint8_t)tm.tm_wday),
        bcd((uint8_t)(tm.tm_mon + 1)),
        bcd((uint8_t)(tm.tm_year - 100)),
    };
    /* Datasheet time-set procedure: STOP freezes the counters so a carry
     * can't land mid-burst (a write at xx:59:59.x latching an inconsistent
     * time); clearing it restarts them from the written time. */
    uint8_t ctl;
    uint8_t reg = REG_CONTROL1;
    esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, &ctl, 1, 50);
    if (err != ESP_OK) {
        return err;
    }
    const uint8_t stop[2] = { REG_CONTROL1, (uint8_t)(ctl | CTRL1_STOP) };
    err = i2c_master_transmit(s_dev, stop, sizeof(stop), 50);
    if (err != ESP_OK) {
        return err;
    }
    err = i2c_master_transmit(s_dev, buf, sizeof(buf), 50);
    /* Always restart, even if the burst failed: never leave the RTC stopped. */
    const uint8_t run[2] = { REG_CONTROL1, (uint8_t)(ctl & ~CTRL1_STOP) };
    esp_err_t err2 = i2c_master_transmit(s_dev, run, sizeof(run), 50);
    return err != ESP_OK ? err : err2;
}