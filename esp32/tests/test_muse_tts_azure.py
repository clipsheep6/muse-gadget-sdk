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

"""The production Azure TTS worker (components/muse/muse_tts_azure.c) on the
shared streaming core, compiled against pthread-backed FreeRTOS fakes and a
scripted HTTP client whose response body arrives on the fetch task — the
fetch task and the session-side reader are real threads, as on the device
(the Edge worker's test shape, applied to the keyed provider).

Verified: ring backpressure never drops bytes, cancel unblocks a producer
waiting on a full ring and stale bytes never reach the next request, the
progress watchdog fails a stalled request (a slow but producing server
outlives the window), missing credentials decline start() without a request,
an unknown region fails before any HTTP request (the paid key never leaves),
a non-200 status fails, and a transport error mid-stream fails with the
partial audio still readable. The request shape (region host, key header,
output format, SSML body) is checked against Azure's documented contract.
AZURE_STALL_MS is shortened at compile time so the watchdog cases run in
seconds; the production default is 30 s. The live service itself is NOT
exercised here (no key); the protocol remains unverified against it.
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

HTTP_H = r"""
#pragma once
#include <stddef.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
typedef struct fake_http *esp_http_client_handle_t;
enum {
    HTTP_EVENT_ERROR = 1,
    HTTP_EVENT_ON_DATA,
};
#define HTTP_METHOD_POST 1
typedef struct {
    int event_id;
    const char *data;
    int data_len;
    void *user_data;
} esp_http_client_event_t;
typedef esp_err_t (*http_event_cb)(esp_http_client_event_t *);
typedef struct {
    const char *url;
    int method;
    esp_err_t (*crt_bundle_attach)(void *);
    http_event_cb event_handler;
    void *user_data;
    int timeout_ms;
    int buffer_size;
    int buffer_size_tx;
} esp_http_client_config_t;
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg);
esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *key, const char *value);
esp_err_t esp_http_client_set_post_field(esp_http_client_handle_t c, const char *data, int len);
esp_err_t esp_http_client_perform(esp_http_client_handle_t c);
int esp_http_client_get_status_code(esp_http_client_handle_t c);
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c);
"""

HARNESS = r"""
/* pthread-backed FreeRTOS, a scripted HTTP response, and the cases. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "freertos/idf_additions.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "muse_tts_azure.h"
#include "muse_tts_key.h"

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
esp_err_t esp_crt_bundle_attach(void *conf) { (void)conf; return ESP_OK; }

/* Credentials: a fake NVS-backed store (the real muse_tts_key.c is NVS-only
 * and tested elsewhere; here the worker's use of it is what matters). */
static int g_have_key = 1, g_have_region = 1;
static char g_region[32] = "eastus";
bool muse_tts_key_present(const char *provider) { (void)provider; return g_have_key; }
bool muse_tts_region_present(const char *provider) { (void)provider; return g_have_region; }
bool muse_tts_key_get(const char *provider, char *buf, size_t cap) {
    (void)provider;
    if (!g_have_key) return false;
    snprintf(buf, cap, "test-key");
    return true;
}
bool muse_tts_region_get(const char *provider, char *buf, size_t cap) {
    (void)provider;
    if (!g_have_region) return false;
    snprintf(buf, cap, "%s", g_region);
    return true;
}

/* ---- The scripted HTTP client (the body arrives on the fetch task) ---- */
typedef struct {
    int audio_total;      /* MP3 payload bytes to deliver */
    int chunk;            /* payload bytes per ON_DATA event */
    int delay_ms;         /* between events */
    int status;           /* HTTP status (0: 200) */
    int error_after;      /* deliver HTTP_EVENT_ERROR after this many bytes */
    int pattern_base;     /* payload byte i is (base + i) & 0xff: stale bytes show */
} http_script_t;
static http_script_t g_script;   /* set before each start() */
static int g_performs;           /* requests that reached perform */
static int g_aborts;             /* performs aborted by the handler (cancel/stall) */
static char g_url[256], g_key[64], g_format[64], g_body[4096];

struct fake_http {
    esp_http_client_config_t cfg;
    char url[256];
    int status;
};
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg) {
    assert(cfg && cfg->url && cfg->event_handler);
    struct fake_http *c = calloc(1, sizeof *c);
    c->cfg = *cfg;
    snprintf(c->url, sizeof c->url, "%s", cfg->url);
    return c;
}
esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *key, const char *value) {
    (void)c;
    if (!strcmp(key, "Ocp-Apim-Subscription-Key")) snprintf(g_key, sizeof g_key, "%s", value);
    if (!strcmp(key, "X-Microsoft-OutputFormat")) snprintf(g_format, sizeof g_format, "%s", value);
    return ESP_OK;
}
esp_err_t esp_http_client_set_post_field(esp_http_client_handle_t c, const char *data, int len) {
    (void)c;
    assert(len > 0 && (size_t)len < sizeof g_body);
    memcpy(g_body, data, (size_t)len);
    g_body[len] = '\0';
    return ESP_OK;
}
esp_err_t esp_http_client_perform(esp_http_client_handle_t c) {
    g_performs++;
    snprintf(g_url, sizeof g_url, "%s", c->url);
    http_script_t s = g_script;
    c->status = s.status ? s.status : 200;
    if (c->status != 200) return ESP_OK;   /* an error status: no audio body */
    uint8_t *buf = malloc((size_t)s.chunk);
    assert(buf);
    int sent = 0;
    while (sent < s.audio_total) {
        int n = s.chunk < s.audio_total - sent ? s.chunk : s.audio_total - sent;
        for (int i = 0; i < n; i++) buf[i] = (uint8_t)(s.pattern_base + sent + i);
        esp_http_client_event_t evt = {
            .event_id = HTTP_EVENT_ON_DATA, .data = (const char *)buf, .data_len = n,
            .user_data = c->cfg.user_data,
        };
        if (c->cfg.event_handler(&evt) != ESP_OK) {
            free(buf);
            g_aborts++;
            return ESP_FAIL;   /* the handler let go: cancel, stall or failure */
        }
        sent += n;
        if (s.error_after && sent >= s.error_after) {
            esp_http_client_event_t err = {
                .event_id = HTTP_EVENT_ERROR, .user_data = c->cfg.user_data,
            };
            c->cfg.event_handler(&err);
            free(buf);
            return ESP_FAIL;
        }
        if (s.delay_ms) usleep((useconds_t)s.delay_ms * 1000);
    }
    free(buf);
    return ESP_OK;
}
int esp_http_client_get_status_code(esp_http_client_handle_t c) { return c->status; }
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c) { free(c); return ESP_OK; }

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
 * room instead of dropping, every byte arrives in order, and the request
 * matches Azure's documented shape. */
static void backpressure_never_drops(void) {
    g_script = (http_script_t){.audio_total = 200 * 1024, .chunk = 1024};
    assert(p->start("a long reply"));
    usleep(200 * 1000);   /* the ring (128 KiB) fills; the producer blocks on room */
    assert(p->state() == MUSE_TTS_RUNNING);
    assert(drain_checked(200 * 1024, 0, 10000) == MUSE_TTS_DONE);
    assert(!strcmp(g_url, "https://eastus.tts.speech.microsoft.com/cognitiveservices/v1"));
    assert(!strcmp(g_key, "test-key"));
    assert(!strcmp(g_format, "audio-24khz-48kbitrate-mono-mp3"));
    assert(strstr(g_body, "<speak") && strstr(g_body, "zh-CN-XiaoxiaoNeural"));
    assert(strstr(g_body, "a long reply"));
    p->cancel();
}

/* Cancel while the producer waits on a full ring: perform aborts, and the
 * next request's bytes are its own. */
static void cancel_unblocks_and_isolates(void) {
    g_script = (http_script_t){.audio_total = 300 * 1024, .chunk = 1024};
    assert(p->start("one"));
    usleep(200 * 1000);   /* ring full, producer blocked */
    assert(p->state() == MUSE_TTS_RUNNING);
    p->cancel();
    assert(p->state() == MUSE_TTS_IDLE);
    assert(p->read((uint8_t[16]){0}, 16) == 0);   /* the ring was cleared */
    usleep(100 * 1000);   /* the blocked producer lets go */
    assert(g_aborts >= 1);
    g_script = (http_script_t){.audio_total = 4096, .chunk = 512, .pattern_base = 0x80};
    assert(p->start("two"));
    assert(drain_checked(4096, 0x80, 10000) == MUSE_TTS_DONE);
    p->cancel();
}

/* A slow but producing server outlives the stall window (progress-based). */
static void slow_producer_survives(void) {
    g_script = (http_script_t){.audio_total = 60, .chunk = 1, .delay_ms = 50};
    assert(p->start("a slow sentence"));
    assert(drain_checked(60, 0, 10000) == MUSE_TTS_DONE);
    p->cancel();
}

/* The reader stalls on a full ring: the core watchdog fails the request
 * after AZURE_STALL_MS; what arrived before is still readable. */
static void stalled_reader_fails(void) {
    g_script = (http_script_t){.audio_total = 300 * 1024, .chunk = 1024};
    assert(p->start("a stalled reply"));
    usleep(2500 * 1000);   /* past AZURE_STALL_MS here (2000), no reader */
    assert(drain_checked(128 * 1024, 0, 10000) == MUSE_TTS_FAILED);
    p->cancel();
}

/* No key or no region: start() declines (captions), no request is made. */
static void missing_credentials_decline(void) {
    g_have_key = 0;
    assert(!p->start("no key"));
    assert(p->state() == MUSE_TTS_IDLE);
    g_have_key = 1;
    g_have_region = 0;
    assert(!p->start("no region"));
    assert(p->state() == MUSE_TTS_IDLE);
    g_have_region = 1;
    assert(g_performs == 0);
}

/* An attacker-influenced region outside the allowlist fails before any HTTP
 * request: the paid key never leaves for another host. */
static void unknown_region_never_sends_the_key(void) {
    snprintf(g_region, sizeof g_region, "evil.example/");
    g_script = (http_script_t){.audio_total = 4096, .chunk = 512};
    assert(p->start("exfiltration attempt"));
    int idle_ms = 0;
    while (p->state() != MUSE_TTS_FAILED && idle_ms < 10000) {
        usleep(10 * 1000);
        idle_ms += 10;
    }
    assert(p->state() == MUSE_TTS_FAILED);
    assert(g_performs == 0);
    snprintf(g_region, sizeof g_region, "eastus");
    p->cancel();
}

/* A non-200 status fails the request (no audio). */
static void http_error_status_fails(void) {
    g_script = (http_script_t){.audio_total = 4096, .chunk = 512, .status = 401};
    assert(p->start("rejected key"));
    assert(drain_checked(0, 0, 10000) == MUSE_TTS_FAILED);
    p->cancel();
}

/* A transport error mid-stream fails; the audio before it is still readable. */
static void transport_error_midstream_fails(void) {
    g_script = (http_script_t){.audio_total = 100000, .chunk = 1000, .error_after = 10000};
    assert(p->start("a broken stream"));
    assert(drain_checked(10000, 0, 10000) == MUSE_TTS_FAILED);
    p->cancel();
}

int main(int argc, char **argv) {
    assert(argc == 2);
    muse_tts_azure_init();
    p = muse_tts_azure_provider();
    assert(p && p->state() == MUSE_TTS_IDLE);
    switch (atoi(argv[1])) {
    case 0: backpressure_never_drops(); break;
    case 1: cancel_unblocks_and_isolates(); break;
    case 2: slow_producer_survives(); break;
    case 3: stalled_reader_fails(); break;
    case 4: missing_credentials_decline(); break;
    case 5: unknown_region_never_sends_the_key(); break;
    case 6: http_error_status_fails(); break;
    case 7: transport_error_midstream_fails(); break;
    default: return 2;
    }
    return 0;
}
"""


class AzureWorker(unittest.TestCase):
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
        (stubs / 'esp_http_client.h').write_text(HTTP_H)
        (stubs / 'esp_log.h').write_text(
            '#pragma once\n#define ESP_LOGI(t, ...) ((void)(t))\n'
            '#define ESP_LOGW(t, ...) ((void)(t))\n#define ESP_LOGE(t, ...) ((void)(t))\n')
        (stubs / 'esp_heap_caps.h').write_text(
            '#pragma once\n#include <stdlib.h>\n#define MALLOC_CAP_SPIRAM 1\n#define MALLOC_CAP_8BIT 2\n'
            '#define heap_caps_malloc(n, caps) malloc(n)\n')
        (stubs / 'esp_crt_bundle.h').write_text(
            '#pragma once\ntypedef int esp_err_t;\nesp_err_t esp_crt_bundle_attach(void *conf);\n')
        (stubs / 'mbedtls').mkdir()
        (stubs / 'mbedtls/platform_util.h').write_text(
            '#pragma once\n#include <string.h>\n'
            'static inline void mbedtls_platform_zeroize(void *p, size_t n) { memset(p, 0, n); }\n')
        (out / 'harness.c').write_text(HARNESS)
        cc = shlex.split(os.environ.get('CC', 'cc'))
        flags = ['-I', str(stubs), '-I', str(MUSE), '-pthread', '-DAZURE_STALL_MS=2000']
        commands = [
            [*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', *flags,
             '-c', str(MUSE / 'muse_tts_azure.c'), '-o', str(out / 'azure.o')],
            [*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', *flags,
             '-c', str(MUSE / 'muse_tts_stream.c'), '-o', str(out / 'stream.o')],
            [*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', *flags,
             str(out / 'harness.c'), str(out / 'azure.o'), str(out / 'stream.o'),
             '-o', str(out / 'azure')],
        ]
        for command in commands:
            result = subprocess.run(command, capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'azure'

    def run_case(self, case):
        result = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_ring_backpressure_never_drops_bytes_and_the_request_shape_is_azure(self):
        self.run_case(0)

    def test_cancel_unblocks_the_producer_and_the_next_request_is_isolated(self):
        self.run_case(1)

    def test_a_slow_but_producing_stream_outlives_the_stall_window(self):
        self.run_case(2)

    def test_a_stalled_reader_fails_after_the_watchdog_window(self):
        self.run_case(3)

    def test_missing_credentials_decline_start_without_a_request(self):
        self.run_case(4)

    def test_an_unknown_region_fails_before_the_key_is_sent(self):
        self.run_case(5)

    def test_a_non_200_status_fails_the_request(self):
        self.run_case(6)

    def test_a_transport_error_midstream_fails_with_partial_audio_readable(self):
        self.run_case(7)


if __name__ == '__main__':
    unittest.main()