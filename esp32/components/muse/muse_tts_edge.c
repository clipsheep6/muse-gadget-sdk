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

/* Edge TTS streaming provider. See muse_tts_edge.h and docs/design/tts.md
 * (protocol host-verified against the live service).
 *
 * Concurrency: the session task calls start/read/state/cancel (non-blocking);
 * a persistent fetch task owns one WSS connection at a time; the websocket
 * client's own task delivers audio through the event handler into the shared
 * streaming core's PSRAM ring (muse_tts_stream.c: bounded queue, producer
 * backpressure, generation cancel, progress watchdog). A generation number
 * tags each turn so a superseded turn's bytes never reach read().
 *
 * Connection reuse (pool capacity 1): one WSS client serves every sentence of
 * a reply — Edge takes sequential turns on one connection, each a fresh
 * speech.config + ssml with a new X-RequestId. Only a clean turn.end retains
 * the socket; a failure, close or superseded turn destroys it and the next
 * start reconnects. Cancel / session end request a close that the fetch task
 * performs (the session task never blocks on teardown). This removes the
 * per-sentence ~16.4 KB internal-DMA churn (2x4 KB WS buffers + 8 KB client
 * task stack) and the per-sentence TLS handshake. */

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
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "muse_tts_drm.h"
#include "muse_tts_stream.h"
#include "noise_device_key_time.h"
#include "nvs.h"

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

static struct {
    muse_tts_stream_t stream;
    char voice[64];
    bool close_req;                  /* cancel/session end asked to close the retained socket */
} s_e;

/* Microsoft rotates the TrustedClientToken / GEC version / UA; a 403 from a
 * rotation can't be fixed by the clock-skew retry. NVS overrides (namespace
 * "muse_tts", keys edge_token / edge_gec / edge_ua) recover without reflashing;
 * a reboot applies them. Compiled defaults stay when a key is unset. */
static char s_token[64] = TRUSTED_TOKEN;
static char s_gec[32] = GEC_VERSION;
static char s_ua[160] = EDGE_UA;

static void load_override(const char *key, char *buf, size_t cap, const char *def) {
    nvs_handle_t h;
    if (nvs_open("muse_tts", NVS_READONLY, &h) != ESP_OK) return;
    size_t len = cap;
    if (nvs_get_str(h, key, buf, &len) != ESP_OK || !buf[0]) strcpy(buf, def);
    nvs_close(h);
}

/* The retained connection and its current turn. Created and destroyed only on
 * the fetch task; the event handler tags every write with gen so stale events
 * are dropped. Connection liveness (connected/closed) outlives a turn; the
 * turn flags and reassembly state reset at each start. */
typedef struct {
    uint32_t gen;
    esp_websocket_client_handle_t client;
    bool connected, turn_end, failed, closed;
    int handshake_status;
    uint8_t *frame;
    int frame_len, frame_total;
    uint8_t frame_op;
} edge_req_t;

static edge_req_t *s_conn;           /* fetch-task owned; NULL when no socket is retained */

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
    if (!r) return;
    /* Connection-level events (CONNECTED/ERROR/DISCONNECTED/CLOSED) always
     * apply: an idle close between turns — or after cancel advanced the
     * generation — must still mark the retained socket dead. Only DATA is
     * generation-gated. */
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        xSemaphoreTake(s_e.stream.lock, portMAX_DELAY);
        r->connected = true;
        xSemaphoreGive(s_e.stream.lock);
        break;
    case WEBSOCKET_EVENT_DATA: {
        /* Drop a superseded turn's bytes (gen advanced) and any trailing bytes
         * after this turn's turn.end: on a reused socket the connection's gen
         * is re-tagged at the next start, so turn_end is what closes a turn. */
        if (r->gen != muse_tts_stream_gen(&s_e.stream) || r->turn_end) break;
        if (d->op_code != 0x1 && d->op_code != 0x2 && d->op_code != 0x0) break;
        if (d->payload_offset == 0) {
            r->frame_len = 0;
            r->frame_total = d->payload_len;
            r->frame_op = d->op_code;
        }
        if (r->frame_total > FRAME_CAP || d->payload_offset + d->data_len > FRAME_CAP) {
            /* An oversized message can never reassemble: fail the request
             * loudly. Skipping it would leave frame_len short of frame_total
             * forever — an audible gap (or a hung turn.end) with no signal. */
            ESP_LOGW(TAG, "ws message too large (%d B, cap %d): request failed",
                     d->payload_len, FRAME_CAP);
            xSemaphoreTake(s_e.stream.lock, portMAX_DELAY);
            r->failed = true;
            xSemaphoreGive(s_e.stream.lock);
            muse_tts_stream_fail(&s_e.stream, r->gen);
            break;
        }
        if (d->data_len > 0) {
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
                        /* Backpressure in the shared core: wait for ring room
                         * rather than drop audio bytes (a full ring means
                         * playback is behind; this task stalling holds the
                         * websocket read with it). Cancel (gen advance), a
                         * close, or a reader stalled EDGE_STALL_MS aborts the
                         * request — reported, never a silent gap. */
                        muse_tts_stream_write(&s_e.stream, r->gen, r->frame + off,
                                              (size_t)(flen - off), &r->closed);
                    }
                }
            } else if (op == 0x1) {
                r->frame[flen] = '\0';
                if (strstr((char *)r->frame, "Path:turn.end")) {
                    xSemaphoreTake(s_e.stream.lock, portMAX_DELAY);
                    r->turn_end = true;
                    xSemaphoreGive(s_e.stream.lock);
                }
            }
        }
        break;
    }
    case WEBSOCKET_EVENT_ERROR:
        xSemaphoreTake(s_e.stream.lock, portMAX_DELAY);
        r->failed = true;
        r->handshake_status = d->error_handle.esp_ws_handshake_status_code;
        xSemaphoreGive(s_e.stream.lock);
        muse_tts_stream_fail(&s_e.stream, r->gen);
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        xSemaphoreTake(s_e.stream.lock, portMAX_DELAY);
        r->closed = true;
        xSemaphoreGive(s_e.stream.lock);
        break;
    default:
        break;
    }
}

/* Drop the retained connection (fetch task only). */
static void conn_destroy(void) {
    if (!s_conn) return;
    if (s_conn->client) {
        /* No graceful close: its close-frame send blocks portMAX_DELAY on a
         * dead network (TCP retransmit, minutes), stalling every next sentence
         * behind this single-threaded teardown. destroy() stops the WS task;
         * its blocking ops are bounded by network_timeout_ms and the ring wait
         * by gen advance / EDGE_STALL_MS, so teardown stays bounded. */
        esp_websocket_client_destroy(s_conn->client);
    }
    free(s_conn->frame);
    free(s_conn);
    s_conn = NULL;
}

/* ---- One request (fetch task context) ---- */

static void process_request(uint32_t gen, const char *text) {
    /* The DRM token needs an accurate clock; SNTP runs in the background. */
    uint64_t unix_s = 0;
    bool have_time = false;
    for (int i = 0; i < 50 && gen == muse_tts_stream_gen(&s_e.stream); i++) {
        if (noise_device_key_time_trusted_now(&unix_s) == NOISE_DEVICE_KEY_TIME_TRUSTED) {
            have_time = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (gen != muse_tts_stream_gen(&s_e.stream)) return;
    if (!have_time) {
        ESP_LOGW(TAG, "no trusted clock yet; speech unavailable");
        muse_tts_stream_finish(&s_e.stream, gen, false);
        return;
    }

    char voice[64];
    xSemaphoreTake(s_e.stream.lock, portMAX_DELAY);
    memcpy(voice, s_e.voice, sizeof voice);
    xSemaphoreGive(s_e.stream.lock);

    for (int attempt = 0; attempt < 2; attempt++) {
        if (gen != muse_tts_stream_gen(&s_e.stream)) return;

        /* Reuse the retained socket when it is still connected: the next turn
         * skips the TLS handshake and the ~16.4 KB internal buffer/stack
         * allocation. A dead or suspect one is dropped and recreated. */
        bool reuse = false;
        if (s_conn) {
            xSemaphoreTake(s_e.stream.lock, portMAX_DELAY);
            bool alive = s_conn->connected && !s_conn->closed && !s_conn->failed;
            xSemaphoreGive(s_e.stream.lock);
            reuse = alive && esp_websocket_client_is_connected(s_conn->client);
            if (!reuse) conn_destroy();
        }
        if (reuse) {
            xSemaphoreTake(s_e.stream.lock, portMAX_DELAY);
            s_conn->gen = gen;
            s_conn->turn_end = s_conn->failed = false;
            s_conn->frame_len = s_conn->frame_total = 0;
            xSemaphoreGive(s_e.stream.lock);
        } else {
            char token[82], id[33], url[600];
            if (!muse_tts_drm_token(unix_s, token)) {
                ESP_LOGW(TAG, "DRM token generation failed (no memory)");
                muse_tts_stream_finish(&s_e.stream, gen, false);
                return;
            }
            random_hex(id, 16);
            snprintf(url, sizeof url,
                     "wss://speech.platform.bing.com/consumer/speech/synthesize/readaloud/edge/v1"
                     "?TrustedClientToken=%s&ConnectionId=%s&Sec-MS-GEC=%s&Sec-MS-GEC-Version=%s",
                     s_token, id, token, s_gec);

            edge_req_t *r = calloc(1, sizeof *r);
            if (!r) { muse_tts_stream_finish(&s_e.stream, gen, false); return; }
            r->gen = gen;
            r->frame = heap_caps_malloc(FRAME_CAP + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!r->frame) { free(r); muse_tts_stream_finish(&s_e.stream, gen, false); return; }

            esp_websocket_client_config_t cfg = {0};
            cfg.uri = url;
            cfg.transport = WEBSOCKET_TRANSPORT_OVER_SSL;
            cfg.crt_bundle_attach = esp_crt_bundle_attach;
            cfg.user_agent = s_ua;
            cfg.headers = "Origin: " EDGE_ORIGIN "\r\n";
            cfg.buffer_size = 4096;
            cfg.disable_auto_reconnect = true;
            cfg.disable_pingpong_discon = true;   /* Edge need not answer pings */
            cfg.network_timeout_ms = 10000;
            cfg.task_stack = 8192;
            cfg.task_prio = 5;
            r->client = esp_websocket_client_init(&cfg);
            if (!r->client) {
                free(r->frame); free(r);
                muse_tts_stream_finish(&s_e.stream, gen, false);
                return;
            }
            s_conn = r;
            esp_websocket_register_events(r->client, WEBSOCKET_EVENT_ANY, ws_event, r);
            esp_websocket_client_start(r->client);

            /* Wait for the handshake. */
            bool conn = false;
            int hs = 0;
            for (int i = 0; i < 1000 && gen == muse_tts_stream_gen(&s_e.stream); i++) {
                xSemaphoreTake(s_e.stream.lock, portMAX_DELAY);
                conn = r->connected;
                hs = r->handshake_status;
                bool stop = r->failed || r->closed;
                xSemaphoreGive(s_e.stream.lock);
                if (conn || stop) break;
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            if (gen != muse_tts_stream_gen(&s_e.stream)) { conn_destroy(); return; }
            if (!conn) {
                conn_destroy();
                if (hs == 403 && attempt == 0) {
                    /* Clock skew: re-read the SNTP-backed clock and retry once. */
                    ESP_LOGW(TAG, "403; re-syncing clock and retrying");
                    uint64_t t;
                    if (noise_device_key_time_trusted_now(&t) == NOISE_DEVICE_KEY_TIME_TRUSTED) unix_s = t;
                    continue;
                }
                ESP_LOGW(TAG, "handshake failed (status %d)", hs);
                muse_tts_stream_finish(&s_e.stream, gen, false);
                return;
            }
        }
        edge_req_t *r = s_conn;

        char *cfgmsg = build_config();
        char *ssml = build_ssml(text, voice);
        bool sent = cfgmsg && ssml &&
                    esp_websocket_client_send_text(r->client, cfgmsg, (int)strlen(cfgmsg), pdMS_TO_TICKS(5000)) > 0 &&
                    esp_websocket_client_send_text(r->client, ssml, (int)strlen(ssml), pdMS_TO_TICKS(5000)) > 0;
        free(cfgmsg);
        free(ssml);
        if (!sent) {
            conn_destroy();
            /* A send failure on a reused socket means it died between turns:
             * retry once on a fresh connection before failing the sentence. */
            if (reuse && attempt == 0) continue;
            muse_tts_stream_finish(&s_e.stream, gen, false);
            return;
        }

        /* Stream until turn.end, error or close. Progress-based: a sentence still
         * producing bytes runs as long as it needs (the session's speaking cap
         * bounds the turn); only EDGE_STALL_MS with no bytes accepted fails it. */
        bool ok = false;
        bool failed = false;
        size_t seen = 0;
        int idle_ms = 0;
        while (gen == muse_tts_stream_gen(&s_e.stream)) {
            xSemaphoreTake(s_e.stream.lock, portMAX_DELAY);
            ok = r->turn_end;
            failed = r->failed || muse_tts_stream_failed(&s_e.stream, gen);
            bool stop = failed || r->closed;
            size_t written = muse_tts_stream_written(&s_e.stream);
            xSemaphoreGive(s_e.stream.lock);
            if (ok || stop) break;
            if (written != seen) {
                seen = written;
                idle_ms = 0;
            } else if ((idle_ms += 10) >= EDGE_STALL_MS) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        /* Retain only a clean turn on a live socket. A failure, close, stall or
         * superseded turn leaves a suspect connection: drop it so the next
         * start reconnects instead of reusing it. */
        xSemaphoreTake(s_e.stream.lock, portMAX_DELAY);
        bool keep = ok && !failed && !r->closed && gen == muse_tts_stream_gen(&s_e.stream);
        xSemaphoreGive(s_e.stream.lock);
        if (keep) {
            muse_tts_stream_finish(&s_e.stream, gen, true);   /* the socket stays for the next sentence */
            return;
        }
        conn_destroy();
        if (gen != muse_tts_stream_gen(&s_e.stream)) return;
        /* A failed frame (oversized, error) wins over a late turn.end: the
         * audio is corrupt, never report success on it (A4). */
        muse_tts_stream_finish(&s_e.stream, gen, ok && !failed);
        return;
    }
}

static void fetch_task(void *arg) {
    (void)arg;
    for (;;) {
        muse_tts_stream_wait(&s_e.stream);
        xSemaphoreTake(s_e.stream.lock, portMAX_DELAY);
        bool close = s_e.close_req;
        s_e.close_req = false;
        xSemaphoreGive(s_e.stream.lock);
        uint32_t gen;
        char *text = muse_tts_stream_take(&s_e.stream, &gen);
        if (close) conn_destroy();   /* cancel/session end: bounded, off the session task */
        if (!text) continue;
        process_request(gen, text);
        free(text);
    }
}

/* ---- Provider interface (session task, non-blocking) ---- */

static bool edge_start(const char *text) {
    return muse_tts_stream_start(&s_e.stream, text);
}

static size_t edge_read(uint8_t *buf, size_t len) {
    return muse_tts_stream_read(&s_e.stream, buf, len);
}

static muse_tts_state_t edge_state(void) {
    return muse_tts_stream_state(&s_e.stream);
}

static void edge_cancel(void) {
    if (!s_e.stream.ready) return;
    xSemaphoreTake(s_e.stream.lock, portMAX_DELAY);
    s_e.close_req = true;   /* turn end/interruption: the retained socket closes too */
    xSemaphoreGive(s_e.stream.lock);
    muse_tts_stream_cancel(&s_e.stream);
}

void muse_tts_edge_session_end(void) {
    if (!s_e.stream.ready) return;
    xSemaphoreTake(s_e.stream.lock, portMAX_DELAY);
    s_e.close_req = true;
    xSemaphoreGive(s_e.stream.lock);
    muse_tts_stream_kick(&s_e.stream);   /* the fetch task closes the retained socket */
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
    if (s_e.stream.lock) xSemaphoreTake(s_e.stream.lock, portMAX_DELAY);
    if (!voice || !voice[0]) {
        strcpy(s_e.voice, VOICE_DEFAULT);
    } else {
        strncpy(s_e.voice, voice, sizeof s_e.voice - 1);
        s_e.voice[sizeof s_e.voice - 1] = '\0';
    }
    if (s_e.stream.lock) xSemaphoreGive(s_e.stream.lock);
}

void muse_tts_edge_init(void) {
    if (s_e.stream.ready) return;
    strcpy(s_e.voice, VOICE_DEFAULT);
    load_override("edge_token", s_token, sizeof s_token, TRUSTED_TOKEN);
    load_override("edge_gec", s_gec, sizeof s_gec, GEC_VERSION);
    load_override("edge_ua", s_ua, sizeof s_ua, EDGE_UA);
    if (!muse_tts_stream_init(&s_e.stream, RING_CAP, EDGE_STALL_MS, RING_WAIT_MS)) {
        ESP_LOGE(TAG, "init failed: no ring/lock (speech stays off)");
        return;
    }
    if (xTaskCreateWithCaps(fetch_task, "muse_tts_edge", 8192, NULL, 5, NULL,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "init failed: no fetch task");
        return;
    }
    s_e.stream.ready = true;
    ESP_LOGI(TAG, "ready (ring %u B PSRAM)", (unsigned)RING_CAP);
}