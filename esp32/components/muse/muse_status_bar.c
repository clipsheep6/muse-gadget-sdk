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

/* Product status bar (muse_status_bar.h): battery icon + wall clock on the
 * face's status row, one 1 s LVGL timer (no new task, §9.1). The timer also
 * drives muse_clock_poll() — NTP/RTC maintenance — on every screen, so the
 * clock keeps syncing while the face is up. */

#include "muse_status_bar.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"

#include "muse_clock.h"
#include "muse_state.h"
#include "muse_ui.h"
#include "muse_ui_scale.h"

static const char *TAG = "muse_status";

#define TICK_MS 1000   /* clock tick + battery poll (待标定) */
#define COLOR_DIM MUSE_UI_COL_DIM

static lv_obj_t *s_batt, *s_time;
static char s_batt_txt[16], s_time_txt[16];   /* last drawn: no per-tick redraw; batt = icon + " NN%" */

/* The battery icon (SPEC §7.1): a failed gauge read is a neutral empty
 * outline, never a fake level; no battery reading at all hides it (USB). */
static const char *batt_symbol(const muse_power_t *p)
{
    if (p->unknown) {
        return LV_SYMBOL_BATTERY_EMPTY;
    }
    if (p->battery_pct < 0) {
        return p->usb ? LV_SYMBOL_USB : "";
    }
    if (p->charge_done) {
        return LV_SYMBOL_BATTERY_FULL;
    }
    if (p->charging) {
        return LV_SYMBOL_CHARGE;
    }
    /* Level thresholds (待标定). */
    if (p->battery_pct >= 90) return LV_SYMBOL_BATTERY_FULL;
    if (p->battery_pct >= 65) return LV_SYMBOL_BATTERY_3;
    if (p->battery_pct >= 40) return LV_SYMBOL_BATTERY_2;
    if (p->battery_pct >= 15) return LV_SYMBOL_BATTERY_1;
    return LV_SYMBOL_BATTERY_EMPTY;
}

/* The wall clock (SPEC §7.2): "--:--" until a valid time exists — never a
 * default date. 12/24-hour follows the phone-set flag (muse_clock). */
static void time_text(char *out, size_t n)
{
    struct tm tm;
    if (!muse_clock_local(&tm)) {
        strlcpy(out, "--:--", n);
        return;
    }
    if (muse_clock_24h()) {
        snprintf(out, n, "%02d:%02d", tm.tm_hour, tm.tm_min);
    } else {
        int h = tm.tm_hour % 12;
        snprintf(out, n, "%d:%02d%s", h ? h : 12, tm.tm_min, tm.tm_hour < 12 ? "am" : "pm");
    }
}

static void tick(lv_timer_t *t)
{
    (void)t;
    muse_clock_poll();   /* NTP/RTC maintenance whatever the screen state */
    if (muse_state_asleep() || muse_ui_dark()) {
        /* Phase-2 standby clock (SPEC §7.3): MUSE_STANDBY_CLOCK renders the
         * static clock here (pixel shift / time limit / low brightness,
         * 待标定). Gate off: nothing to draw on a dark panel. */
#if !CONFIG_MUSE_STANDBY_CLOCK
        return;
#endif
    }
    muse_power_t p = muse_state_power();
    /* FR-14: icon + NN% (only a real reading earns a number). */
    char batt[16];
    if (!p.unknown && p.battery_pct >= 0) {
        snprintf(batt, sizeof(batt), "%s %d%%", batt_symbol(&p), p.battery_pct);
    } else {
        strlcpy(batt, batt_symbol(&p), sizeof(batt));
    }
    static uint32_t last_color;
    bool low = !p.unknown && !p.usb && p.battery_pct >= 0 && p.battery_pct <= 15;
    uint32_t color = p.unknown ? MUSE_UI_COL_DISABLED : low ? MUSE_UI_COL_DANGER : MUSE_UI_COL_ACCENT;
    if (last_color != color) {
        lv_obj_set_style_text_color(s_batt, lv_color_hex(color), 0);
        last_color = color;
    }
    if (strcmp(batt, s_batt_txt) != 0) {
        strlcpy(s_batt_txt, batt, sizeof(s_batt_txt));
        lv_label_set_text(s_batt, s_batt_txt);
    }
    char txt[16];
    time_text(txt, sizeof(txt));
    if (strcmp(txt, s_time_txt) != 0) {
        strlcpy(s_time_txt, txt, sizeof(s_time_txt));
        lv_label_set_text(s_time, s_time_txt);
    }
}

void muse_status_bar_attach(lv_obj_t *status_row)
{
    if (!status_row || s_time) {
        return;
    }
    s_time = lv_label_create(status_row);
    lv_obj_set_style_text_font(s_time, MUSE_UI_FONT_AUX, 0);
    lv_obj_set_style_text_color(s_time, lv_color_hex(COLOR_DIM), 0);
    strlcpy(s_time_txt, "--:--", sizeof(s_time_txt));
    lv_label_set_text(s_time, s_time_txt);
    s_batt = lv_label_create(status_row);
    lv_obj_set_style_text_font(s_batt, MUSE_UI_FONT_AUX, 0);
    lv_obj_set_style_text_color(s_batt, lv_color_hex(COLOR_DIM), 0);
    lv_label_set_text(s_batt, "");
    lv_timer_create(tick, TICK_MS, NULL);
    ESP_LOGI(TAG, "status bar on: battery + clock, %d ms tick (待标定)", TICK_MS);
}