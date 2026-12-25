# Copyright (c) 2026 butter
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""The production Edge TTS worker (components/muse/muse_tts_edge.c), compiled
against pthread-backed FreeRTOS fakes and a scripted websocket client whose
server runs on its own thread — the fetch task, the websocket task and the
session-side reader are three real threads, as on the device (#326's threaded
worker tests).

Verified: ring backpressure never drops bytes (the producer waits for room),
cancel unblocks a producer waiting on a full ring and stale bytes never reach
the next request, the stream watchdog is progress-based (a slow but producing
server outlives the stall window; a silent one fails), and a failed handshake
fails the request. Connection reuse: several sentences ride one WSS client
(one init, many turns), an idle drop reconnects on the next sentence, a prior
turn's late bytes are generation-dropped, and cancel / session end close the
retained socket. EDGE_STALL_MS is shortened at compile time so the watchdog
cases run in seconds; the production default is 30 s.
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'

FREERTOS_H = r"""
#pragma once
#include <stdint.h>
typedef int BaseType_t;
typedef unsigned int UBaseType_t;
typedef uint32_t TickType_t;
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define pdFAIL 0
#define portMAX_DELAY ((TickType_t)0xffffffffu)
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
"""

SEMPHR_H = r"""
#pragma once
#include "freertos/FreeRTOS.h"
typedef struct fake_sem *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t wait);
BaseType_t xSemaphoreGive(SemaphoreHandle_t s);
"""

EVENT_GROUPS_H = r"""
#pragma once
#include "freertos/FreeRTOS.h"
typedef struct fake_eg *EventGroupHandle_t;
typedef uint32_t EventBits_t;
#define BIT0 (1u << 0)
EventGroupHandle_t xEventGroupCreate(void);
EventBits_t xEventGroupWaitBits(EventGroupHandle_t eg, EventBits_t bits, BaseType_t clear,
                                BaseType_t all, TickType_t wait);
EventBits_t xEventGroupSetBits(EventGroupHandle_t eg, EventBits_t bits);
"""

TASK_H = r"""
#pragma once
#include "freertos/FreeRTOS.h"
typedef void (*TaskFunction_t)(void *);
typedef void *TaskHandle_t;
void vTaskDelay(TickType_t ticks);
"""

IDF_ADDITIONS_H = r"""
#pragma once
#include "freertos/task.h"
BaseType_t xTaskCreateWithCaps(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                               UBaseType_t prio, TaskHandle_t *out, uint32_t caps);
"""

WEBSOCKET_H = r"""
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
typedef int esp_err_t;
#define ESP_OK 0
typedef const char *esp_event_base_t;
typedef struct fake_ws *esp_websocket_client_handle_t;
enum {
    WEBSOCKET_EVENT_CONNECTED = 1,
    WEBSOCKET_EVENT_DISCONNECTED,
    WEBSOCKET_EVENT_DATA,
    WEBSOCKET_EVENT_ERROR,
    WEBSOCKET_EVENT_CLOSED,
    WEBSOCKET_EVENT_ANY,
};
#define WEBSOCKET_TRANSPORT_OVER_SSL 1
typedef struct {
    const char *uri;
    int transport;
    esp_err_t (*crt_bundle_attach)(void *);
    const char *user_agent;
    const char *headers;
    int buffer_size;
    int disable_auto_reconnect;
    int disable_pingpong_discon;
    int network_timeout_ms;
    int task_stack;
    int task_prio;
} esp_websocket_client_config_t;
typedef struct {
    int esp_ws_handshake_status_code;
} esp_ws_error_handle_t;
typedef struct {
    const char *data_ptr;
    int data_len;
    int payload_len;
    int payload_offset;
    uint8_t op_code;
    esp_ws_error_handle_t error_handle;
} esp_websocket_event_data_t;
typedef void (*ws_event_cb)(void *, esp_event_base_t, int32_t, void *);
esp_websocket_client_handle_t esp_websocket_client_init(const esp_websocket_client_config_t *cfg);
esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t w, int32_t id, ws_event_cb cb, void *arg);
esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t w);
int esp_websocket_client_send_text(esp_websocket_client_handle_t w, const char *data, int len, TickType_t wait);
esp_err_t esp_websocket_client_close(esp_websocket_client_handle_t w, TickType_t wait);
esp_err_t esp_websocket_client_destroy(esp_websocket_client_handle_t w);
bool esp_websocket_client_is_connected(esp_websocket_client_handle_t w);
"""

HARNESS = r"""
/* pthread-backed FreeRTOS, a scripted websocket server thread, and the cases. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "freertos/idf_additions.h"
#include "esp_websocket_client.h"
#include "esp_heap_caps.h"
#include "muse_tts_edge.h"

struct fake_sem { pthread_mutex_t m; };
SemaphoreHandle_t xSemaphoreCreateMutex(void) {
    struct fake_sem *s = calloc(1, sizeof *s);
    pthread_mutex_init(&s->m, NULL);
    return s;
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t wait) {
    int rc = wait == 0 ? pthread_mutex_trylock(&s->m) : pthread_mutex_lock(&s->m);
    return rc == 0 ? pdTRUE : pdFALSE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { pthread_mutex_unlock(&s->m); return pdTRUE; }

struct fake_eg { pthread_mutex_t m; pthread_cond_t c; EventBits_t bits; };
EventGroupHandle_t xEventGroupCreate(void) {
    struct fake_eg *eg = calloc(1, sizeof *eg);
    pthread_mutex_init(&eg->m, NULL);
    pthread_cond_init(&eg->c, NULL);
    return eg;
}
EventBits_t xEventGroupWaitBits(EventGroupHandle_t eg, EventBits_t bits, BaseType_t clear,
                                BaseType_t all, TickType_t wait) {
    (void)all; (void)wait;   /* the provider only waits forever for any bit */
    pthread_mutex_lock(&eg->m);
    while (!(eg->bits & bits)) pthread_cond_wait(&eg->c, &eg->m);
    EventBits_t got = eg->bits & bits;
    if (clear) eg->bits &= ~bits;
    pthread_mutex_unlock(&eg->m);
    return got;
}
EventBits_t xEventGroupSetBits(EventGroupHandle_t eg, EventBits_t bits) {
    pthread_mutex_lock(&eg->m);
    eg->bits |= bits;
    pthread_cond_broadcast(&eg->c);
    pthread_mutex_unlock(&eg->m);
    return eg->bits;
}
void vTaskDelay(TickType_t ticks) { usleep((useconds_t)ticks * 1000); }
struct fake_task_start { TaskFunction_t fn; void *arg; };
static void *task_trampoline(void *p) {
    struct fake_task_start *t = p;
    struct fake_task_start copy = *t;
    free(t);
    copy.fn(copy.arg);
    return NULL;
}
BaseType_t xTaskCreateWithCaps(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                               UBaseType_t prio, TaskHandle_t *out, uint32_t caps) {
    (void)name; (void)stack; (void)prio; (void)out; (void)caps;
    struct fake_task_start *t = malloc(sizeof *t);
    t->fn = fn;
    t->arg = arg;
    pthread_t th;
    if (pthread_create(&th, NULL, task_trampoline, t)) { free(t); return pdFAIL; }
    pthread_detach(th);
    return pdPASS;
}
uint32_t esp_random(void) { return (uint32_t)rand(); }
esp_err_t esp_crt_bundle_attach(void *conf) { (void)conf; return ESP_OK; }
typedef enum { NOISE_DEVICE_KEY_TIME_TRUSTED = 0 } noise_device_key_time_status_t;
noise_device_key_time_status_t noise_device_key_time_trusted_now(uint64_t *now) {
    *now = 1700000000;
    return NOISE_DEVICE_KEY_TIME_TRUSTED;
}
bool muse_tts_drm_token(uint64_t unix_s, char *out) { (void)unix_s; strcpy(out, "test-token"); return true; }

/* ---- The scripted websocket server (one thread per client, as the WS task) ---- */
typedef struct {
    int audio_total;      /* MP3 payload bytes to deliver */
    int chunk;            /* payload bytes per WS message */
    int delay_ms;         /* between messages */
    int stall_ms;         /* a silent pause mid-stream (0: none) */
    int stall_after;      /* bytes delivered before the pause */
    int turn_end;         /* send Path:turn.end after the audio */
    int fail_handshake;   /* deliver ERROR with this status instead of CONNECTED */
    int pattern_base;     /* payload byte i is (base + i) & 0xff: stale bytes show */
    int hdr;              /* binary header length hl (real Path:audio header; 0: none) */
    int split;            /* >0: deliver each message in DATA chunks of this size
                           * with advancing payload_offset (multi-chunk reassembly) */
    int close_after;      /* deliver DISCONNECTED after this turn (idle drop) */
    int late_bytes;       /* stale binary bytes sent after turn.end (old pattern) */
    int late_delay_ms;    /* delay before the late bytes */
} ws_script_t;
static ws_script_t g_script;   /* set before each start(); snapshotted per turn */
static int g_ws_inits;         /* clients created (reuse => 1 across turns) */
static int g_ws_turns;         /* ssml turns served across all clients */
static int g_ws_disconnects;   /* DISCONNECTED events delivered */

struct fake_ws {
    ws_event_cb cb;
    void *arg;
    pthread_t thread;
    int started, stop, sent_ssml, dead, turns;
    pthread_mutex_t m;
    pthread_cond_t c;
};
static void deliver(struct fake_ws *w, int id, esp_websocket_event_data_t *d) {
    if (w->cb) w->cb(w->arg, "WS", id, d);
}
static void *ws_server(void *p) {
    struct fake_ws *w = p;
    ws_script_t s0 = g_script;
    if (s0.fail_handshake) {
        esp_websocket_event_data_t d = {0};
        d.error_handle.esp_ws_handshake_status_code = s0.fail_handshake;
        deliver(w, WEBSOCKET_EVENT_ERROR, &d);
        return NULL;
    }
    deliver(w, WEBSOCKET_EVENT_CONNECTED, NULL);
    for (;;) {   /* one connection serves sequential turns (Edge reuse) */
        pthread_mutex_lock(&w->m);
        while (!w->sent_ssml && !w->stop) pthread_cond_wait(&w->c, &w->m);
        w->sent_ssml = 0;
        pthread_mutex_unlock(&w->m);
        if (w->stop) return NULL;
        ws_script_t s = g_script;   /* this turn's script, set before start() */
        w->turns++;
        g_ws_turns++;
        int sent = 0, paused = 0;
        int hdr = s.hdr;
        uint8_t *frame = malloc((size_t)s.chunk + 2 + hdr);
        assert(frame);
        while (sent < s.audio_total && !w->stop) {
            if (s.stall_ms && !paused && sent >= s.stall_after) {
                paused = 1;
                for (int ms = 0; ms < s.stall_ms && !w->stop; ms += 10) usleep(10 * 1000);
                if (w->stop) break;   /* the close interrupted the pause: nothing more goes */
            }
            int n = s.chunk < s.audio_total - sent ? s.chunk : s.audio_total - sent;
            int msg_len = 2 + hdr + n;
            frame[0] = (uint8_t)(hdr >> 8);
            frame[1] = (uint8_t)(hdr & 0xff);   /* binary: 2-byte big-endian header length */
            for (int i = 0; i < hdr; i++) frame[2 + i] = 0xAA;   /* the header bytes */
            for (int i = 0; i < n; i++) frame[2 + hdr + i] = (uint8_t)(s.pattern_base + sent + i);
            if (s.split > 0) {
                int off = 0;
                while (off < msg_len && !w->stop) {
                    int piece = s.split < msg_len - off ? s.split : msg_len - off;
                    esp_websocket_event_data_t d = {0};
                    d.op_code = off == 0 ? 0x2 : 0x0;   /* first chunk binary, rest continuation */
                    d.data_ptr = (const char *)(frame + off);
                    d.data_len = piece;
                    d.payload_len = msg_len;
                    d.payload_offset = off;
                    deliver(w, WEBSOCKET_EVENT_DATA, &d);
                    off += piece;
                }
            } else {
                esp_websocket_event_data_t d = {0};
                d.op_code = 0x2;
                d.data_ptr = (const char *)frame;
                d.data_len = d.payload_len = msg_len;
                deliver(w, WEBSOCKET_EVENT_DATA, &d);
            }
            sent += n;
            if (s.delay_ms) usleep((useconds_t)s.delay_ms * 1000);
        }
        free(frame);
        if (s.turn_end && !w->stop) {
            const char *te = "Path:turn.end\r\n";
            esp_websocket_event_data_t d = {0};
            d.op_code = 0x1;
            d.data_ptr = te;
            d.data_len = d.payload_len = (int)strlen(te);
            deliver(w, WEBSOCKET_EVENT_DATA, &d);
        }
        if (s.late_bytes && !w->stop) {   /* stale audio trailing this turn */
            if (s.late_delay_ms) usleep((useconds_t)s.late_delay_ms * 1000);
            if (!w->stop) {
                uint8_t late[66];
                int n = s.late_bytes < 64 ? s.late_bytes : 64;
                late[0] = late[1] = 0;
                for (int i = 0; i < n; i++) late[2 + i] = (uint8_t)(s.pattern_base + s.audio_total + i);
                esp_websocket_event_data_t d = {0};
                d.op_code = 0x2;
                d.data_ptr = (const char *)late;
                d.data_len = d.payload_len = 2 + n;
                deliver(w, WEBSOCKET_EVENT_DATA, &d);
            }
        }
        if (w->stop) return NULL;
        if (s.close_after) {   /* the server drops the idle connection */
            w->dead = 1;
            g_ws_disconnects++;
            deliver(w, WEBSOCKET_EVENT_DISCONNECTED, NULL);
            return NULL;
        }
    }
}
esp_websocket_client_handle_t esp_websocket_client_init(const esp_websocket_client_config_t *cfg) {
    assert(cfg && cfg->uri);
    struct fake_ws *w = calloc(1, sizeof *w);
    pthread_mutex_init(&w->m, NULL);
    pthread_cond_init(&w->c, NULL);
    g_ws_inits++;
    return w;
}
esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t w, int32_t id, ws_event_cb cb, void *arg) {
    (void)id;
    w->cb = cb;
    w->arg = arg;
    return ESP_OK;
}
esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t w) {
    w->started = 1;
    return pthread_create(&w->thread, NULL, ws_server, w) ? 1 : ESP_OK;
}
int esp_websocket_client_send_text(esp_websocket_client_handle_t w, const char *data, int len, TickType_t wait) {
    (void)wait;
    if (w->dead || w->stop) return -1;   /* a send on a dropped socket fails */
    if (strstr(data, "Path:ssml")) {
        pthread_mutex_lock(&w->m);
        w->sent_ssml = 1;
        pthread_cond_broadcast(&w->c);
        pthread_mutex_unlock(&w->m);
    }
    return len;
}
bool esp_websocket_client_is_connected(esp_websocket_client_handle_t w) {
    return w && w->started && !w->stop && !w->dead;
}
esp_err_t esp_websocket_client_close(esp_websocket_client_handle_t w, TickType_t wait) {
    (void)wait;
    pthread_mutex_lock(&w->m);
    w->stop = 1;
    pthread_cond_broadcast(&w->c);
    pthread_mutex_unlock(&w->m);
    if (w->started) pthread_join(w->thread, NULL);
    w->started = 0;
    return ESP_OK;
}
esp_err_t esp_websocket_client_destroy(esp_websocket_client_handle_t w) {
    if (w->started) esp_websocket_client_close(w, 0);
    free(w);
    return ESP_OK;
}

/* ---- Cases ---- */
static const muse_tts_provider_t *p;

/* Reads until DONE (or FAILED), checking every byte against the position
 * pattern: a dropped or stale byte breaks the sequence. Returns the state. */
static muse_tts_state_t drain_checked(size_t expect, int base, int timeout_ms) {
    uint8_t buf[4096];
    size_t total = 0;
    int idle_ms = 0;
    for (;;) {
        size_t n = p->read(buf, sizeof buf);
        if (n) {
            for (size_t i = 0; i < n; i++) {
                if (buf[i] != (uint8_t)(base + total + i)) {
                    fprintf(stderr, "byte %zu: got %02x want %02x\n", total + i, buf[i],
                            (uint8_t)(base + total + i));
                    assert(0);
                }
            }
            total += n;
            idle_ms = 0;
            continue;
        }
        muse_tts_state_t st = p->state();
        if (st == MUSE_TTS_DONE || st == MUSE_TTS_FAILED) {
            if (total != expect) fprintf(stderr, "state %d: total %zu expect %zu\n", (int)st, total, expect);
            assert(total == expect);
            return st;
        }
        assert(st == MUSE_TTS_RUNNING);
        usleep(5 * 1000);
        idle_ms += 5;
        if (idle_ms > timeout_ms) {
            fprintf(stderr, "stuck at %zu of %zu bytes\n", total, expect);
            assert(0);
        }
    }
}

/* More audio than the ring holds, the reader behind: the producer waits for
 * room instead of dropping, and every byte arrives in order. */
static void backpressure_never_drops(void) {
    g_script = (ws_script_t){.audio_total = 200 * 1024, .chunk = 1024, .turn_end = 1};
    assert(p->start("a long reply"));
    usleep(200 * 1000);   /* the ring (128 KiB) fills; the producer blocks on room */
    assert(p->state() == MUSE_TTS_RUNNING);
    assert(drain_checked(200 * 1024, 0, 10000) == MUSE_TTS_DONE);
    p->cancel();
}

/* Cancel while the producer waits on a full ring: it lets go promptly, and the
 * next request's bytes are its own (the old request's pattern never shows). */
static void cancel_unblocks_and_isolates(void) {
    g_script = (ws_script_t){.audio_total = 300 * 1024, .chunk = 1024, .turn_end = 1};
    assert(p->start("one"));
    usleep(200 * 1000);   /* ring full, producer blocked */
    assert(p->state() == MUSE_TTS_RUNNING);
    p->cancel();
    assert(p->state() == MUSE_TTS_IDLE);
    assert(p->read((uint8_t[16]){0}, 16) == 0);   /* the ring was cleared */
    usleep(100 * 1000);   /* the blocked producer and its server let go */
    g_script = (ws_script_t){.audio_total = 4096, .chunk = 512, .turn_end = 1, .pattern_base = 0x80};
    assert(p->start("two"));
    assert(drain_checked(4096, 0x80, 10000) == MUSE_TTS_DONE);
    p->cancel();
}

/* A slow but producing server outlives the stall window (progress-based, not a
 * total-time bound): 60 bytes at 50 ms each is 3 s, past EDGE_STALL_MS here. */
static void slow_producer_survives(void) {
    g_script = (ws_script_t){.audio_total = 60, .chunk = 1, .delay_ms = 50, .turn_end = 1};
    assert(p->start("a slow sentence"));
    assert(drain_checked(60, 0, 10000) == MUSE_TTS_DONE);
    p->cancel();
}

/* A server that goes silent mid-stream fails after the stall window; what
 * arrived before is still readable. */
static void silent_producer_fails(void) {
    g_script = (ws_script_t){.audio_total = 100000, .chunk = 1000, .turn_end = 1,
                             .stall_ms = 10000, .stall_after = 10000};
    assert(p->start("a stalled sentence"));
    assert(drain_checked(10000, 0, 10000) == MUSE_TTS_FAILED);
    p->cancel();
}

/* A refused handshake fails the request (both attempts). */
static void handshake_failure(void) {
    g_script = (ws_script_t){.fail_handshake = 403};
    assert(p->start("no clock luck"));
    int idle_ms = 0;
    while (p->state() != MUSE_TTS_FAILED && idle_ms < 10000) {
        usleep(10 * 1000);
        idle_ms += 10;
    }
    assert(p->state() == MUSE_TTS_FAILED);
    p->cancel();
}

/* Multi-chunk reassembly (payload_offset > 0) with a real binary header
 * (hl > 0): each message arrives in 64-byte DATA pieces, the header is
 * stripped, and every payload byte arrives in order (A4 / E2). */
static void multichunk_real_header(void) {
    g_script = (ws_script_t){.audio_total = 4096, .chunk = 1024, .hdr = 10, .split = 64, .turn_end = 1};
    assert(p->start("a reassembled reply"));
    assert(drain_checked(4096, 0, 10000) == MUSE_TTS_DONE);
    p->cancel();
}

/* An oversized message (payload_len > FRAME_CAP) fails the request loudly
 * instead of silently dropping the frame and hanging (A4). */
static void oversize_fails(void) {
    g_script = (ws_script_t){.audio_total = 5000, .chunk = 5000, .turn_end = 1};
    assert(p->start("too big"));
    assert(drain_checked(0, 0, 10000) == MUSE_TTS_FAILED);
    p->cancel();
}

/* The 4097-byte boundary delivered as 4096 + 1: the tail at offset 4096
 * exceeds FRAME_CAP, so the request fails rather than stalling (A4). */
static void oversize_boundary_fails(void) {
    g_script = (ws_script_t){.audio_total = 4095, .chunk = 4095, .split = 4096, .turn_end = 1};
    assert(p->start("boundary"));
    assert(drain_checked(0, 0, 10000) == MUSE_TTS_FAILED);
    p->cancel();
}

/* Three sentences of one reply ride a single WSS connection: one client init,
 * three turns, every byte of each turn in order (the reuse win). */
static void multi_turn_reuse(void) {
    g_script = (ws_script_t){.audio_total = 4096, .chunk = 512, .turn_end = 1};
    assert(p->start("first sentence"));
    assert(drain_checked(4096, 0, 10000) == MUSE_TTS_DONE);
    g_script = (ws_script_t){.audio_total = 8192, .chunk = 1024, .turn_end = 1, .pattern_base = 0x40};
    assert(p->start("second sentence"));
    assert(drain_checked(8192, 0x40, 10000) == MUSE_TTS_DONE);
    g_script = (ws_script_t){.audio_total = 2048, .chunk = 256, .turn_end = 1, .pattern_base = 0x90};
    assert(p->start("third sentence"));
    assert(drain_checked(2048, 0x90, 10000) == MUSE_TTS_DONE);
    assert(g_ws_inits == 1);
    assert(g_ws_turns == 3);
    p->cancel();
}

/* The server drops the idle connection after a turn; the next sentence
 * reconnects transparently and streams cleanly on the fresh socket. */
static void reconnect_after_idle_drop(void) {
    g_script = (ws_script_t){.audio_total = 4096, .chunk = 512, .turn_end = 1, .close_after = 1};
    assert(p->start("before the drop"));
    assert(drain_checked(4096, 0, 10000) == MUSE_TTS_DONE);
    int idle_ms = 0;
    while (!g_ws_disconnects && idle_ms < 5000) { usleep(10 * 1000); idle_ms += 10; }
    assert(g_ws_disconnects == 1);
    g_script = (ws_script_t){.audio_total = 4096, .chunk = 512, .turn_end = 1, .pattern_base = 0x60};
    assert(p->start("after the drop"));
    assert(drain_checked(4096, 0x60, 10000) == MUSE_TTS_DONE);
    assert(g_ws_inits == 2);
    assert(g_ws_turns == 2);
    p->cancel();
}

/* A previous turn's late audio trails its turn.end on the reused socket: the
 * turn gate drops it in the gap before the next turn, so the next turn's bytes
 * stay its own. */
static void stale_turn_bytes_dropped(void) {
    g_script = (ws_script_t){.audio_total = 4096, .chunk = 512, .turn_end = 1,
                             .late_bytes = 32, .late_delay_ms = 100};
    assert(p->start("turn with a late tail"));
    assert(drain_checked(4096, 0, 10000) == MUSE_TTS_DONE);
    usleep(200 * 1000);   /* the late tail lands after turn.end, before the next turn */
    g_script = (ws_script_t){.audio_total = 8192, .chunk = 512, .turn_end = 1, .pattern_base = 0x70};
    assert(p->start("clean turn"));
    assert(drain_checked(8192, 0x70, 10000) == MUSE_TTS_DONE);
    assert(g_ws_inits == 1);
    p->cancel();
}

/* Cancel at turn end closes the retained socket: the next reply reconnects
 * rather than reusing it. */
static void cancel_closes_retained(void) {
    g_script = (ws_script_t){.audio_total = 4096, .chunk = 512, .turn_end = 1};
    assert(p->start("a sentence"));
    assert(drain_checked(4096, 0, 10000) == MUSE_TTS_DONE);
    assert(g_ws_inits == 1);
    p->cancel();
    g_script = (ws_script_t){.audio_total = 4096, .chunk = 512, .turn_end = 1, .pattern_base = 0x30};
    assert(p->start("next reply"));
    assert(drain_checked(4096, 0x30, 10000) == MUSE_TTS_DONE);
    assert(g_ws_inits == 2);
    p->cancel();
}

/* The session-end hook closes the retained socket; a later reply reconnects. */
static void session_end_closes(void) {
    g_script = (ws_script_t){.audio_total = 4096, .chunk = 512, .turn_end = 1};
    assert(p->start("a sentence"));
    assert(drain_checked(4096, 0, 10000) == MUSE_TTS_DONE);
    muse_tts_edge_session_end();
    g_script = (ws_script_t){.audio_total = 4096, .chunk = 512, .turn_end = 1, .pattern_base = 0x50};
    assert(p->start("after session end"));
    assert(drain_checked(4096, 0x50, 10000) == MUSE_TTS_DONE);
    assert(g_ws_inits == 2);
    p->cancel();
}

int main(int argc, char **argv) {
    assert(argc == 2);
    muse_tts_edge_init();
    p = muse_tts_edge_provider();
    assert(p && p->state() == MUSE_TTS_IDLE);
    switch (atoi(argv[1])) {
    case 0: backpressure_never_drops(); break;
    case 1: cancel_unblocks_and_isolates(); break;
    case 2: slow_producer_survives(); break;
    case 3: silent_producer_fails(); break;
    case 4: handshake_failure(); break;
    case 5: multichunk_real_header(); break;
    case 6: oversize_fails(); break;
    case 7: oversize_boundary_fails(); break;
    case 8: multi_turn_reuse(); break;
    case 9: reconnect_after_idle_drop(); break;
    case 10: stale_turn_bytes_dropped(); break;
    case 11: cancel_closes_retained(); break;
    case 12: session_end_closes(); break;
    default: return 2;
    }
    return 0;
}
"""


class EdgeWorker(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        stubs = out / 'stubs'
        (stubs / 'freertos').mkdir(parents=True)
        (stubs / 'freertos/FreeRTOS.h').write_text(FREERTOS_H)
        (stubs / 'freertos/semphr.h').write_text(SEMPHR_H)
        (stubs / 'freertos/event_groups.h').write_text(EVENT_GROUPS_H)
        (stubs / 'freertos/task.h').write_text(TASK_H)
        (stubs / 'freertos/idf_additions.h').write_text(IDF_ADDITIONS_H)
        (stubs / 'esp_websocket_client.h').write_text(WEBSOCKET_H)
        (stubs / 'esp_log.h').write_text(
            '#pragma once\n#define ESP_LOGI(t, ...) ((void)0)\n'
            '#define ESP_LOGW(t, ...) ((void)0)\n#define ESP_LOGE(t, ...) ((void)0)\n')
        (stubs / 'esp_heap_caps.h').write_text(
            '#pragma once\n#include <stdlib.h>\n#define MALLOC_CAP_SPIRAM 1\n#define MALLOC_CAP_8BIT 2\n'
            '#define heap_caps_malloc(n, caps) malloc(n)\n')
        (stubs / 'esp_random.h').write_text('#pragma once\n#include <stdint.h>\nuint32_t esp_random(void);\n')
        (stubs / 'esp_crt_bundle.h').write_text(
            '#pragma once\ntypedef int esp_err_t;\nesp_err_t esp_crt_bundle_attach(void *conf);\n')
        (stubs / 'noise_device_key_time.h').write_text(
            '#pragma once\n#include <stdint.h>\n'
            'typedef enum { NOISE_DEVICE_KEY_TIME_TRUSTED = 0 } noise_device_key_time_status_t;\n'
            'noise_device_key_time_status_t noise_device_key_time_trusted_now(uint64_t *now);\n')
        # NVS overrides absent: nvs_open fails, the compiled defaults stay.
        (stubs / 'nvs.h').write_text(
            '#pragma once\n#include <stddef.h>\ntypedef int esp_err_t;\n'
            'typedef unsigned int nvs_handle_t;\n#define NVS_READONLY 0\n#define NVS_READWRITE 1\n'
            'static inline esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h) '
            '{ (void)ns; (void)mode; (void)h; return -1; }\n'
            'static inline void nvs_close(nvs_handle_t h) { (void)h; }\n'
            'static inline esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len) '
            '{ (void)h; (void)key; (void)out; (void)len; return -1; }\n')
        (out / 'harness.c').write_text(HARNESS)
        cc = shlex.split(os.environ.get('CC', 'cc'))
        flags = ['-I', str(stubs), '-I', str(MUSE), '-pthread', '-DEDGE_STALL_MS=2000']
        commands = [
            # The production worker, as-is (its unused event-base parameter is
            # the IDF handler signature, not a defect).
            [*cc, '-std=gnu11', '-Wall', '-Wextra', '-Wno-unused-parameter', *flags,
             '-c', str(MUSE / 'muse_tts_edge.c'), '-o', str(out / 'edge.o')],
            # The shared streaming core the worker delivers through.
            [*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', *flags,
             '-c', str(MUSE / 'muse_tts_stream.c'), '-o', str(out / 'stream.o')],
            [*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', *flags,
             str(out / 'harness.c'), str(out / 'edge.o'), str(out / 'stream.o'),
             '-o', str(out / 'edge')],
        ]
        for command in commands:
            result = subprocess.run(command, capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'edge'

    def run_case(self, case):
        result = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_ring_backpressure_never_drops_bytes(self):
        self.run_case(0)

    def test_cancel_unblocks_the_producer_and_the_next_request_is_isolated(self):
        self.run_case(1)

    def test_a_slow_but_producing_stream_outlives_the_stall_window(self):
        self.run_case(2)

    def test_a_silent_stream_fails_after_the_stall_window(self):
        self.run_case(3)

    def test_a_refused_handshake_fails_the_request(self):
        self.run_case(4)

    def test_multichunk_reassembly_with_a_real_binary_header(self):
        self.run_case(5)

    def test_an_oversized_message_fails_loudly(self):
        self.run_case(6)

    def test_the_4097_byte_boundary_fails_loudly(self):
        self.run_case(7)

    def test_multiple_sentences_reuse_one_connection(self):
        self.run_case(8)

    def test_an_idle_drop_reconnects_on_the_next_sentence(self):
        self.run_case(9)

    def test_a_previous_turns_late_bytes_are_dropped(self):
        self.run_case(10)

    def test_cancel_closes_the_retained_connection(self):
        self.run_case(11)

    def test_session_end_closes_the_retained_connection(self):
        self.run_case(12)


if __name__ == '__main__':
    unittest.main()