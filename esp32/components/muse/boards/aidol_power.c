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
#include "aidol_power.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/wdt_hal.h"
#include "soc/rtc.h"

static const char *TAG = "aidol_power";

static i2c_master_bus_handle_t bus;
static i2c_master_dev_handle_t gauge;
static bool gauge_inited;
/* After init the CW2015 quick-start needs a moment to settle; VCELL can read 0
 * for the first reads. Re-initing on every implausible sample reset the gauge
 * before it ever settled (a permanent 0 loop). Allow a few grace reads first;
 * only a sample still implausible after the grace means the gauge truly reset. */
static int s_settle_reads;

/* CW2015 register map and mode bits. The gauge powers up asleep; VCELL/SOC
 * read 0 until it is woken and given a battery profile. Run the wake + profile
 * + quick-start init once before the first read. */
#define REG_VERSION 0x00
#define REG_VCELL 0x02
#define REG_SOC 0x04
#define REG_CONFIG 0x08
#define REG_MODE 0x0A
#define REG_BATINFO 0x10
#define MODE_SLEEP (0x3 << 6)
#define MODE_NORMAL (0x0 << 6)
#define MODE_QUICK_START (0x3 << 4)
#define MODE_RESTART (0xf << 0)
#define CONFIG_UPDATE_FLG (0x1 << 1)
#define ATHD_DEFAULT (0x3 << 3)
#define CONFIG_ATHD_MASK (0x1F << 3)
#define SIZE_BATINFO 64

/* CW2015 battery profile (64-byte BATINFO) for this board's cell. */
static const uint8_t cw_bat_config_info[SIZE_BATINFO] = {
    0X15,0X7E,0X7C,0X5C,0X64,0X6A,0X65,0X5C,0X55,0X53,0X56,0X61,0X6F,0X66,0X50,0X48,
    0X43,0X42,0X40,0X43,0X4B,0X5F,0X75,0X7D,0X52,0X44,0X07,0XAE,0X11,0X22,0X40,0X56,
    0X6C,0X7C,0X85,0X86,0X3D,0X19,0X8D,0X1B,0X06,0X34,0X46,0X79,0X8D,0X90,0X90,0X46,
    0X67,0X80,0X97,0XAF,0X80,0X9F,0XAE,0XCB,0X2F,0X00,0X64,0XA5,0XB5,0X11,0XD0,0X11
};

static esp_err_t gauge_wr(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(gauge, buf, 2, 30);
}

static esp_err_t gauge_rd(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(gauge, &reg, 1, val, 1, 30);
}

static esp_err_t gauge_init(void)
{
    uint8_t v;
    esp_err_t err = gauge_wr(REG_MODE, MODE_SLEEP);
    vTaskDelay(pdMS_TO_TICKS(20));
    if (err != ESP_OK) return err;
    err = gauge_wr(REG_MODE, MODE_NORMAL);
    vTaskDelay(pdMS_TO_TICKS(10));
    if (err != ESP_OK) return err;
    if (gauge_rd(REG_VERSION, &v) == ESP_OK && v != 0x73)
        ESP_LOGW(TAG, "CW2015 unexpected version 0x%02x", (unsigned)v);
    for (int i = 0; i < SIZE_BATINFO; ++i) {
        err = gauge_wr(REG_BATINFO + i, cw_bat_config_info[i]);
        if (err != ESP_OK) return err;
    }
    err = gauge_rd(REG_CONFIG, &v);
    if (err != ESP_OK) return err;
    v |= CONFIG_UPDATE_FLG;
    v &= ~CONFIG_ATHD_MASK;
    v |= ATHD_DEFAULT;
    err = gauge_wr(REG_CONFIG, v);
    if (err != ESP_OK) return err;
    err = gauge_wr(REG_MODE, MODE_RESTART);
    vTaskDelay(pdMS_TO_TICKS(20));
    if (err != ESP_OK) return err;
    err = gauge_wr(REG_MODE, MODE_NORMAL);
    if (err != ESP_OK) return err;
    err = gauge_wr(REG_MODE, MODE_QUICK_START);
    vTaskDelay(pdMS_TO_TICKS(100));
    if (err != ESP_OK) return err;
    ESP_LOGI(TAG, "CW2015 initialized (wake + profile + quick-start)");
    return ESP_OK;
}

/* The input task polls every second: a broken gauge must not flood the log. */
static bool gauge_warn_due(void)
{
    static int64_t last_us;
    int64_t now = esp_timer_get_time();
    if (last_us && now - last_us < 60 * 1000000) return false;
    last_us = now;
    return true;
}

/* The two HP controllers belong to touch and audio. Only the input task
 * reads the gauge after board init. The profile is (re)written at gauge_init,
 * retried after an implausible sample (a gauge that reset lost it). */

static esp_err_t read_sample(uint8_t data[4])
{
    if (!bus) {
        const i2c_master_bus_config_t cfg = {
            .i2c_port = LP_I2C_NUM_0, .sda_io_num = AIDOL_POWER_SDA, .scl_io_num = AIDOL_POWER_SCL,
            .lp_source_clk = LP_I2C_SCLK_DEFAULT, .glitch_ignore_cnt = 7, .flags.enable_internal_pullup = true,
        };
        esp_err_t err = i2c_new_master_bus(&cfg, &bus);
        if (err != ESP_OK) return err;
    }
    if (!gauge) {
        const i2c_device_config_t cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x62, .scl_speed_hz = 100000,
        };
        esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &gauge);
        if (err != ESP_OK) return err;
    }
    if (!gauge_inited) {
        esp_err_t err = gauge_init();
        if (err != ESP_OK) return err;   /* a partial init is no init: retry on the next read */
        gauge_inited = true;
        s_settle_reads = 5;   /* ~5 s of grace for quick-start to settle before a re-init */
    }
    const uint8_t vcell = 0x02; /* VCELL and SOC are consecutive big-endian registers. */
    esp_err_t err = i2c_master_transmit_receive(gauge, &vcell, 1, data, 4, 30);
    if (err != ESP_OK || data[0] || data[1]) return err;

    /* Retry zero voltage once with separate word reads as in the vendor driver. */
    const uint8_t soc = 0x04;
    err = i2c_master_transmit_receive(gauge, &vcell, 1, data, 2, 30);
    if (err != ESP_OK) return err;
    return i2c_master_transmit_receive(gauge, &soc, 1, data + 2, 2, 30);
}

esp_err_t aidol_power_read(muse_power_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    *out = (muse_power_t){ .battery_pct = -1, .unknown = true };
    uint8_t data[4];
    esp_err_t err = read_sample(data);
    if (err != ESP_OK) {
        if (gauge_warn_due()) ESP_LOGW(TAG, "CW2015 read failed: %s", esp_err_to_name(err));
        return err;
    }
    int mv = (((unsigned)data[0] << 8 | data[1]) * 305U + 500U) / 1000U;
    if (mv < 2000 || mv > 4500 || data[2] > 100) {
        if (s_settle_reads > 0) {
            s_settle_reads--;   /* still settling after init: read again next poll, no re-init */
        } else {
            gauge_inited = false;   /* settled and still implausible: a reset gauge, re-init next read */
        }
        if (gauge_warn_due()) {
            ESP_LOGW(TAG, "CW2015 implausible sample: mv=%d soc=%u (raw %02x %02x, settle=%d)",
                     mv, (unsigned)data[2], (unsigned)data[0], (unsigned)data[1], s_settle_reads);
            if (!mv) {
                const uint8_t version_reg = 0x00, mode_reg = 0x0a, config_reg = 0x08;
                uint8_t version, mode, config;
                if (i2c_master_transmit_receive(gauge, &version_reg, 1, &version, 1, 30) == ESP_OK &&
                    i2c_master_transmit_receive(gauge, &mode_reg, 1, &mode, 1, 30) == ESP_OK &&
                    i2c_master_transmit_receive(gauge, &config_reg, 1, &config, 1, 30) == ESP_OK) {
                    ESP_LOGW(TAG, "CW2015 version=0x%02x mode=0x%02x config=0x%02x",
                             (unsigned)version, (unsigned)mode, (unsigned)config);
                }
            }
        }
        return ESP_ERR_INVALID_RESPONSE;
    }
    s_settle_reads = 0;   /* a plausible sample: settled */
    /* No VBUS/charge-status input is routed to the P4. */
    *out = (muse_power_t){ .battery_mv = mv, .battery_pct = data[2] };
    return ESP_OK;
}

/* The badge has no hardware power key: BOOT (GPIO47) cannot wake deep sleep,
 * so a press right after a person's power-off used to wait out the whole
 * 120 s recheck. Keep the first minute after a person's off on a 3 s cadence
 * and boot on a held key at any timer wake; after that fall back to 120 s to
 * protect the battery. A low-battery off keeps the 120 s cadence and still
 * boots by itself once charge recovers (no key needed). */
#define POWER_OFF_FAST_AGE_S 60
#define POWER_OFF_FAST_S 3
#define POWER_OFF_SLOW_S 120
#define POWER_KEY_GPIO 47
static RTC_DATA_ATTR uint32_t s_off_age_s;
static RTC_DATA_ATTR bool s_user_off;

static bool power_key_held(void)
{
    gpio_set_direction(POWER_KEY_GPIO, GPIO_MODE_INPUT);
    gpio_set_pull_mode(POWER_KEY_GPIO, GPIO_PULLUP_ONLY);
    for (int i = 0; i < 3; ++i) {
        if (gpio_get_level(POWER_KEY_GPIO) != 0) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return true;
}

static esp_err_t wait_for_charge(uint32_t secs)
{
    s_off_age_s += secs;
    esp_err_t err = esp_sleep_enable_timer_wakeup((uint64_t)secs * 1000000);
    if (err != ESP_OK) return err;
    esp_deep_sleep_start();
    return ESP_OK;
}

/* RTC-watchdog supervision of the preflight recheck (upstream #558 idea). The
 * badge has no hardware power key, so a hung gauge read or I2C setup here would
 * leave it stuck with no way out. A system reset restarts preflight instead.
 * The watchdog covers only this in-RAM check: it is stopped before the 120 s
 * deep sleep (which must not be cut short) and before a normal boot continues. */
#define PREFLIGHT_WDT_MS 10000
static wdt_hal_context_t s_rwdt;
static bool s_rwdt_on;

static void preflight_wdt_start(void)
{
    uint32_t hz = rtc_clk_slow_freq_get_hz();
    if (!hz) hz = 136000;   /* slow clock not reported yet: assume the RC default (board_opengnd_sku01.c) */
    uint32_t ticks = (uint32_t)((uint64_t)PREFLIGHT_WDT_MS * hz / 1000);
    s_rwdt = (wdt_hal_context_t)RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_init(&s_rwdt, WDT_RWDT, 0, false);
    wdt_hal_write_protect_disable(&s_rwdt);
    wdt_hal_config_stage(&s_rwdt, WDT_STAGE0, ticks, WDT_STAGE_ACTION_RESET_SYSTEM);
    wdt_hal_enable(&s_rwdt);
    wdt_hal_feed(&s_rwdt);
    wdt_hal_write_protect_enable(&s_rwdt);
    s_rwdt_on = true;
}

static void preflight_wdt_feed(void)
{
    if (!s_rwdt_on) return;
    wdt_hal_write_protect_disable(&s_rwdt);
    wdt_hal_feed(&s_rwdt);
    wdt_hal_write_protect_enable(&s_rwdt);
}

static void preflight_wdt_stop(void)
{
    if (!s_rwdt_on) return;
    wdt_hal_write_protect_disable(&s_rwdt);
    wdt_hal_disable(&s_rwdt);
    wdt_hal_write_protect_enable(&s_rwdt);
    s_rwdt_on = false;
}

void aidol_power_preflight(void)
{
    bool retry = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER;
    if (!retry) {
        s_off_age_s = 0;
        s_user_off = false;
    }
    preflight_wdt_start();
    bool key = retry && s_user_off && power_key_held();
    bool ok = false;
    for (int i = 0; i < 3; ++i) {
        preflight_wdt_feed();
        muse_power_t sample;
        if (aidol_power_read(&sample) != ESP_OK) {
            preflight_wdt_stop();
            return;
        }
        if (retry ? sample.battery_mv >= AIDOL_POWER_WAKE_MV : sample.battery_mv > AIDOL_POWER_LOW_MV) {
            ok = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    preflight_wdt_stop();
    if (ok && (!retry || !s_user_off || key)) {
        /* Fresh boot, charge recovery after a low-battery off, or a held
         * power-on key after a person's off. */
        s_off_age_s = 0;
        s_user_off = false;
        return;
    }
    uint32_t secs = POWER_OFF_SLOW_S;
    if (ok && s_user_off && s_off_age_s < POWER_OFF_FAST_AGE_S) {
        secs = POWER_OFF_FAST_S;   /* recent off: catch a power-on press soon */
    }
    wait_for_charge(secs);
}

esp_err_t aidol_power_off(void)
{
    /* A person's off: short recheck cadence so a power-on press is caught
     * within seconds (the key cannot wake deep sleep on this chip). */
    s_user_off = true;
    s_off_age_s = 0;
    return wait_for_charge(POWER_OFF_FAST_S);
}

esp_err_t aidol_power_off_low_battery(void)
{
    /* Low-battery off: protect the cell with the long cadence; preflight
     * boots by itself once charge recovers. */
    s_user_off = false;
    return wait_for_charge(POWER_OFF_SLOW_S);
}
