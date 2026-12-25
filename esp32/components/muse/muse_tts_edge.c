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

/* Edge TTS streaming provider. See muse_tts_edge.h and the host-verified
 * protocol notes in wiki/sources/p1-t1-edge-tts-spike.md.
 *
 * Concurrency: the session task calls start/read/state/cancel (non-blocking);
 * a persistent fetch task owns one WSS request at a time; the websocket client's
 * own task delivers audio through the event handler into a PSRAM ring. A
 * generation number tags each request so a superseded request's bytes never
 * reach read(). The ring and the outcome flags are guarded by s_lock. */

#include "muse_tts_edge.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "muse_tts_drm.h"
#include "noise_device_key_time.h"

static const char *TAG = "muse_tts_edge";

#define RING_CAP (128 * 1024)        /* ~21 s of 48 kbps MP3, PSRAM */
#define FRAME_CAP 4096               /* one WS message reassembly (audio frames < 1 KB) */
#define RING_WAIT_MS 20              /* producer's poll interval while the ring is full */
#ifndef EDGE_STALL_MS                /* no bytes progress for this long: the request failed */
#define EDGE_STALL_MS 30000
#endif
#define VOICE_DEFAULT "zh-CN-XiaoxiaoNeural"
#define TRUSTED_TOKEN "6A5AA1D4EAFF4E9FB37E23D68491D6F4"
#define GEC_VERSION "2-143.0.3650.75"
#define EDGE_UA "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36" \
                " (KHTML, like Gecko) Chrome/143.0.0.0 Safari/537.36 Edg/143.0.0.0"
#define EDGE_ORIGIN "chrome-extension://jdiccldimpdaibmpdkjnbmckianbfold"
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
} s_e;

static SemaphoreHandle_t s_lock;
static EventGroupHandle_t s_eg;

/* One in-flight request. The fetch task allocates it and passes it as the event
 * handler arg; the handler tags every write with gen so stale events are dropped. */
typedef struct {
    uint32_t gen;
    esp_websocket_client_handle_t client;
    bool connected, turn_end, failed, closed;
    int handshake_status;
    size_t written;                  /* bytes accepted into the ring (stream progress) */
    uint8_t *frame;
    int frame_len, frame_total;
    uint8_t frame_op;
} edge_req_t;

/* ---- Ring (call under s_lock) ---- */

static void ring_clear(void) { s_e.head = s_e.tail = s_e.used = 0; }

static size_t ring_write(const uint8_t *p, size_t n) {
    size_t space = RING_CAP - s_e.used;
    if (n > space) n = space;        /* partial write: the caller waits for room (backpressure) */
    size_t first = RING_CAP - s_e.head;
    if (first > n) first = n;
    memcpy(s_e.ring + s_e.head, p, first);
    if (n > first) memcpy(s_e.ring, p + first, n - first);
    s_e.head = (s_e.head + n) % RING_CAP;
    s_e.used += n;
    return n;
}

static size_t ring_read(uint8_t *p, size_t n) {
    if (n > s_e.used) n = s_e.used;
    size_t first = RING_CAP - s_e.tail;
    if (first > n) first = n;
    memcpy(p, s_e.ring + s_e.tail, first);
    if (n > first) memcpy(p + first, s_e.ring, n - first);
    s_e.tail = (s_e.tail + n) % RING_CAP;
    s_e.used -= n;
    return n;
}

static void set_state(uint32_t gen, muse_tts_state_t st) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (gen == s_e.gen) s_e.state = st;
    xSemaphoreGive(s_lock);
}

/* ---- Request builders ---- */

static void random_hex(char *out, size_t nbytes) {
    static const char d[] = "0123456789abcdef";
    for (size_t i = 0; i < nbytes; i++) {
        uint8_t b = (uint8_t)esp_random();
        out[2 * i] = d[b >> 4];
        out[2 * i + 1] = d[b & 0xF];
    }
    out[2 * nbytes] = '\0';
}

static void edge_timestamp(char *out, size_t n) {
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, n, "%a %b %d %Y %H:%M:%S GMT+0000 (Coordinated Universal Time)", &tm);
}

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

static char *build_config(void) {
    char ts[64];
    edge_timestamp(ts, sizeof ts);
    char *buf = heap_caps_malloc(512, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) return NULL;
    snprintf(buf, 512,
             "X-Timestamp:%s\r\n"
             "Content-Type:application/json; charset=utf-8\r\n"
             "Path:speech.config\r\n\r\n"
             "{\"context\":{\"synthesis\":{\"audio\":{\"metadataoptions\":{"
             "\"sentenceBoundaryEnabled\":\"true\",\"wordBoundaryEnabled\":\"false\"},"
             "\"outputFormat\":\"audio-24khz-48kbitrate-mono-mp3\"}}}}\r\n",
             ts);
    return buf;
}

static char *build_ssml(const char *text, const char *voice) {
    size_t cap = strlen(text) * 6 + 512;
    char *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) return NULL;
    char ts[64], id[33];
    edge_timestamp(ts, sizeof ts);
    random_hex(id, 16);
    int n = snprintf(buf, cap,
                     "X-RequestId:%s\r\n"
                     "Content-Type:application/ssml+xml\r\n"
                     "X-Timestamp:%sZ\r\n"
                     "Path:ssml\r\n\r\n"
                     "<speak version='1.0' xmlns='http://www.w3.org/2001/10/synthesis' xml:lang='en-US'>"
                     "<voice name='%s'><prosody pitch='+0Hz' rate='+0%%' volume='+0%%'>",
                     id, ts, voice);
    n += (int)xml_escape(buf + n, cap - n, text);
    snprintf(buf + n, cap - n, "</prosody></voice></speak>");
    return buf;
}

/* ---- Websocket event handler (websocket task context) ---- */

static void ws_event(void *arg, esp_event_base_t base, int32_t id, void *ev) {
    edge_req_t *r = arg;
    esp_websocket_event_data_t *d = ev;
    if (!r || r->gen != s_e.gen) return;   /* a superseded request: drop */
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        xSemaphoreTake(s_lock, portMAX_DELAY);
        r->connected = true;
        xSemaphoreGive(s_lock);
        break;
    case WEBSOCKET_EVENT_DATA: {
        if (d->op_code != 0x1 && d->op_code != 0x2 && d->op_code != 0x0) break;
        if (d->payload_offset == 0) {
            r->frame_len = 0;
            r->frame_total = d->payload_len;
            r->frame_op = d->op_code;
        }
        if (d->data_len > 0 && d->payload_offset + d->data_len <= FRAME_CAP) {
            memcpy(r->frame + d->payload_offset, d->data_ptr, d->data_len);
            r->frame_len = d->payload_offset + d->data_len;
        }
        if (r->frame_total > 0 && r->frame_len >= r->frame_total) {
            int flen = r->frame_len;
            uint8_t op = r->frame_op;
            r->frame_len = r->frame_total = 0;
            if (op == 0x2) {
                /* binary: 2-byte big-endian header length, header, MP3 payload */
                if (flen >= 2) {
                    int hl = (r->frame[0] << 8) | r->frame[1];
                    int off = 2 + hl;
                    if (off <= flen) {
                        /* Backpressure: wait for ring room rather than drop audio
                         * bytes (a full ring means playback is behind; this task
                         * stalling holds the websocket read with it). Cancel (gen
                         * advance), a close, or a reader stalled EDGE_STALL_MS
                         * aborts the request — reported, never a silent gap. */
                        size_t done = 0, total = (size_t)(flen - off);
                        int idle_ms = 0;
                        while (done < total) {
                            xSemaphoreTake(s_lock, portMAX_DELAY);
                            if (r->gen != s_e.gen || r->failed || r->closed) {
                                xSemaphoreGive(s_lock);
                                return;
                            }
                            size_t n = ring_write(r->frame + off + done, total - done);
                            done += n;
                            r->written += n;
                            xSemaphoreGive(s_lock);
                            if (done >= total) break;
                            if (n) {
                                idle_ms = 0;
                            } else if ((idle_ms += RING_WAIT_MS) >= EDGE_STALL_MS) {
                                xSemaphoreTake(s_lock, portMAX_DELAY);
                                r->failed = true;
                                xSemaphoreGive(s_lock);
                                return;
                            }
                            vTaskDelay(pdMS_TO_TICKS(RING_WAIT_MS));
                        }
                    }
                }
            } else if (op == 0x1) {
                r->frame[flen] = '\0';
                if (strstr((char *)r->frame, "Path:turn.end")) {
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    r->turn_end = true;
                    xSemaphoreGive(s_lock);
                }
            }
        }
        break;
    }
    case WEBSOCKET_EVENT_ERROR:
        xSemaphoreTake(s_lock, portMAX_DELAY);
        r->failed = true;
        r->handshake_status = d->error_handle.esp_ws_handshake_status_code;
        xSemaphoreGive(s_lock);
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        xSemaphoreTake(s_lock, portMAX_DELAY);
        r->closed = true;
        xSemaphoreGive(s_lock);
        break;
    default:
        break;
    }
}

static void req_destroy(edge_req_t *r) {
    if (r->client) {
        esp_websocket_client_close(r->client, pdMS_TO_TICKS(500));
        esp_websocket_client_destroy(r->client);
    }
    free(r->frame);
    free(r);
}

/* ---- One request (fetch task context) ---- */

static void process_request(uint32_t gen, const char *text) {
    /* The DRM token needs an accurate clock; SNTP runs in the background. */
    uint64_t unix_s = 0;
    bool have_time = false;
    for (int i = 0; i < 50 && gen == s_e.gen; i++) {
        if (noise_device_key_time_trusted_now(&unix_s) == NOISE_DEVICE_KEY_TIME_TRUSTED) {
            have_time = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (gen != s_e.gen) return;
    if (!have_time) {
        ESP_LOGW(TAG, "no trusted clock yet; speech unavailable");
        set_state(gen, MUSE_TTS_FAILED);
        return;
    }

    char voice[64];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(voice, s_e.voice, sizeof voice);
    xSemaphoreGive(s_lock);

    for (int attempt = 0; attempt < 2; attempt++) {
        if (gen != s_e.gen) return;
        char token[82], id[33], url[600];
        muse_tts_drm_token(unix_s, token);
        random_hex(id, 16);
        snprintf(url, sizeof url,
                 "wss://speech.platform.bing.com/consumer/speech/synthesize/readaloud/edge/v1"
                 "?TrustedClientToken=%s&ConnectionId=%s&Sec-MS-GEC=%s&Sec-MS-GEC-Version=%s",
                 TRUSTED_TOKEN, id, token, GEC_VERSION);

        edge_req_t *r = calloc(1, sizeof *r);
        if (!r) { set_state(gen, MUSE_TTS_FAILED); return; }
        r->gen = gen;
        r->frame = heap_caps_malloc(FRAME_CAP + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!r->frame) { free(r); set_state(gen, MUSE_TTS_FAILED); return; }

        esp_websocket_client_config_t cfg = {0};
        cfg.uri = url;
        cfg.transport = WEBSOCKET_TRANSPORT_OVER_SSL;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        cfg.user_agent = EDGE_UA;
        cfg.headers = "Origin: " EDGE_ORIGIN "\r\n";
        cfg.buffer_size = 4096;
        cfg.disable_auto_reconnect = true;
        cfg.disable_pingpong_discon = true;   /* Edge need not answer pings */
        cfg.network_timeout_ms = 10000;
        cfg.task_stack = 8192;
        cfg.task_prio = 5;
        r->client = esp_websocket_client_init(&cfg);
        if (!r->client) { req_destroy(r); set_state(gen, MUSE_TTS_FAILED); return; }
        esp_websocket_register_events(r->client, WEBSOCKET_EVENT_ANY, ws_event, r);
        esp_websocket_client_start(r->client);

        /* Wait for the handshake. */
        bool conn = false;
        int hs = 0;
        for (int i = 0; i < 1000 && gen == s_e.gen; i++) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            conn = r->connected;
            hs = r->handshake_status;
            bool stop = r->failed || r->closed;
            xSemaphoreGive(s_lock);
            if (conn || stop) break;
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (gen != s_e.gen) { req_destroy(r); return; }
        if (!conn) {
            req_destroy(r);
            if (hs == 403 && attempt == 0) {
                /* Clock skew: re-read the SNTP-backed clock and retry once. */
                ESP_LOGW(TAG, "403; re-syncing clock and retrying");
                uint64_t t;
                if (noise_device_key_time_trusted_now(&t) == NOISE_DEVICE_KEY_TIME_TRUSTED) unix_s = t;
                continue;
            }
            ESP_LOGW(TAG, "handshake failed (status %d)", hs);
            set_state(gen, MUSE_TTS_FAILED);
            return;
        }

        char *cfgmsg = build_config();
        char *ssml = build_ssml(text, voice);
        bool sent = cfgmsg && ssml &&
                    esp_websocket_client_send_text(r->client, cfgmsg, (int)strlen(cfgmsg), pdMS_TO_TICKS(5000)) > 0 &&
                    esp_websocket_client_send_text(r->client, ssml, (int)strlen(ssml), pdMS_TO_TICKS(5000)) > 0;
        free(cfgmsg);
        free(ssml);
        if (!sent) { req_destroy(r); set_state(gen, MUSE_TTS_FAILED); return; }

        /* Stream until turn.end, error or close. Progress-based: a sentence still
         * producing bytes runs as long as it needs (the session's speaking cap
         * bounds the turn); only EDGE_STALL_MS with no bytes accepted fails it. */
        bool ok = false;
        size_t seen = 0;
        int idle_ms = 0;
        while (gen == s_e.gen) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            ok = r->turn_end;
            bool stop = r->failed || r->closed;
            size_t written = r->written;
            xSemaphoreGive(s_lock);
            if (ok || stop) break;
            if (written != seen) {
                seen = written;
                idle_ms = 0;
            } else if ((idle_ms += 10) >= EDGE_STALL_MS) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        req_destroy(r);
        if (gen != s_e.gen) return;
        set_state(gen, ok ? MUSE_TTS_DONE : MUSE_TTS_FAILED);
        return;
    }
}

static void fetch_task(void *arg) {
    (void)arg;
    for (;;) {
        xEventGroupWaitBits(s_eg, BIT_REQ, pdTRUE, pdFALSE, portMAX_DELAY);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        char *text = s_e.pending_text;
        uint32_t gen = s_e.pending_gen;
        bool take = text && gen == s_e.gen && s_e.state == MUSE_TTS_RUNNING;
        if (take) s_e.pending_text = NULL;
        xSemaphoreGive(s_lock);
        if (!take) continue;
        process_request(gen, text);
        free(text);
    }
}

/* ---- Provider interface (session task, non-blocking) ---- */

static bool edge_start(const char *text) {
    if (!s_e.ready || !text || !text[0]) return false;
    size_t n = strlen(text) + 1;
    char *copy = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!copy) return false;
    memcpy(copy, text, n);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_e.gen++;
    free(s_e.pending_text);
    s_e.pending_text = copy;
    s_e.pending_gen = s_e.gen;
    s_e.state = MUSE_TTS_RUNNING;
    ring_clear();
    xSemaphoreGive(s_lock);
    xEventGroupSetBits(s_eg, BIT_REQ);
    return true;
}

static size_t edge_read(uint8_t *buf, size_t len) {
    if (!s_e.ready || !buf || !len) return 0;
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) return 0;
    size_t n = ring_read(buf, len);
    xSemaphoreGive(s_lock);
    return n;
}

static muse_tts_state_t edge_state(void) {
    return s_e.state;   /* aligned word read; written under s_lock */
}

static void edge_cancel(void) {
    if (!s_e.ready) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_e.gen++;
    s_e.state = MUSE_TTS_IDLE;
    free(s_e.pending_text);
    s_e.pending_text = NULL;
    ring_clear();
    xSemaphoreGive(s_lock);
    xEventGroupSetBits(s_eg, BIT_REQ);   /* wake the fetch task to abort any in-flight request */
}

static const muse_tts_provider_t s_provider = {
    .start = edge_start,
    .read = edge_read,
    .state = edge_state,
    .cancel = edge_cancel,
};

const muse_tts_provider_t *muse_tts_edge_provider(void) { return &s_provider; }

/* The catalog Settings lists (FR-13). Names are EN keys muse_lang translates;
 * "" (the provider default) stays VOICE_DEFAULT and is not a row here. */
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

const muse_tts_voice_t *muse_tts_edge_voices(size_t *n) {
    if (n) *n = sizeof s_voices / sizeof s_voices[0];
    return s_voices;
}

void muse_tts_edge_set_voice(const char *voice) {
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!voice || !voice[0]) {
        strcpy(s_e.voice, VOICE_DEFAULT);
    } else {
        strncpy(s_e.voice, voice, sizeof s_e.voice - 1);
        s_e.voice[sizeof s_e.voice - 1] = '\0';
    }
    if (s_lock) xSemaphoreGive(s_lock);
}

void muse_tts_edge_init(void) {
    if (s_e.ready) return;
    strcpy(s_e.voice, VOICE_DEFAULT);
    s_e.state = MUSE_TTS_IDLE;
    s_lock = xSemaphoreCreateMutex();
    s_eg = xEventGroupCreate();
    s_e.ring = heap_caps_malloc(RING_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_lock || !s_eg || !s_e.ring) {
        ESP_LOGE(TAG, "init failed: no ring/lock (speech stays off)");
        return;
    }
    if (xTaskCreateWithCaps(fetch_task, "muse_tts_edge", 8192, NULL, 5, NULL,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "init failed: no fetch task");
        return;
    }
    s_e.ready = true;
    ESP_LOGI(TAG, "ready (ring %u B PSRAM)", (unsigned)RING_CAP);
}