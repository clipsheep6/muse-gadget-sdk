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

/* Azure AI Speech streaming provider. See muse_tts_azure.h (protocol details
 * unverified against the live service). Concurrency mirrors muse_tts_edge.c:
 * the session task calls start/read/state/cancel (non-blocking); a persistent
 * fetch task owns one HTTPS POST at a time; the HTTP client's event handler
 * delivers MP3 into a PSRAM ring. A generation number tags each request so a
 * superseded request's bytes never reach read(). Ring and flags: s_lock. */

#include "muse_tts_azure.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"
#include "muse_tts_key.h"

static const char *TAG = "muse_tts_azure";

#define RING_CAP (128 * 1024)        /* ~21 s of 48 kbps MP3, PSRAM (Edge's budget) */
#define RING_WAIT_MS 20              /* producer's poll interval while the ring is full */
#ifndef AZURE_STALL_MS               /* no bytes progress for this long: the request failed */
#define AZURE_STALL_MS 30000
#endif
#define VOICE_DEFAULT "zh-CN-XiaoxiaoNeural"
#define BIT_REQ BIT0

static struct {
    uint8_t *ring;
    size_t head, tail, used;
    char *pending_text;              /* queued request text, owned */
    uint32_t pending_gen;
    uint32_t gen;                    /* current generation (start/cancel advance it) */
    muse_tts_state_t state;
    char voice[64];
    bool ready;
} s_a;

static SemaphoreHandle_t s_lock;
static EventGroupHandle_t s_eg;

/* One in-flight request, owned by the fetch task; the handler tags every
 * write with gen so stale events are dropped. */
typedef struct {
    uint32_t gen;
    bool failed;
    size_t written;                  /* bytes accepted into the ring (stream progress) */
} azure_req_t;

/* ---- Ring (call under s_lock) ---- */

static void ring_clear(void) { s_a.head = s_a.tail = s_a.used = 0; }

static size_t ring_write(const uint8_t *p, size_t n) {
    size_t space = RING_CAP - s_a.used;
    if (n > space) n = space;        /* partial write: the caller waits for room (backpressure) */
    size_t first = RING_CAP - s_a.head;
    if (first > n) first = n;
    memcpy(s_a.ring + s_a.head, p, first);
    if (n > first) memcpy(s_a.ring, p + first, n - first);
    s_a.head = (s_a.head + n) % RING_CAP;
    s_a.used += n;
    return n;
}

static size_t ring_read(uint8_t *p, size_t n) {
    if (n > s_a.used) n = s_a.used;
    size_t first = RING_CAP - s_a.tail;
    if (first > n) first = n;
    memcpy(p, s_a.ring + s_a.tail, first);
    if (n > first) memcpy(p + first, s_a.ring, n - first);
    s_a.tail = (s_a.tail + n) % RING_CAP;
    s_a.used -= n;
    return n;
}

static void set_state(uint32_t gen, muse_tts_state_t st) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (gen == s_a.gen) s_a.state = st;
    xSemaphoreGive(s_lock);
}

/* ---- Request builders ---- */

static size_t xml_escape(char *out, size_t cap, const char *s) {
    size_t n = 0;
    for (; *s && n + 6 < cap; s++) {
        const char *rep = NULL;
        switch (*s) {
        case '&': rep = "&amp;"; break;
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '"': rep = "&quot;"; break;
        case '\'': rep = "&apos;"; break;
        default: out[n++] = *s; continue;
        }
        size_t l = strlen(rep);
        memcpy(out + n, rep, l);
        n += l;
    }
    out[n] = '\0';
    return n;
}

static char *build_ssml(const char *text, const char *voice) {
    size_t cap = strlen(text) * 6 + 512;
    char *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) return NULL;
    /* The Neural voice id starts with its locale ("zh-CN-..."); en-US otherwise. */
    char lang[6] = "en-US";
    if (strlen(voice) >= 5 && voice[2] == '-') memcpy(lang, voice, 5);
    int n = snprintf(buf, cap,
                     "<speak version='1.0' xmlns='http://www.w3.org/2001/10/synthesis' xml:lang='%s'>"
                     "<voice name='%s'>", lang, voice);
    n += (int)xml_escape(buf + n, cap - n, text);
    snprintf(buf + n, cap - n, "</voice></speak>");
    return buf;
}

/* ---- HTTP event handler (esp_http_client's context) ---- */

static esp_err_t on_http(esp_http_client_event_t *evt) {
    azure_req_t *r = evt->user_data;
    if (!r || r->gen != s_a.gen) return ESP_FAIL;   /* a superseded request: abort perform */
    if (evt->event_id == HTTP_EVENT_ERROR) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        r->failed = true;
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    if (evt->event_id != HTTP_EVENT_ON_DATA || evt->data_len <= 0) return ESP_OK;
    /* Backpressure like Edge: wait for ring room rather than drop audio; a
     * cancel (gen advance) or a reader stalled AZURE_STALL_MS aborts. */
    size_t done = 0;
    int idle_ms = 0;
    while (done < (size_t)evt->data_len) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (r->gen != s_a.gen || r->failed) {
            xSemaphoreGive(s_lock);
            return ESP_FAIL;
        }
        size_t n = ring_write((const uint8_t *)evt->data + done, (size_t)evt->data_len - done);
        done += n;
        r->written += n;
        xSemaphoreGive(s_lock);
        if (done >= (size_t)evt->data_len) break;
        if (n) {
            idle_ms = 0;
        } else if ((idle_ms += RING_WAIT_MS) >= AZURE_STALL_MS) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            r->failed = true;
            xSemaphoreGive(s_lock);
            return ESP_FAIL;
        }
        vTaskDelay(pdMS_TO_TICKS(RING_WAIT_MS));
    }
    return ESP_OK;
}

/* ---- One request (fetch task context) ---- */

static void process_request(uint32_t gen, const char *text) {
    char key[MUSE_TTS_KEY_MAX + 1], region[MUSE_TTS_REGION_MAX + 1];
    bool have = muse_tts_key_get("azure", key, sizeof key) &&
                muse_tts_region_get("azure", region, sizeof region);
    if (!have) {
        mbedtls_platform_zeroize(key, sizeof key);
        mbedtls_platform_zeroize(region, sizeof region);
        if (gen == s_a.gen) {
            ESP_LOGW(TAG, "no API key/region set; speech unavailable");
            set_state(gen, MUSE_TTS_FAILED);
        }
        return;
    }
    if (gen != s_a.gen) goto out;

    char voice[64];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(voice, s_a.voice, sizeof voice);
    xSemaphoreGive(s_lock);

    char url[160];
    snprintf(url, sizeof url, "https://%s.tts.speech.microsoft.com/cognitiveservices/v1", region);
    char *ssml = build_ssml(text, voice);
    if (!ssml) {
        set_state(gen, MUSE_TTS_FAILED);
        goto out;
    }

    azure_req_t r = { .gen = gen };
    esp_http_client_config_t cfg = {0};
    cfg.url = url;
    cfg.method = HTTP_METHOD_POST;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.event_handler = on_http;
    cfg.user_data = &r;
    cfg.timeout_ms = 10000;
    cfg.buffer_size = 4096;
    cfg.buffer_size_tx = 2048;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        free(ssml);
        set_state(gen, MUSE_TTS_FAILED);
        goto out;
    }
    esp_http_client_set_header(c, "Ocp-Apim-Subscription-Key", key);
    esp_http_client_set_header(c, "Content-Type", "application/ssml+xml");
    esp_http_client_set_header(c, "X-Microsoft-OutputFormat", "audio-24khz-48kbitrate-mono-mp3");
    esp_http_client_set_header(c, "User-Agent", "muse-gadget");
    esp_http_client_set_post_field(c, ssml, (int)strlen(ssml));
    esp_err_t err = esp_http_client_perform(c);   /* the handler streams the MP3 as it arrives */
    int status = esp_http_client_get_status_code(c);
    esp_http_client_cleanup(c);
    free(ssml);
    if (gen != s_a.gen) goto out;
    bool ok = err == ESP_OK && status == 200 && !r.failed && r.written > 0;
    if (!ok) ESP_LOGW(TAG, "synthesis failed (err %d, status %d)", (int)err, status);
    set_state(gen, ok ? MUSE_TTS_DONE : MUSE_TTS_FAILED);
out:
    mbedtls_platform_zeroize(key, sizeof key);
    mbedtls_platform_zeroize(region, sizeof region);
}

static void fetch_task(void *arg) {
    (void)arg;
    for (;;) {
        xEventGroupWaitBits(s_eg, BIT_REQ, pdTRUE, pdFALSE, portMAX_DELAY);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        char *text = s_a.pending_text;
        uint32_t gen = s_a.pending_gen;
        bool take = text && gen == s_a.gen && s_a.state == MUSE_TTS_RUNNING;
        if (take) s_a.pending_text = NULL;
        xSemaphoreGive(s_lock);
        if (!take) continue;
        process_request(gen, text);
        free(text);
    }
}

/* ---- Provider interface (session task, non-blocking) ---- */

static bool azure_start(const char *text) {
    if (!s_a.ready || !text || !text[0]) return false;
    if (!muse_tts_key_present("azure") || !muse_tts_region_present("azure")) return false;
    size_t n = strlen(text) + 1;
    char *copy = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!copy) return false;
    memcpy(copy, text, n);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_a.gen++;
    free(s_a.pending_text);
    s_a.pending_text = copy;
    s_a.pending_gen = s_a.gen;
    s_a.state = MUSE_TTS_RUNNING;
    ring_clear();
    xSemaphoreGive(s_lock);
    xEventGroupSetBits(s_eg, BIT_REQ);
    return true;
}

static size_t azure_read(uint8_t *buf, size_t len) {
    if (!s_a.ready || !buf || !len) return 0;
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) return 0;
    size_t n = ring_read(buf, len);
    xSemaphoreGive(s_lock);
    return n;
}

static muse_tts_state_t azure_state(void) {
    return s_a.state;   /* aligned word read; written under s_lock */
}

static void azure_cancel(void) {
    if (!s_a.ready) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_a.gen++;
    s_a.state = MUSE_TTS_IDLE;
    free(s_a.pending_text);
    s_a.pending_text = NULL;
    ring_clear();
    xSemaphoreGive(s_lock);
    xEventGroupSetBits(s_eg, BIT_REQ);   /* wake the fetch task; the next event aborts perform */
}

static const muse_tts_provider_t s_provider = {
    .start = azure_start,
    .read = azure_read,
    .state = azure_state,
    .cancel = azure_cancel,
};

const muse_tts_provider_t *muse_tts_azure_provider(void) { return &s_provider; }

/* The catalog Settings lists (FR-13): the same Neural ids Edge uses, valid on
 * the official endpoint too. Names are EN keys muse_lang translates; "" (the
 * provider default) stays VOICE_DEFAULT and is not a row here. */
static const muse_tts_voice_t s_voices[] = {
    { "zh-CN-XiaoxiaoNeural",   "Xiaoxiao",   "zh-CN" },
    { "zh-CN-YunxiNeural",      "Yunxi",      "zh-CN" },
    { "zh-CN-YunjianNeural",    "Yunjian",    "zh-CN" },
    { "zh-CN-XiaoyiNeural",     "Xiaoyi",     "zh-CN" },
    { "zh-CN-XiaochenNeural",   "Xiaochen",   "zh-CN" },
    { "zh-CN-XiaohanNeural",    "Xiaohan",    "zh-CN" },
    { "zh-CN-XiaomoNeural",     "Xiaomo",     "zh-CN" },
    { "zh-CN-YunyangNeural",    "Yunyang",    "zh-CN" },
    { "zh-CN-YunyeNeural",      "Yunye",      "zh-CN" },
    { "zh-CN-XiaoshuangNeural", "Xiaoshuang", "zh-CN" },
    { "en-US-AriaNeural",       "Aria",       "en-US" },
    { "en-US-GuyNeural",        "Guy",        "en-US" },
    { "en-US-JennyNeural",      "Jenny",      "en-US" },
    { "en-US-MichelleNeural",   "Michelle",   "en-US" },
};

const muse_tts_voice_t *muse_tts_azure_voices(size_t *n) {
    if (n) *n = sizeof s_voices / sizeof s_voices[0];
    return s_voices;
}

void muse_tts_azure_set_voice(const char *voice) {
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!voice || !voice[0]) {
        strcpy(s_a.voice, VOICE_DEFAULT);
    } else {
        strncpy(s_a.voice, voice, sizeof s_a.voice - 1);
        s_a.voice[sizeof s_a.voice - 1] = '\0';
    }
    if (s_lock) xSemaphoreGive(s_lock);
}

void muse_tts_azure_init(void) {
    if (s_a.ready) return;
    strcpy(s_a.voice, VOICE_DEFAULT);
    s_a.state = MUSE_TTS_IDLE;
    s_lock = xSemaphoreCreateMutex();
    s_eg = xEventGroupCreate();
    s_a.ring = heap_caps_malloc(RING_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_lock || !s_eg || !s_a.ring) {
        ESP_LOGE(TAG, "init failed: no ring/lock (speech stays off)");
        return;
    }
    if (xTaskCreateWithCaps(fetch_task, "muse_tts_azure", 8192, NULL, 5, NULL,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "init failed: no fetch task");
        return;
    }
    s_a.ready = true;
    ESP_LOGI(TAG, "ready (keyed; ring %u B PSRAM)", (unsigned)RING_CAP);
}