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

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Product settings (P1-T10, SPEC §6.3, PRD FR-13; the 2026-12-22 redesign
 * and IA review): five home groups — Sound & voice (Sound + Voice merged),
 * Display, Network, Privacy, System (Time folded in) — as a full-screen LVGL
 * overlay opened from the control bar's Settings entry. Wake is hidden unless
 * the board has the hardware; Notifications stays hidden until phase 2. Pure
 * black, graphite cards, mint accent, the shared 16/20/28 scale, a colored
 * line icon per group, whole-row targets, compact Close/Back nav, per-layer
 * scroll memory, and English/Chinese at runtime (the Language row in System).
 * Read-only device info lives in System > About; the single full-wipe entry
 * is System > Factory reset. Max depth 3 (home > group > choice/About). Only
 * current-phase items are open; capability-gated items hide on boards without
 * the hardware (SPEC §6.3). Navigation per SPEC §5.4/§6.1: a short main-key
 * press exits to standby (the key-roles overlay seam, composed with the
 * control bar's), the nav control and an inward edge swipe go up one level, a
 * swipe up at the home's bottom dismisses, talk start / sleep auto-close.
 * Everything runs on the LVGL task; no new task (§9.1).
 *
 * Persistence: new keys live in the settings namespace through the
 * muse_settings_product_u8 seam (SPEC §6.2/§6.3); voice mode / provider /
 * voice go through muse_tts_policy (FR-13: a manual choice overrides Auto,
 * persisted in "muse_tts"); Silent / DND / earcon volume persist here and
 * restore into the feedback engine at init. Timezone and 12/24 reuse the
 * clock's own persisted offset/flags (muse_clock), not new keys.
 *
 * The two delete scopes (SPEC §6.3/§8.6) are two separate functions whose
 * ranges must never mix; both ask for a second tap to confirm.
 *
 * Consumer seams wired: the mic-off capture gate (voice loop), the default
 * depth at wake (display FSM), the avatar gate (UI face), retention cleanup
 * and the offline pending list/revoke (muse_offline). Still pending: manual
 * NTP sync (clock NTP, 待标定). Values marked 待标定 are SPEC proposals
 * awaiting on-device calibration.
 */

#if CONFIG_MUSE_SETTINGS_PRODUCT

/* Restore persisted Silent/DND/earcon volume into the feedback engine and
 * take over the key-roles control-overlay seam (composed: control bar OR
 * settings). Call once after muse_app_run returns in the glue: settings NVS
 * and the control UI's attach are up by then (the TTS precedent). */
void muse_settings_product_init(void);

/* Any task: open the settings overlay (runs on the LVGL task). */
void muse_settings_product_show(void);
/* Any task: close it (posts to the LVGL task). */
void muse_settings_product_close(void);
/* Any task: the overlay is on screen (the control bar's gesture guard and
 * the composed key-roles seam read this). */
bool muse_settings_product_shown(void);

/* SPEC §6.3 delete scope 1 (Privacy): conversation records, reply captions,
 * the replay cache and pending offline messages go; account binding, network
 * config and settings stay. */
void muse_settings_product_clear_local_data(void);
/* SPEC §6.3 delete scope 2 (System): factory reset = unbind — account,
 * network config, all settings and all local records go; the existing reset
 * path (muse_link_reset_setup) wipes and reboots into setup. */
void muse_settings_product_factory_reset(void);

/* Stored preferences for their consumers (valid after init; defaults when
 * nothing is stored). */
bool muse_settings_product_mic_off(void);          /* capture gate: the voice loop reads it */
/* The same mic-off store as a RAM read (any task, no NVS): the desktop status
 * row and other per-frame readers use this; Settings writes the one store. */
bool muse_settings_product_mic_off_live(void);
int muse_settings_product_retention_days(void);    /* 7-day design target (待标定) */
int muse_settings_product_default_depth(void);     /* 0=interactive, 2=eyes-free */
bool muse_settings_product_avatar_en(void);
/* Account avatar opt-in (default off): the built-in potato shows and nothing
 * downloads until the user turns this on; separate from the Show avatar gate. */
bool muse_settings_product_account_avatar(void);
/* Eye comfort (Display): warm intensity 0..100, default 0 (no tint). A
 * whole-screen amber overlay on the LVGL system layer, opacity scaled by the
 * value (100 ~= 18% amber); applied live as the slider drags. */
int muse_settings_product_eye_care(void);

#else   /* !CONFIG_MUSE_SETTINGS_PRODUCT */

static inline void muse_settings_product_init(void) {}
static inline void muse_settings_product_show(void) {}
static inline void muse_settings_product_close(void) {}
static inline bool muse_settings_product_shown(void) { return false; }
static inline bool muse_settings_product_mic_off(void) { return false; }
static inline bool muse_settings_product_mic_off_live(void) { return false; }
static inline int muse_settings_product_retention_days(void) { return 7; }
static inline int muse_settings_product_default_depth(void) { return 0; }
static inline bool muse_settings_product_avatar_en(void) { return true; }
static inline bool muse_settings_product_account_avatar(void) { return false; }
static inline int muse_settings_product_eye_care(void) { return 0; }

#endif

#ifdef __cplusplus
}
#endif