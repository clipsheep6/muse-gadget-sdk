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

/*
 * Feedback contract engine (P1-T5): product states/events mapped to feedback
 * channels per docs/design/feedback-contract.md — two tiers (active turn vs ambient
 * notification), earcons, vibration, a brief low-brightness flash-frame and
 * text. Silent suppresses all audio (replies go to text); DND mutes ambient
 * notification sound only, never an active PTT turn. Capability fallback
 * ladder: sound -> vibration (motor present and haptics on) -> brief
 * low-brightness flash-frame -> text; every state keeps at least one
 * perceivable channel. A needed flash-frame that the panel can't show is a
 * panel fault (FR-09), not a normal state.
 *
 * Integration seams (wired by later tasks, reserved here):
 *  - P1-T6 calls muse_feedback_start_preroll() on the voice task before the
 *    mic opens: the start earcon finishes first (pre-roll, first word safe).
 *  - P1-T8's display FSM registers its flash-frame via
 *    muse_feedback_set_flash(); until then the engine's own board-hook
 *    implementation serves (panel_sleep / set_brightness / display_pause).
 *  - P2-T7's notification list reads the unread counter / observes it.
 *  - P1-T12's recovery reads muse_feedback_panel_fault().
 *
 * All earcon frequencies/durations, vibration lengths and flash numbers are
 * calibration placeholders (待标定, SPEC §11.2 / feedback-contract.md).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    /* Active tier: a user-started PTT turn. DND never suppresses these. */
    MUSE_FB_LISTEN_START = 0,   /* rising short tone (~120 ms), pre-roll */
    MUSE_FB_THINKING,           /* soft pulse (optional repeat is the caller's) */
    MUSE_FB_REPLY,              /* the reply itself: TTS audio, caption text */
    MUSE_FB_TURN_END,           /* falling short tone (~100 ms) */
    MUSE_FB_ERROR,              /* low buzz tone (~200 ms) + long vibration */
    /* Ambient tier: device-initiated notifications. DND mutes their sound. */
    MUSE_FB_REPLY_ARRIVED,      /* gentle two-note chime + double vibration */
    MUSE_FB_NEEDS_INPUT,        /* input/approval chime pattern */
    MUSE_FB_LOW_BATTERY,        /* voice announcement is the session's (phase 2) */
    /* Active tier: volume/brightness adjustment boundaries (FR-16), the top
     * and bottom distinguished by pitch (B2). */
    MUSE_FB_BOUND_TOP,
    MUSE_FB_BOUND_BOTTOM,
    MUSE_FB_EVENT_COUNT,
} muse_feedback_event_t;

/* The channels muse_feedback_channels() picks for an event. */
typedef enum {
    MUSE_FB_CH_EARCON  = 1 << 0,   /* synthesized short tone (not for REPLY) */
    MUSE_FB_CH_VIBRATE = 1 << 1,   /* motor, capability-gated (buzz + haptics) */
    MUSE_FB_CH_FLASH   = 1 << 2,   /* brief low-brightness frame, screen off */
    MUSE_FB_CH_TEXT    = 1 << 3,   /* hint caption / the reply's own caption */
} muse_feedback_channel_t;

/* Clears state and installs the default board-hook flash-frame. Call once at
 * startup, before muse_app_run (the muse_glue.c precedent). */
void muse_feedback_init(void);

/* The channels an event would use right now: the contract table under the
 * current Silent/DND, earcon volume and board capabilities. Pure decision,
 * no actuation; never 0 (at least one perceivable channel). */
unsigned muse_feedback_channels(muse_feedback_event_t ev);

/* Fires an event's channels. Any task. Vibration and text go at once; the
 * earcon is queued for muse_feedback_service() on the voice task; the
 * flash-frame runs here and blocks its caller for its brief duration.
 * A missed ambient notification (sound suppressed, no vibration) counts as
 * unread; a needed flash-frame the panel can't show raises the panel fault. */
void muse_feedback_emit(muse_feedback_event_t ev);

/* Voice task only, speaker idle: plays the earcon muse_feedback_emit()
 * queued (latest wins), re-checking the policy at play time. Blocking for
 * the earcon's duration (<200 ms). Wired on the voice task's idle pass and
 * reply wait (muse_voice.c): THINKING/TURN_END/ERROR/REPLY_ARRIVED and the
 * control-bar boundary cues. */
void muse_feedback_service(void);

/* Voice task only: plays the listen-start earcon synchronously and returns
 * true, or returns false at once when the policy suppresses sound (Silent,
 * earcon volume 0). P1-T6 opens the mic only after this returns — the
 * pre-roll gating seam (start earcon finished before mic-open). */
bool muse_feedback_start_preroll(void);

/* Synthesizes an event's earcon into out (16 kHz mono), at most cap frames;
 * returns the frames written, 0 for events without an earcon (REPLY,
 * LOW_BATTERY). Pure: no playback, no hardware — host-testable. */
size_t muse_feedback_render(muse_feedback_event_t ev, int16_t *out, size_t cap);

/* Silent (D2): all audio suppressed, replies to text. The effective state
 * also follows the reply volume: speaker off or volume 0 is Silent
 * (FR-16). The explicit flag is RAM-only; Settings persistence is P1-T10. */
void muse_feedback_set_silent(bool silent);
bool muse_feedback_silent(void);
bool muse_feedback_silent_switch(void);   /* user's own flag, for the settings switch */

/* DND (F1): mutes ambient notification sound only; an active PTT turn's
 * reply is never suppressed. RAM-only; persistence is P1-T10. */
void muse_feedback_set_dnd(bool dnd);
bool muse_feedback_dnd(void);

/* Earcon volume 0..100, separate from the reply volume: at 0 only earcons
 * fall back to the row's non-sound channels, replies are unaffected.
 * RAM-only; persistence is P1-T10. Default low (待标定). */
void muse_feedback_set_earcon_volume(int pct);
int muse_feedback_earcon_volume(void);

/* Unread indicator hook: ambient notifications missed with sound suppressed
 * and no vibration. P2-T7's notification list observes the count and clears
 * it on review; the status-bar indicator is its wiring. */
uint32_t muse_feedback_unread(void);
void muse_feedback_unread_clear(void);
void muse_feedback_set_unread_observer(void (*cb)(uint32_t count));

/* Flash-frame actuator: show a brief low-brightness status frame (ms at pct
 * brightness), never a full light-up, then restore the dark panel. P1-T8's
 * display FSM registers its own; NULL restores the engine's board-hook
 * default. Available when an actuator is registered and the board can drive
 * the panel. */
typedef void (*muse_feedback_flash_fn)(int ms, int pct);
void muse_feedback_set_flash(muse_feedback_flash_fn fn);
bool muse_feedback_flash_available(void);

/* Panel fault (FR-09): a state needed the flash-frame as its perceivable
 * channel (screen off, silent, no motor) and the panel couldn't show it.
 * P1-T12's recovery shows an understandable prompt; clear once the panel is
 * back. */
bool muse_feedback_panel_fault(void);
void muse_feedback_panel_fault_clear(void);

#ifdef __cplusplus
}
#endif