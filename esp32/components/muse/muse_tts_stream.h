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
 * Provider-neutral streaming core for Mode B TTS workers (the concept of
 * upstream PR #326's muse_tts_stream, adopted without merging): one bounded
 * PSRAM ring, one request queue, one generation-based cancel, one producer
 * backpressure watchdog — shared by every provider (Edge WSS, keyed Azure,
 * future ones) so only the transport differs between them.
 *
 * Roles (as on the device):
 *   - the session task calls start/read/state/cancel (never blocks);
 *   - the provider's fetch task waits for a request, takes it, runs the
 *     transport and finishes it;
 *   - the transport's producer (event handler / fetch task) hands bytes over
 *     with muse_tts_stream_write().
 *
 * Backpressure policy: the ring is bounded and the producer WAITS for room —
 * audio bytes are never dropped. A full ring means playback is behind; the
 * producer stalling holds the transport's read with it. Three things release a
 * blocked producer: cancel/start (generation advance), a provider abort flag,
 * or the progress watchdog (stall_ms with no byte accepted fails the request
 * loudly — never a silent gap). The watchdog is progress-based: a slow but
 * producing stream runs as long as it needs.
 *
 * Single-request contract (muse_tts.h): start/cancel advance the generation;
 * a superseded request's bytes are rejected by write() and never reach read().
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "muse_tts.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* Config, set by muse_tts_stream_init(). */
    size_t ring_cap;                 /* bounded ring size (PSRAM bytes) */
    uint32_t stall_ms;               /* producer watchdog: no progress this long fails */
    uint32_t wait_ms;                /* producer poll interval while the ring is full */
    /* Runtime. `lock` guards the ring, queue, generation and flags; providers
     * may take it for their own state kept alongside (voice, close request). */
    uint8_t *ring;
    size_t head, tail, used;
    char *pending_text;              /* queued request text, owned */
    uint32_t pending_gen;
    uint32_t gen;                    /* current generation (start/cancel advance it) */
    muse_tts_state_t state;
    bool failed;                     /* current request flagged failed (gen-gated) */
    size_t written;                  /* bytes accepted this request (stream progress) */
    bool ready;                      /* provider sets true once its fetch task is up */
    SemaphoreHandle_t lock;
    EventGroupHandle_t eg;
} muse_tts_stream_t;

/* Allocates the ring (PSRAM), lock and event group; state IDLE. False when
 * allocation fails (speech stays off). Does not set `ready`: the provider
 * does that after its own fetch task exists. */
bool muse_tts_stream_init(muse_tts_stream_t *s, size_t ring_cap, uint32_t stall_ms,
                          uint32_t wait_ms);

/* ---- Session task (non-blocking) ---- */

/* Queues `text` (copied to PSRAM) as a new request: advances the generation,
 * clears the ring, state RUNNING, wakes the fetch task. False when not ready
 * or the text is empty. */
bool muse_tts_stream_start(muse_tts_stream_t *s, const char *text);
/* Copies up to `len` arrived bytes out; 0 when none or the lock is busy. */
size_t muse_tts_stream_read(muse_tts_stream_t *s, uint8_t *buf, size_t len);
muse_tts_state_t muse_tts_stream_state(const muse_tts_stream_t *s);
/* Drops the request in flight: generation advance, ring cleared, state IDLE,
 * fetch task woken. Harmless when idle. */
void muse_tts_stream_cancel(muse_tts_stream_t *s);

/* ---- Fetch task ---- */

/* Waits for a request (or cancel/kick) to wake the fetch task. */
void muse_tts_stream_wait(muse_tts_stream_t *s);
/* Takes the queued request when it is still current and RUNNING: returns the
 * owned text (caller frees) and its generation, else NULL. */
char *muse_tts_stream_take(muse_tts_stream_t *s, uint32_t *gen);
/* Ends the current request: DONE on success, FAILED otherwise (gen-gated). */
void muse_tts_stream_finish(muse_tts_stream_t *s, uint32_t gen, bool ok);
/* Wakes the fetch task without a request (provider teardown, session end). */
void muse_tts_stream_kick(muse_tts_stream_t *s);

/* ---- Producer (transport context; blocks while the ring is full) ---- */

/* Hands `n` bytes over, waiting for ring room (never drops). True when all
 * were accepted. False (stop producing) when the generation was superseded,
 * the request failed, `abort` (a provider flag read under the stream lock,
 * may be NULL) is set, or the progress watchdog fired — the watchdog also
 * marks the request failed. */
bool muse_tts_stream_write(muse_tts_stream_t *s, uint32_t gen, const uint8_t *p,
                           size_t n, const bool *abort);
/* Flags the current request failed (transport error, oversized message);
 * a blocked producer lets go. Gen-gated: a stale request cannot fail a new one. */
void muse_tts_stream_fail(muse_tts_stream_t *s, uint32_t gen);
/* Lock-free snapshot (safe to call while holding the stream lock). */
bool muse_tts_stream_failed(const muse_tts_stream_t *s, uint32_t gen);

/* Aligned-word snapshots (written under the lock). */
uint32_t muse_tts_stream_gen(const muse_tts_stream_t *s);
size_t muse_tts_stream_written(const muse_tts_stream_t *s);

#ifdef __cplusplus
}
#endif