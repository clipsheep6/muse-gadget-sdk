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

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Product status bar (P1-T11, SPEC §7.1/§7.2/§7.3, FR-14): a battery icon
 * and the wall clock on the face's existing top status row (the row the
 * baseline already fills with mute / Wi-Fi / BLE / battery text — not a
 * second bar). The row is on screen whenever the face is, so wake shows
 * battery and time at a glance (§7.3).
 *
 *  - battery icon + NN% (FR-14): charge bolt while charging, full cell when
 *    charge-done, level otherwise; the number only with a real reading. A
 *    failed gauge read (muse_power_t.unknown) shows a neutral dim empty
 *    outline — never a fake level, charge state or alarm triangle (SPEC §7.1);
 *  - time: muse_clock_local() in the phone-set 12/24-hour style; no valid
 *    time yet shows "--:--", never a default date (SPEC §7.2);
 *  - one 1 s lv_timer (no new task, §9.1) also drives muse_clock_poll():
 *    NTP when Wi-Fi is up, RTC hold on the 216 (muse_board_t rtc hooks).
 *
 * Standby clock (phase 2, SPEC §7.3): MUSE_STANDBY_CLOCK is the reserved
 * gate, off. When it lands, the dark-screen branch of the timer renders the
 * static clock (AMOLED pixel shift / time limit / low brightness, values
 * 待标定) instead of skipping.
 */

/* Build the labels on the face's status row and start the timer. LVGL task,
 * where muse_ui.c builds the row (the registration seam). */
void muse_status_bar_attach(lv_obj_t *status_row);

#ifdef __cplusplus
}
#endif