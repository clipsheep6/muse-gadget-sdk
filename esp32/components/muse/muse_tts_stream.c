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

/* Provider-neutral TTS streaming core. See muse_tts_stream.h for the roles
 * and the backpressure policy. Extracted verbatim from the Edge worker's
 * ring/generation/queue logic so every Mode B provider shares it. */

#include "muse_tts_stream.h"

#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "freertos/task.h"

#define BIT_REQ BIT0

/* ---- Ring (call under s->lock) ---- */

static void ring_clear(muse_tts_stream_t *s) { s->head = s->tail = s->used = 0; }

static size_t ring_write(muse_tts_stream_t *s, const uint8_t *p, size_t n) {
    size_t space = s->ring_cap - s->used;
    if (n > space) n = space;        /* partial write: the caller waits for room (backpressure) */
    size_t first = s->ring_cap - s->head;
    if (first > n) first = n;
    memcpy(s->ring + s->head, p, first);
    if (n > first) memcpy(s->ring, p + first, n - first);
    s->head = (s->head + n) % s->ring_cap;
    s->used += n;
    return n;
}

static size_t ring_read(muse_tts_stream_t *s, uint8_t *p, size_t n) {
    if (n > s->used) n = s->used;
    size_t first = s->ring_cap - s->tail;
    if (first > n) first = n;
    memcpy(p, s->ring + s->tail, first);
    if (n > first) memcpy(p + first, s->ring, n - first);
    s->tail = (s->tail + n) % s->ring_cap;
    s->used -= n;
    return n;
}

bool muse_tts_stream_init(muse_tts_stream_t *s, size_t ring_cap, uint32_t stall_ms,
                          uint32_t wait_ms) {
    s->ring_cap = ring_cap;
    s->stall_ms = stall_ms;
    s->wait_ms = wait_ms;
    s->state = MUSE_TTS_IDLE;
    s->lock = xSemaphoreCreateMutex();
    s->eg = xEventGroupCreate();
    s->ring = heap_caps_malloc(ring_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return s->lock && s->eg && s->ring;
}

/* ---- Session task (non-blocking) ---- */

bool muse_tts_stream_start(muse_tts_stream_t *s, const char *text) {
    if (!s->ready || !text || !text[0]) return false;
    size_t n = strlen(text) + 1;
    char *copy = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!copy) return false;
    memcpy(copy, text, n);
    xSemaphoreTake(s->lock, portMAX_DELAY);
    s->gen++;
    free(s->pending_text);
    s->pending_text = copy;
    s->pending_gen = s->gen;
    s->state = MUSE_TTS_RUNNING;
    s->failed = false;
    s->written = 0;
    ring_clear(s);
    xSemaphoreGive(s->lock);
    xEventGroupSetBits(s->eg, BIT_REQ);
    return true;
}

size_t muse_tts_stream_read(muse_tts_stream_t *s, uint8_t *buf, size_t len) {
    if (!s->ready || !buf || !len) return 0;
    if (xSemaphoreTake(s->lock, 0) != pdTRUE) return 0;
    size_t n = ring_read(s, buf, len);
    xSemaphoreGive(s->lock);
    return n;
}

muse_tts_state_t muse_tts_stream_state(const muse_tts_stream_t *s) {
    return s->state;   /* aligned word read; written under the lock */
}

void muse_tts_stream_cancel(muse_tts_stream_t *s) {
    if (!s->ready) return;
    xSemaphoreTake(s->lock, portMAX_DELAY);
    s->gen++;
    s->state = MUSE_TTS_IDLE;
    s->failed = false;
    free(s->pending_text);
    s->pending_text = NULL;
    ring_clear(s);
    xSemaphoreGive(s->lock);
    xEventGroupSetBits(s->eg, BIT_REQ);   /* wake the fetch task to abort any in-flight request */
}

/* ---- Fetch task ---- */

void muse_tts_stream_wait(muse_tts_stream_t *s) {
    xEventGroupWaitBits(s->eg, BIT_REQ, pdTRUE, pdFALSE, portMAX_DELAY);
}

char *muse_tts_stream_take(muse_tts_stream_t *s, uint32_t *gen) {
    xSemaphoreTake(s->lock, portMAX_DELAY);
    char *text = s->pending_text;
    bool take = text && s->pending_gen == s->gen && s->state == MUSE_TTS_RUNNING;
    if (take) {
        s->pending_text = NULL;
        *gen = s->gen;
    }
    xSemaphoreGive(s->lock);
    return take ? text : NULL;
}

void muse_tts_stream_finish(muse_tts_stream_t *s, uint32_t gen, bool ok) {
    xSemaphoreTake(s->lock, portMAX_DELAY);
    if (gen == s->gen) s->state = ok ? MUSE_TTS_DONE : MUSE_TTS_FAILED;
    xSemaphoreGive(s->lock);
}

void muse_tts_stream_kick(muse_tts_stream_t *s) {
    xEventGroupSetBits(s->eg, BIT_REQ);
}

/* ---- Producer ---- */

bool muse_tts_stream_write(muse_tts_stream_t *s, uint32_t gen, const uint8_t *p,
                           size_t n, const bool *abort) {
    size_t done = 0;
    uint32_t idle_ms = 0;
    while (done < n) {
        xSemaphoreTake(s->lock, portMAX_DELAY);
        if (gen != s->gen || s->failed || (abort && *abort)) {
            xSemaphoreGive(s->lock);
            return false;
        }
        size_t got = ring_write(s, p + done, n - done);
        done += got;
        s->written += got;
        xSemaphoreGive(s->lock);
        if (done >= n) break;
        if (got) {
            idle_ms = 0;
        } else if ((idle_ms += s->wait_ms) >= s->stall_ms) {
            xSemaphoreTake(s->lock, portMAX_DELAY);
            if (gen == s->gen) s->failed = true;
            xSemaphoreGive(s->lock);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(s->wait_ms));
    }
    return true;
}

void muse_tts_stream_fail(muse_tts_stream_t *s, uint32_t gen) {
    xSemaphoreTake(s->lock, portMAX_DELAY);
    if (gen == s->gen) s->failed = true;
    xSemaphoreGive(s->lock);
}

bool muse_tts_stream_failed(const muse_tts_stream_t *s, uint32_t gen) {
    return s->failed && gen == s->gen;   /* snapshot; written under the lock */
}

uint32_t muse_tts_stream_gen(const muse_tts_stream_t *s) {
    return s->gen;   /* aligned word read; written under the lock */
}

size_t muse_tts_stream_written(const muse_tts_stream_t *s) {
    return s->written;   /* aligned word read; written under the lock */
}