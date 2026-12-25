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

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Product control UI (P1-T9, SPEC §5.4/§6.1/§6.2, FR-15/FR-16):
 *  - a pull-down control bar (drag from the screen's top edge): brightness
 *    slider, reply-volume slider, mute / do-not-disturb quick switches and a
 *    Settings entry; a tap outside or an inward edge swipe closes it;
 *  - edge-swipe reply volume during playback only: a touch starting in the
 *    left/right edge band with vertical intent adjusts the volume (the shared
 *    muse_volume_swipe.h recognizer rejects horizontal intent, so the inward
 *    back swipe never adjusts);
 *  - boundary clamping (FR-16): volume 0 mutes (replies turn to text), the
 *    non-zero range is clamped to [min audible, max clean] (C-07/C-08) and
 *    quantized to ~6% steps; brightness spans the readable floor..100
 *    (C-09, factory default 70% is the display FSM's preset); top/bottom
 *    hits emit the feedback engine's boundary earcons;
 *  - delayed NVS: adjustments apply at once (codec / brightness preview,
 *    RAM only); one NVS write after the adjustment stops (2 s proposal),
 *    flushed early when the bar closes or the display leaves L2 (before
 *    HOLD / sleep). Everything runs on the LVGL task (§9.1: no new task).
 *
 * Every numeric constant is a calibration placeholder (待标定, SPEC §11.2).
 * The module owns the vertical volume drag when attached: the baseline
 * full-screen drag (any state, any position) conflicts with SPEC §6.1, so
 * muse_ui.c's volume_swipe_allowed() defers to muse_control_ui_owns_volume().
 */

/* Build the (hidden) bar and register the touch observer + debounce timer.
 * LVGL task, at the end of muse_ui_start (the registration seam). A board
 * without touch declines: the baseline drag stays in charge. */
void muse_control_ui_attach(lv_indev_t *indev);

/* Any task: the product gesture rules own the vertical volume drag (the
 * baseline full-screen drag stands down). False before attach / no touch. */
bool muse_control_ui_owns_volume(void);

/* Any task: the control bar is on screen (the key-roles overlay seam reads
 * this: SPEC §5.4 "settings/control bar" row). */
bool muse_control_ui_shown(void);

/* Any task: close the bar and flush pending settings (runs on the LVGL task
 * at its next frame). The key-roles short-press exit calls this. */
void muse_control_ui_close(void);

#ifdef __cplusplus
}
#endif