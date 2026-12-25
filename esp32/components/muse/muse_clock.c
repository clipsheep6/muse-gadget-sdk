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
#include "muse_clock.h"
#include "muse_owner_keys.h"

#include <string.h>
#include <sys/time.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "freertos/FreeRTOS.h"
#include "muse_board.h"
#include "muse_wifi.h"
#include "nvs.h"

static const char *TAG = "muse_clock";

#define NVS_NS MUSE_CLOCK_NS   /* muse_owner_keys.h */
#define SYNCED_MAGIC 0x434C4B53u   /* "CLKS" */

/* Product wall clock (P1-T11, SPEC §7.2): NTP once Wi-Fi is up, the board's
 * RTC (muse_board_t rtc_read/rtc_write) across power cycles. Anything before
 * 2024 was never set (app.c's WALL_CLOCK_SET_AFTER). */
#define VALID_AFTER 1704067200LL
#define NTP_SERVER "pool.ntp.org"

/* Survives a software restart, as the system time does. */
static RTC_NOINIT_ATTR uint32_t s_synced;
/* Fresh / unset defaults (SPEC §7.2): a 24-hour clock at UTC+8. A stored
 * choice (load) or the phone (muse_clock_set) overrides them. */
#define CLOCK_DEFAULT_OFFSET_MIN 480
#define CLOCK_DEFAULT_FLAGS 1u   /* bit 0: 24-hour (mg_clock_flag_24_hour) */
static int16_t s_offset = CLOCK_DEFAULT_OFFSET_MIN;
static uint8_t s_flags = CLOCK_DEFAULT_FLAGS;
/* Sentinels, not the defaults: an explicit choice equal to a default must
 * still persist on a fresh device (else a reboot would re-apply the default
 * over the owner's pick). load() replaces them when NVS holds a record. */
static int16_t s_saved_offset = INT16_MIN;   /* what NVS holds */
static uint8_t s_saved_flags = 0xFF;
static bool s_loaded;
static bool s_ntp_started;
static bool s_ntp_err_logged;
static sntp_sync_status_t s_last_sync;   /* SNTP_SYNC_STATUS_RESET at boot */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* The board's RTC keeps the last set time across power cycles (216 PCF85063;
 * NULL hooks: software clock only). Rare calls: a set, an NTP sync edge, the
 * daily refresh. */
static int64_t s_rtc_held_s;   /* system time of the last RTC write attempt */
static void rtc_hold(void)
{
    if (!muse_board || !muse_board->rtc_write) {
        return;
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    if (tv.tv_sec < VALID_AFTER) {
        return;
    }
    s_rtc_held_s = tv.tv_sec;   /* a failing write retries on the cadence, not every poll */
    esp_err_t err = muse_board->rtc_write((int64_t)tv.tv_sec * 1000);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "RTC write failed (%s): time held in software only", esp_err_to_name(err));
    }
}

static void load(void)
{
    if (s_loaded) {
        return;
    }
    s_loaded = true;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        int16_t off;
        uint8_t fl;
        if (nvs_get_i16(h, MUSE_CLOCK_KEY_OFFSET, &off) == ESP_OK) {
            s_offset = s_saved_offset = off;
        }
        if (nvs_get_u8(h, "flags", &fl) == ESP_OK) {
            s_flags = s_saved_flags = fl;
        }
        nvs_close(h);
    }
    /* Power-on with an RTC: restore its time before anything shows a clock.
     * A software restart needs none (s_synced and the system time survive). */
    if (s_synced != SYNCED_MAGIC && muse_board && muse_board->rtc_read) {
        int64_t ms;
        if (muse_board->rtc_read(&ms) == ESP_OK && ms / 1000 >= VALID_AFTER) {
            struct timeval tv = { .tv_sec = (time_t)(ms / 1000), .tv_usec = (suseconds_t)((ms % 1000) * 1000) };
            settimeofday(&tv, NULL);
            portENTER_CRITICAL(&s_mux);
            s_synced = SYNCED_MAGIC;
            portEXIT_CRITICAL(&s_mux);
            ESP_LOGI(TAG, "time restored from the board RTC");
        }
    }
}

void muse_clock_set(int64_t unix_ms, bool has_offset, int16_t offset_min, bool has_flags, uint8_t flags, bool store)
{
    load();
    /* INT64_MIN: a preferences-only update (the settings Time group before the
     * clock is synced) — keep the time and the unset state, apply offset/flags. */
    bool has_time = unix_ms != INT64_MIN;
    if (has_time) {
        struct timeval tv = { .tv_sec = (time_t)(unix_ms / 1000), .tv_usec = (suseconds_t)((unix_ms % 1000) * 1000) };
        if (tv.tv_usec < 0) {
            tv.tv_sec -= 1;
            tv.tv_usec += 1000000;
        }
        settimeofday(&tv, NULL);
    }
    portENTER_CRITICAL(&s_mux);
    if (has_offset) {
        s_offset = offset_min;
    }
    if (has_flags) {
        s_flags = flags;
    }
    bool first = s_synced != SYNCED_MAGIC;
    if (has_time) {
        s_synced = SYNCED_MAGIC;
    }
    int16_t off = s_offset;
    uint8_t fl = s_flags;
    portEXIT_CRITICAL(&s_mux);
    if (store && (off != s_saved_offset || fl != s_saved_flags)) {
        /* Only when they change: no flash write on every connection. */
        nvs_handle_t h;
        if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_i16(h, MUSE_CLOCK_KEY_OFFSET, off);
            nvs_set_u8(h, "flags", fl);
            if (nvs_commit(h) == ESP_OK) {
                s_saved_offset = off;
                s_saved_flags = fl;
            }
            nvs_close(h);
        }
    }
    ESP_LOGI(TAG, "set from the phone%s: UTC offset %+d min, %s clock%s", first ? " (first since power-on)" : "",
             off, fl & 1 ? "24-hour" : "12-hour", store ? "" : " (not stored: no token proof)");
    if (has_time) {
        rtc_hold();
    }
}

void muse_clock_forget_owner(void)
{
    load();
    portENTER_CRITICAL(&s_mux);
    s_offset = CLOCK_DEFAULT_OFFSET_MIN;
    s_flags = CLOCK_DEFAULT_FLAGS;
    /* Sentinels: the next owner's choice is stored, any value (NVS is erased). */
    s_saved_offset = INT16_MIN;
    s_saved_flags = 0xFF;
    portEXIT_CRITICAL(&s_mux);
}

void muse_clock_get(int64_t *unix_ms, int16_t *offset_min, uint8_t *flags)
{
    load();
    struct timeval tv;
    gettimeofday(&tv, NULL);
    *unix_ms = s_synced == SYNCED_MAGIC ? (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000 : INT64_MIN;
    *offset_min = s_offset;
    *flags = s_flags;
}

bool muse_clock_local(struct tm *out)
{
    int64_t ms;
    int16_t off;
    uint8_t fl;
    muse_clock_get(&ms, &off, &fl);
    if (ms == INT64_MIN) {
        return false;
    }
    time_t t = (time_t)(ms / 1000) + (time_t)off * 60;
    gmtime_r(&t, out);
    return true;
}

bool muse_clock_24h(void)
{
    load();
    return s_flags & 1;
}

void muse_clock_poll(void)
{
    load();
    /* One SNTP client for the whole chip: device-key auth starts it at boot
     * (its own server, its own callback); daily wake follows it the same way.
     * Only start one if nothing has, and only with Wi-Fi up — offline this
     * does nothing and the RTC/phone time (or the unset state) stands. */
    if (!s_ntp_started) {
        if (esp_sntp_enabled()) {
            s_ntp_started = true;
        } else if (muse_wifi_connected()) {
            const esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(NTP_SERVER);
            if (esp_netif_sntp_init(&cfg) == ESP_OK) {
                s_ntp_started = true;
                ESP_LOGI(TAG, "NTP started (%s)", NTP_SERVER);
            } else if (!s_ntp_err_logged) {
                s_ntp_err_logged = true;
                ESP_LOGW(TAG, "NTP client couldn't start: retrying quietly");
            }
        }
    }
    if (!s_ntp_started) {
        return;
    }
    /* lwIP sets the system time itself; a COMPLETED edge is a fresh answer
     * (the status stays COMPLETED between the hourly polls). Mark the clock
     * valid and hold the answer in the RTC. */
    sntp_sync_status_t st = sntp_get_sync_status();
    bool edge = st == SNTP_SYNC_STATUS_COMPLETED && s_last_sync != SNTP_SYNC_STATUS_COMPLETED;
    s_last_sync = st;
    struct timeval tv;
    gettimeofday(&tv, NULL);
    if (tv.tv_sec < VALID_AFTER) {
        return;
    }
    if (!edge) {
        /* No further edge comes between the hourly polls: refresh the RTC
         * daily so its crystal drift (~1.7 s/day) doesn't accumulate. */
        if (st == SNTP_SYNC_STATUS_COMPLETED && tv.tv_sec - s_rtc_held_s >= 86400) {
            rtc_hold();
        }
        return;
    }
    portENTER_CRITICAL(&s_mux);
    s_synced = SYNCED_MAGIC;
    portEXIT_CRITICAL(&s_mux);
    rtc_hold();
    ESP_LOGI(TAG, "NTP synced");
}
