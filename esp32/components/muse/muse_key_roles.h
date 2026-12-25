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

/*
 * Product key roles (SPEC §5.4): classifies the board's key edges into
 * semantic gestures (hold-to-talk, single/double click, aux short/double/
 * long) and dispatches them by device state. Board-specific mapping stays
 * board-side (muse_board_t.poll_buttons); this module is the shared product
 * logic, plugged into the input task via muse_input_set_edge_filter().
 *
 * Downstream modules register seams (muse_key_roles_set_hooks): the replay
 * cache (P1-T7), the display FSM's L2 raise (P1-T8), the feedback engine's
 * window earcon (P1-T5). Without a seam the dispatch degrades to the L0
 * baseline (key interrupt = immediate cancel) and logs, never fabricates.
 */

/* Registers the edge filter. Call before muse_input_start() (muse_glue.c).
 * single_key: the board has one readable key (AIDOL mode key, GPIO47):
 * long-press while unprovisioned enters provisioning instead of talk. */
void muse_key_roles_init(bool single_key);

typedef struct {
    /* Reply playback's first click: pause at once, keep the replay cache.
     * false: pause unavailable — the click falls back to L0 cancel. */
    bool (*playback_pause)(void);
    /* Replay the last cached reply from the start (double click).
     * false: nothing cached / replay unavailable. */
    bool (*replay)(void);
    /* Playback paused, the double window expired with no second click: the
     * turn is cancelled (cancel_turn) and the paused reply loop must end.
     * NULL: only the cancel runs (the loop ends on its own cancel path). */
    void (*playback_stop)(void);
    /* Mode B idle single click: raise interaction depth to L2 (P1-T8). */
    void (*idle_single)(void);
    /* Screen-off volume window entered/left (B1): the feedback engine's
     * short confirmation earcon. Phase-2 wiring (P2-T6). */
    void (*volume_window)(bool on);
} muse_key_roles_hooks_t;

/* Any task. Each non-NULL field is kept, so modules register their own seams
 * without clobbering another's (replay T7, L2 T8, earcon T5). NULL clears all. */
void muse_key_roles_set_hooks(const muse_key_roles_hooks_t *hooks);

/* The L2 raise seam on its own (P1-T8 display FSM): idle single click in
 * screen-on ambient raises interaction depth to L2. A dedicated setter so the
 * display FSM wires it without clobbering the replay hooks (P1-T7) that share
 * muse_key_roles_set_hooks. Any task; NULL clears. */
void muse_key_roles_set_idle_single(void (*fn)(void));

/* The control-bar overlay seam (P1-T9): while shown() is true the state table
 * reads "settings/control bar" (SPEC §5.4) even though the face tile is still
 * active under the overlay — a short press closes it (close(), any task) and
 * goes home; a hold still starts talk. NULL clears both. */
void muse_key_roles_set_control_overlay(bool (*shown)(void), void (*close)(void));

/* SPEC §4.1 G5: the five timepoints are recorded separately — the ready
 * feedback (ring light, <0.1 s) is NOT the mic opening. Press and gesture
 * confirm (HOLD_MS) are this module's own; the voice/feedback path (P1-T6)
 * notes the other three as they happen. */
typedef enum {
    MUSE_KEY_TP_READY_FEEDBACK,   /* visual ready feedback shown */
    MUSE_KEY_TP_EARCON_END,       /* start earcon finished playing */
    MUSE_KEY_TP_FIRST_SAMPLE,     /* first uplink sample captured (mic open) */
} muse_key_timepoint_t;
void muse_key_roles_note_timepoint(muse_key_timepoint_t tp);

typedef struct {
    int64_t press_us;            /* the key edge */
    int64_t ready_feedback_us;   /* 0: not reached */
    int64_t earcon_end_us;
    int64_t first_sample_us;
    int64_t confirm_us;          /* still held at HOLD_MS: the gesture is talk */
} muse_key_press_log_t;

/* The latest press's timepoints (a tap has confirm_us 0). Any task. */
void muse_key_roles_last_press(muse_key_press_log_t *out);