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
#include <stddef.h>
#include <stdint.h>

#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Local reply replay cache (P1-T7, SPEC §4.6, PRD FR-03).
 *
 * One PSRAM ring holds the current reply's PCM, tapped at the playback loop's
 * PCM exit (muse_voice.c chat_reply). A double click replays it locally — zero
 * cloud, no re-synthesis. A new reply overwrites the old cache. Once a reply
 * outruns the ring the start is covered: replay is not promised from the start
 * ("Can't replay in full"), and an old entry is never played. With no cache a
 * double click says "Can't replay" and sends nothing; in Silent it makes no
 * sound and only shows the reply's text.
 *
 * The reply's text persists in NVS so a replay (and a reboot, whose audio cache
 * is RAM-only and empty, SPEC §6.3) still has its subtitle.
 *
 * Seams: muse_key_roles' playback_pause / replay / playback_stop hooks (input
 * task) set flags the voice task reads; muse_replay_play() runs on the voice
 * task's idle pass. Every entry point is safe with the feature compiled out
 * (CONFIG_MUSE_REPLAY=n): the inline stubs do nothing, so call sites need no
 * conditionals.
 *
 * Ring capacity (30 s) and the persisted-text cap are SPEC proposals (待标定),
 * to converge against the §9.4 PSRAM budget on device.
 */

#if CONFIG_MUSE_REPLAY

/* Once at startup, after muse_feedback_init (the muse_glue.c precedent):
 * allocates the PSRAM ring, loads the persisted subtitle, registers the key
 * seams. A failed ring allocation only loses replay; voice still runs. */
void muse_replay_init(void);

/* Voice task: a new reply's recording starts (the ring resets; the old cache
 * goes). Call at the top of the reply playback loop. */
void muse_replay_begin(void);

/* Voice task: the PCM exit tap — one chunk just read for playback. Cheap,
 * non-blocking (a ring copy). */
void muse_replay_record(const int16_t *pcm, size_t frames);

/* Voice task: the reply playback loop ended (complete, cancelled or
 * interrupted). Commits what was recorded and persists the reply's subtitle. */
void muse_replay_end(void);

/* Any task: drop the cached audio and the persisted subtitle (P1-T10's
 * clear-local-data scope, SPEC §6.3). After it a double click says
 * "Can't replay" until a new reply records. */
void muse_replay_clear(void);

/* Voice task poll: the first click paused playback (write silence, hold the
 * turn and the cache). */
bool muse_replay_paused(void);

/* Voice task poll: the paused reply must end now (window expired cancel, or a
 * double click asked for replay). */
bool muse_replay_stopping(void);

/* Voice task: a local replay is queued for the idle pass. */
bool muse_replay_pending(void);

/* Voice task, speaker claimed: plays the queued replay from the cache,
 * blocking. `interrupted` (may be NULL) is polled between chunks — true stops
 * playback at once (a press waits in the input queue). */
void muse_replay_play(bool (*interrupted)(void));

#else   /* !CONFIG_MUSE_REPLAY */

static inline void muse_replay_init(void) {}
static inline void muse_replay_begin(void) {}
static inline void muse_replay_record(const int16_t *pcm, size_t frames) { (void)pcm; (void)frames; }
static inline void muse_replay_end(void) {}
static inline void muse_replay_clear(void) {}
static inline bool muse_replay_paused(void) { return false; }
static inline bool muse_replay_stopping(void) { return false; }
static inline bool muse_replay_pending(void) { return false; }
static inline void muse_replay_play(bool (*interrupted)(void)) { (void)interrupted; }

#endif

#ifdef __cplusplus
}
#endif