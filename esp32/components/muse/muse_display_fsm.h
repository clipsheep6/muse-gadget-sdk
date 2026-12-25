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
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Keep the previous OFF value for diagnostics. Dimmed screens remain interactive. */
typedef enum {
    MUSE_DISPLAY_L2_RENDER = 0,   /* full UI, LVGL continuous flush */
    MUSE_DISPLAY_L0_OFF = 2,          /* SLPIN, asleep (upstream owns the power path) */
} muse_display_state_t;

/* Registers the seams (key-roles L2 raise, feedback flash-frame), presets the
 * factory brightness default and starts the FSM task. Call once at startup
 * before muse_app_run (the muse_glue.c precedent). */
void muse_display_fsm_init(void);

/* The display power state now (any task). */
muse_display_state_t muse_display_fsm_state(void);

/* Explicit upgrade to L2 full UI (a user action). The key-roles idle-single
 * seam calls this; any task, cheap (signals the FSM task, never blocks). */
void muse_display_fsm_raise(void);

/* User brightness (FR-16): applies now and persists to NVS through the existing
 * settings path (the control bar, P1-T9, uses this). Clamped to the readable
 * floor..100. The FSM's own idle dim is a temporary override, never persisted. */
void muse_display_fsm_set_brightness(int pct);
int muse_display_fsm_brightness(void);

#ifdef __cplusplus
}
#endif