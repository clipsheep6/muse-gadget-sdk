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

#include "muse_chat.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Offline voice-note queue with flash persistence (P1-T12, SPEC §8.5,
 * PRD FR-12). Extends the baseline kept-note queue (muse_voice.c s_held,
 * CONFIG_MUSE_RESEND_NOTES): every kept note also gets a LittleFS copy on
 * the "files" partition, so a restart loses nothing. The baseline queue is
 * the RAM cache; notes restored after a restart live here as descriptors
 * only and are loaded one at a time for sending (a 512 KiB working set
 * holds one 15 s note, SPEC §8.5 — never all six in RAM).
 *
 * Rules (SPEC §8.5):
 *  - Enqueue confirmation: only a saved note prompts "sends when online";
 *    a note that can't be persisted gets an explicit "not saved" notice.
 *  - Atomic ownership transfer: claim() moves a note PENDING -> SENDING
 *    under the queue lock; revoke() only takes a PENDING note (deletes the
 *    flash copy and the descriptor at once). An in-flight note (claimed,
 *    uploaded, unacknowledged) is never promised revoked.
 *  - No blind retry without a cloud idempotency key (云侧待确认): a note
 *    that went up whole unacknowledged is dropped with a "check the Muse
 *    app" prompt, exactly as the baseline resend rules (muse_resend.h).
 *  - Explicit eviction, never silent: a full quota/partition refuses the
 *    new note with a notice; making room in RAM drops the flash copy too
 *    and says so.
 *  - Atomic commit (write .tmp, fsync, rename) and power-loss recovery
 *    (boot sweeps half-written .tmp files, validates committed notes by
 *    CRC, drops damaged ones with a notice).
 *  - Retention: the user's retention_days (FR-13 privacy group; the
 *    CONFIG_MUSE_OFFLINE_KEEP_DAYS default, 7 proposed, 待标定, serves when
 *    nothing is stored); a note is expired only while the wall clock is
 *    valid — never on a bad clock.
 *  - The mg_queue partition is BLE clip storage and is never borrowed.
 *
 * Quota (CONFIG_MUSE_OFFLINE_QUOTA_BYTES, 2812.5 KiB proposed, 待实测) is
 * the messages' share of the 4 MiB files partition (SPEC §8.5 split:
 * messages 2812.5 / temp 468.75 / avatar 512 / subtitles 128 / FS+safety
 * 174.75 KiB). Every write also checks the filesystem's real free space.
 *
 * Threads: the voice task persists/claims/sends; the settings UI task
 * lists/revokes. A mutex guards the descriptor index; file I/O runs
 * outside it. Every entry point is safe with the feature compiled out
 * (CONFIG_MUSE_OFFLINE_QUEUE=n): the inline stubs do nothing.
 */

#if CONFIG_MUSE_OFFLINE_QUEUE

/* Why a note could not be persisted (the RAM copy may still send this boot). */
typedef enum {
    MUSE_OFFLINE_SAVE_OK = 0,   /* flash copy committed */
    MUSE_OFFLINE_SAVE_FULL,     /* quota or filesystem full: user must clear waiting notes */
    MUSE_OFFLINE_SAVE_NOFS,     /* no files partition / mount failed (old OTA table, damage) */
    MUSE_OFFLINE_SAVE_ERR,      /* write failed or no descriptor slot */
} muse_offline_save_t;

/* One waiting note, for the settings network group's list (P1-T10 wires it). */
typedef struct {
    uint32_t id;
    size_t frames;       /* 16 kHz mono PCM frames */
    int64_t epoch_s;     /* wall clock at enqueue; 0: clock was not valid */
    int tries;
    bool sending;        /* ownership transferred to the sender */
    bool ram_only;       /* no flash copy: a restart loses it */
    bool restored;       /* came back from flash: no RAM PCM until loaded */
} muse_offline_info_t;

/* Once at startup (muse_glue.c, after muse_feedback_init): mounts "files"
 * (the shared avatar mount owner when that is compiled in), sweeps
 * half-written temp files, validates committed notes and rebuilds the
 * index. A missing/unmountable partition only loses persistence: the RAM
 * queue still runs, and every save says "not saved". */
void muse_offline_init(void);

/* Voice task (hold_rec seam): assigns the note an id and commits a flash
 * copy. The id is assigned even when the flash copy fails (the RAM copy
 * stays revocable); *id is 0 only when no descriptor slot was free. */
muse_offline_save_t muse_offline_persist(const int16_t *pcm, size_t frames, uint32_t *id);

/* Voice task (drop_oldest seam): deletes the flash copy and the descriptor.
 * Idempotent; id 0 does nothing. */
void muse_offline_remove(uint32_t id);

/* Voice task, the atomic ownership-transfer point (SPEC §8.5): PENDING ->
 * SENDING under the lock. False when the note is gone (revoked) or already
 * sending: the caller must not send it. id 0 (no descriptor) passes. */
bool muse_offline_claim(uint32_t id);

/* Voice task: a retryable failure returns the note to PENDING. */
void muse_offline_unclaim(uint32_t id);

/* Voice task: the descriptor is gone (revoked or removed) — the RAM copy
 * must be dropped, never sent. id 0 is never gone. */
bool muse_offline_gone(uint32_t id);

/* Settings UI task: revoke a waiting note. True only for a PENDING note:
 * the flash copy and descriptor go at once; the voice task drops the RAM
 * copy on its next pass (gone/claim). A SENDING note returns false — an
 * in-flight note is not promised revoked. */
bool muse_offline_revoke(uint32_t id);

/* Settings UI task: copies up to cap waiting notes (oldest id first);
 * returns the count written. */
int muse_offline_list(muse_offline_info_t *out, int cap);

/* Owner change (muse_voice_notes_forget seam): drops every descriptor and
 * flash copy — none of the last owner's notes goes to the next one. */
void muse_offline_clear(void);

/* Voice task idle pass: rate-limited expiry sweep (only while the wall
 * clock is valid) and boot-damage notice. Cheap when nothing is due. */
void muse_offline_service(void);

/* Voice task: a restored note is waiting (keeps Wi-Fi up, the baseline
 * muse_voice_notes_waiting window). */
bool muse_offline_restored_waiting(void);

/* Voice task: a restored note is due to send (Muse reachable, backoff
 * over; coming within reach restarts the backoff). */
bool muse_offline_restored_due(void);

/* Voice task: claims the oldest restored PENDING note (ownership transfer)
 * and reports its frames; 0 when none. */
uint32_t muse_offline_restored_claim(size_t *frames);

/* Voice task: loads one claimed note's PCM into a fresh PSRAM working
 * buffer (the only restored note in RAM at a time); the caller frees it.
 * NULL: gone, unreadable or out of memory. */
int16_t *muse_offline_load(uint32_t id, size_t *frames);

/* Voice task: the send attempt's outcome. NONE: delivered — flash copy and
 * descriptor go. RETRY: back to PENDING with the resend backoff. REFUSED /
 * UNKNOWN: dropped with the baseline prompts (UNKNOWN says to check the
 * Muse app; no blind retry without a cloud idempotency key, 云侧待确认). */
void muse_offline_restored_result(uint32_t id, muse_chat_fail_t why);

#else   /* !CONFIG_MUSE_OFFLINE_QUEUE */

typedef struct {
    uint32_t id;
    size_t frames;
    int64_t epoch_s;
    int tries;
    bool sending;
    bool ram_only;
    bool restored;
} muse_offline_info_t;

static inline void muse_offline_init(void) {}
static inline void muse_offline_remove(uint32_t id) { (void)id; }
static inline bool muse_offline_claim(uint32_t id) { (void)id; return true; }
static inline void muse_offline_unclaim(uint32_t id) { (void)id; }
static inline bool muse_offline_gone(uint32_t id) { (void)id; return false; }
static inline bool muse_offline_revoke(uint32_t id) { (void)id; return false; }
static inline int muse_offline_list(muse_offline_info_t *out, int cap) { (void)out; (void)cap; return 0; }
static inline void muse_offline_clear(void) {}
static inline void muse_offline_service(void) {}
static inline bool muse_offline_restored_waiting(void) { return false; }
static inline bool muse_offline_restored_due(void) { return false; }
static inline uint32_t muse_offline_restored_claim(size_t *frames) { (void)frames; return 0; }
static inline int16_t *muse_offline_load(uint32_t id, size_t *frames) { (void)id; (void)frames; return NULL; }
static inline void muse_offline_restored_result(uint32_t id, muse_chat_fail_t why) { (void)id; (void)why; }

#endif

#ifdef __cplusplus
}
#endif