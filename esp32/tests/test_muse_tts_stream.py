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

"""The provider-neutral TTS streaming core (components/muse/muse_tts_stream.c,
the concept of upstream PR #326's muse_tts_stream adopted without merging),
compiled against pthread-backed FreeRTOS fakes: the producer and the reader
are real threads, as on the device.

Verified: the bounded ring's backpressure never drops bytes (the producer
waits for room), cancel releases a blocked producer and isolates the next
request, a superseded generation's write is rejected, the progress watchdog
fails a stalled request loudly (and a slow but producing stream outlives the
window), and a provider abort flag releases the producer.

Real-decoder case (#326's decode tests): the real 24 kHz mono MP3 fixture
(components/muse/test_reply.mp3, Edge's output rate) is streamed through a
small bounded ring in Edge-sized 720-byte chunks while the reader decodes
incrementally with the vendored minimp3 and resamples to the speaker's 16 kHz
with the session's production resampler (extracted from muse_chat_session.cpp,
not a copy). The streamed decode must be sample-identical to decoding the
whole file in one pass, and every MP3 byte must arrive in order.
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

FAKES_C = r"""
/* pthread-backed FreeRTOS (the core only needs mutex, event group and delay). */
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"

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
    (void)all; (void)wait;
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
"""

HARNESS = r"""
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "muse_tts_stream.h"
#include "minimp3.h"

#define MIC_RATE 16000
#define MP3_HOLD (1441 + 4)   /* the session's hold: a frame and the next header */

/* The production resampler, extracted from muse_chat_session.cpp. */
"""

HARNESS_TAIL = r"""

static muse_tts_stream_t s;

/* ---- A scripted producer thread ---- */
typedef struct {
    uint32_t gen;
    const uint8_t *data;   /* NULL: byte i is (base + i) & 0xff */
    size_t total;
    int chunk, delay_ms, base;
    const bool *abort;
    bool ok, finish;       /* finish: mark DONE after the last byte */
} prod_t;
static void *producer(void *p) {
    prod_t *pr = p;
    uint8_t pat[4096];
    size_t done = 0;
    while (done < pr->total) {
        size_t n = pr->total - done;
        if (n > (size_t)pr->chunk) n = (size_t)pr->chunk;
        const uint8_t *src;
        if (pr->data) {
            src = pr->data + done;
        } else {
            for (size_t i = 0; i < n; i++) pat[i] = (uint8_t)(pr->base + done + i);
            src = pat;
        }
        if (!muse_tts_stream_write(&s, pr->gen, src, n, pr->abort)) break;
        done += n;
        if (pr->delay_ms) usleep((useconds_t)pr->delay_ms * 1000);
    }
    pr->ok = done == pr->total;
    if (pr->ok && pr->finish) muse_tts_stream_finish(&s, pr->gen, true);
    return NULL;
}

/* Reads until `expect` bytes arrived, checking the position pattern. */
static void drain_checked(size_t expect, int base, int timeout_ms) {
    uint8_t buf[4096];
    size_t total = 0;
    int idle_ms = 0;
    while (total < expect) {
        size_t n = muse_tts_stream_read(&s, buf, sizeof buf);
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
        usleep(5 * 1000);
        idle_ms += 5;
        if (idle_ms > timeout_ms) {
            fprintf(stderr, "stuck at %zu of %zu bytes\n", total, expect);
            assert(0);
        }
    }
}

static uint32_t begin(const char *text) {
    assert(muse_tts_stream_start(&s, text));
    uint32_t gen;
    char *taken = muse_tts_stream_take(&s, &gen);
    assert(taken && !strcmp(taken, text));
    free(taken);
    return gen;
}

/* More audio than the ring holds, the reader behind: the producer waits for
 * room instead of dropping, and every byte arrives in order. */
static void backpressure_never_drops(void) {
    assert(muse_tts_stream_init(&s, 4096, 5000, 5));
    s.ready = true;
    uint32_t gen = begin("a long reply");
    prod_t pr = {.gen = gen, .total = 100 * 1024, .chunk = 1024, .finish = true};
    pthread_t th;
    pthread_create(&th, NULL, producer, &pr);
    usleep(100 * 1000);   /* the ring fills; the producer blocks on room */
    assert(muse_tts_stream_state(&s) == MUSE_TTS_RUNNING);
    drain_checked(100 * 1024, 0, 10000);
    pthread_join(th, NULL);
    assert(pr.ok);
    assert(muse_tts_stream_state(&s) == MUSE_TTS_DONE);
}

/* Cancel while the producer waits on a full ring: it lets go, and the next
 * request's bytes are its own. */
static void cancel_unblocks_and_isolates(void) {
    assert(muse_tts_stream_init(&s, 4096, 5000, 5));
    s.ready = true;
    uint32_t gen = begin("one");
    prod_t pr = {.gen = gen, .total = 300 * 1024, .chunk = 1024};
    pthread_t th;
    pthread_create(&th, NULL, producer, &pr);
    usleep(100 * 1000);
    muse_tts_stream_cancel(&s);
    assert(muse_tts_stream_state(&s) == MUSE_TTS_IDLE);
    assert(muse_tts_stream_read(&s, (uint8_t[16]){0}, 16) == 0);   /* the ring was cleared */
    pthread_join(th, NULL);
    assert(!pr.ok);
    gen = begin("two");
    prod_t pr2 = {.gen = gen, .total = 4096, .chunk = 512, .base = 0x80, .finish = true};
    pthread_create(&th, NULL, producer, &pr2);
    drain_checked(4096, 0x80, 10000);
    pthread_join(th, NULL);
    assert(pr2.ok && muse_tts_stream_state(&s) == MUSE_TTS_DONE);
}

/* A superseded generation's write is rejected outright: its bytes never reach
 * the ring the new request reads. */
static void stale_write_rejected(void) {
    assert(muse_tts_stream_init(&s, 4096, 5000, 5));
    s.ready = true;
    uint32_t old = begin("old");
    muse_tts_stream_cancel(&s);
    uint32_t cur = begin("current");
    assert(old != cur);
    assert(!muse_tts_stream_write(&s, old, (const uint8_t *)"XXXX", 4, NULL));
    assert(muse_tts_stream_read(&s, (uint8_t[16]){0}, 16) == 0);
    assert(muse_tts_stream_write(&s, cur, (const uint8_t *)"\x01\x02\x03\x04", 4, NULL));
    uint8_t buf[8];
    assert(muse_tts_stream_read(&s, buf, sizeof buf) == 4);
    assert(!memcmp(buf, "\x01\x02\x03\x04", 4));
}

/* No reader, a full ring: the progress watchdog fails the request loudly
 * after stall_ms; what arrived before is still readable. */
static void watchdog_fails(void) {
    assert(muse_tts_stream_init(&s, 1024, 300, 5));
    s.ready = true;
    uint32_t gen = begin("stalled");
    uint8_t buf[4096];
    memset(buf, 0xA5, sizeof buf);
    assert(!muse_tts_stream_write(&s, gen, buf, sizeof buf, NULL));
    assert(muse_tts_stream_failed(&s, gen));
    assert(muse_tts_stream_written(&s) == 1024);
    muse_tts_stream_finish(&s, gen, false);
    assert(muse_tts_stream_state(&s) == MUSE_TTS_FAILED);
    uint8_t out[2048];
    size_t total = 0;
    while (total < 1024) {
        size_t n = muse_tts_stream_read(&s, out, sizeof out);
        assert(n);
        for (size_t i = 0; i < n; i++) assert(out[i] == 0xA5);
        total += n;
    }
    assert(total == 1024);
}

/* A slow but producing stream outlives the stall window (progress-based, not
 * a total-time bound): 2000 bytes at 10 per 20 ms is 4 s, past the 300 ms here. */
static void slow_producer_survives(void) {
    assert(muse_tts_stream_init(&s, 1024, 300, 5));
    s.ready = true;
    uint32_t gen = begin("a slow sentence");
    prod_t pr = {.gen = gen, .total = 2000, .chunk = 10, .delay_ms = 20, .finish = true};
    pthread_t th;
    pthread_create(&th, NULL, producer, &pr);
    drain_checked(2000, 0, 15000);
    pthread_join(th, NULL);
    assert(pr.ok && muse_tts_stream_state(&s) == MUSE_TTS_DONE);
}

/* The provider's abort flag (a closed socket) releases a blocked producer. */
static void abort_flag_releases_producer(void) {
    assert(muse_tts_stream_init(&s, 1024, 5000, 5));
    s.ready = true;
    uint32_t gen = begin("a closed socket");
    bool closed = false;
    prod_t pr = {.gen = gen, .total = 8192, .chunk = 256, .abort = &closed};
    pthread_t th;
    pthread_create(&th, NULL, producer, &pr);
    usleep(100 * 1000);   /* ring full, producer blocked */
    closed = true;
    pthread_join(th, NULL);
    assert(!pr.ok);
}

/* ---- Real decoder: the fixture streamed through the ring, decoded live ---- */

static int16_t g_out[512 * 1024];
static size_t g_out_n;
static int g_hz;

/* The session's decode loop shape: hold the tail until the stream ends, then
 * drain; resample each frame to MIC_RATE with state carried across calls. */
static void decode_avail(uint8_t *buf, size_t *len, size_t *off, mp3dec_t *dec,
                         resampler_t *rs, int *rate, int ended, int16_t *out, size_t *out_n) {
    size_t hold = ended ? 0 : MP3_HOLD;
    while (*len - *off > hold) {
        mp3dec_frame_info_t info;
        int16_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
        int samples = mp3dec_decode_frame(dec, buf + *off, (int)(*len - *off), pcm, &info);
        if (!info.frame_bytes) break;
        *off += info.frame_bytes;
        if (!samples) continue;
        assert(info.channels == 1);   /* the fixture is mono, as Edge's output */
        if (*rate != info.hz) {
            resampler_init(rs, info.hz, MIC_RATE);
            *rate = info.hz;
            g_hz = info.hz;
        }
        size_t n = resample(rs, pcm, (size_t)samples, out + *out_n);
        *out_n += n;
    }
    if (*off) {
        memmove(buf, buf + *off, *len - *off);
        *len -= *off;
        *off = 0;
    }
}

static size_t load_fixture(uint8_t *buf, size_t cap) {
    FILE *f = fopen(TEST_MP3_PATH, "rb");
    assert(f);
    size_t len = fread(buf, 1, cap, f);
    fclose(f);
    assert(len > 1000);
    return len;
}

static void real_decoder_streamed_matches_whole_file(void) {
    static uint8_t file[64 * 1024];
    size_t flen = load_fixture(file, sizeof file);
    assert(muse_tts_stream_init(&s, 8192, 10000, 5));   /* a small ring: backpressure engages */
    s.ready = true;
    uint32_t gen = begin("a real spoken reply");
    prod_t pr = {.gen = gen, .data = file, .total = flen, .chunk = 720, .delay_ms = 1, .finish = true};
    pthread_t th;
    pthread_create(&th, NULL, producer, &pr);

    static uint8_t buf[64 * 1024], got[64 * 1024];
    size_t len = 0, off = 0, got_n = 0;
    mp3dec_t dec;
    mp3dec_init(&dec);
    resampler_t rs;
    int rate = 0, ended = 0, idle_ms = 0;
    for (;;) {
        size_t n = muse_tts_stream_read(&s, buf + len, sizeof buf - len);
        if (n) {
            memcpy(got + got_n, buf + len, n);
            got_n += n;
            len += n;
            idle_ms = 0;
        } else {
            muse_tts_state_t st = muse_tts_stream_state(&s);
            if (st == MUSE_TTS_DONE || st == MUSE_TTS_FAILED) ended = 1;
            usleep(2 * 1000);
            idle_ms += 2;
            assert(idle_ms < 15000);
        }
        assert(g_out_n + 2 * MINIMP3_MAX_SAMPLES_PER_FRAME + 8 <= sizeof g_out / sizeof g_out[0]);
        decode_avail(buf, &len, &off, &dec, &rs, &rate, ended, g_out, &g_out_n);
        if (ended && !len) break;
    }
    pthread_join(th, NULL);
    assert(pr.ok);
    assert(muse_tts_stream_state(&s) == MUSE_TTS_DONE);
    /* Every MP3 byte arrived in order through the bounded ring. */
    assert(got_n == flen && !memcmp(got, file, flen));
    /* Real frames at the provider's rate, resampled to the speaker's. */
    assert(g_hz == 24000);
    assert(g_out_n > MIC_RATE);   /* over a second of audible PCM */
    int nonzero = 0;
    for (size_t i = 0; i < g_out_n; i++) nonzero += g_out[i] != 0;
    assert(nonzero > 0);

    /* The reference: the same file decoded in one pass, ended from the start. */
    static int16_t ref[512 * 1024];
    size_t ref_n = 0;
    mp3dec_t dec2;
    mp3dec_init(&dec2);
    resampler_t rs2;
    int rate2 = 0;
    size_t len2 = flen, off2 = 0;
    static uint8_t buf2[64 * 1024];
    memcpy(buf2, file, flen);
    decode_avail(buf2, &len2, &off2, &dec2, &rs2, &rate2, 1, ref, &ref_n);
    assert(len2 == 0);
    assert(g_out_n == ref_n);
    assert(!memcmp(g_out, ref, ref_n * sizeof(int16_t)));
}

int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: backpressure_never_drops(); break;
    case 1: cancel_unblocks_and_isolates(); break;
    case 2: stale_write_rejected(); break;
    case 3: watchdog_fails(); break;
    case 4: slow_producer_survives(); break;
    case 5: abort_flag_releases_producer(); break;
    case 6: real_decoder_streamed_matches_whole_file(); break;
    default: return 2;
    }
    return 0;
}
"""


class StreamCore(unittest.TestCase):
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
        (stubs / 'esp_heap_caps.h').write_text(
            '#pragma once\n#include <stdlib.h>\n#define MALLOC_CAP_SPIRAM 1\n#define MALLOC_CAP_8BIT 2\n'
            '#define heap_caps_malloc(n, caps) malloc(n)\n')
        # The production resampler, extracted from the session (not a copy).
        source = (MUSE / 'muse_chat_session.cpp').read_text()
        resampler = source[source.index('struct resampler_t {'):]
        resampler = resampler[:resampler.index('};') + 3]
        resampler += '\ntypedef struct resampler_t resampler_t;   /* C++ source: bare tag in C */\n'
        resample = source[source.index('static void resampler_init('):source.index('/* ---- Turn: dictation')]
        (out / 'harness.c').write_text(FAKES_C + HARNESS + resampler + '\n' + resample + HARNESS_TAIL)
        cc = shlex.split(os.environ.get('CC', 'cc'))
        flags = ['-I', str(stubs), '-I', str(MUSE), '-I', str(ROOT / 'components/minimp3/include'),
                 '-pthread', '-DTEST_MP3_PATH="' + str(MUSE / 'test_reply.mp3') + '"']
        commands = [
            [*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', *flags,
             '-c', str(MUSE / 'muse_tts_stream.c'), '-o', str(out / 'stream.o')],
            # The vendored decoder compiles as-is, without the harness's -Werror.
            [*cc, '-std=c11', '-Wall', '-Wextra', *flags,
             '-c', str(ROOT / 'components/minimp3/src/minimp3.c'), '-o', str(out / 'minimp3.o')],
            [*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', *flags,
             str(out / 'harness.c'), str(out / 'stream.o'), str(out / 'minimp3.o'),
             '-o', str(out / 'stream')],
        ]
        for command in commands:
            result = subprocess.run(command, capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'stream'

    def run_case(self, case):
        result = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_ring_backpressure_never_drops_bytes(self):
        self.run_case(0)

    def test_cancel_unblocks_the_producer_and_the_next_request_is_isolated(self):
        self.run_case(1)

    def test_a_superseded_generations_write_is_rejected(self):
        self.run_case(2)

    def test_a_stalled_request_fails_after_the_watchdog_window(self):
        self.run_case(3)

    def test_a_slow_but_producing_stream_outlives_the_stall_window(self):
        self.run_case(4)

    def test_a_provider_abort_flag_releases_the_producer(self):
        self.run_case(5)

    def test_real_mp3_streamed_through_the_ring_decodes_identically_to_a_whole_file(self):
        self.run_case(6)


if __name__ == '__main__':
    unittest.main()