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

/* Azure AI Speech streaming provider. See muse_tts_azure.h (protocol details
 * unverified against the live service). Concurrency mirrors muse_tts_edge.c:
 * the session task calls start/read/state/cancel (non-blocking); a persistent
 * fetch task owns one HTTPS POST at a time; the HTTP client's event handler
 * delivers MP3 into the shared streaming core's PSRAM ring (muse_tts_stream.c:
 * bounded queue, producer backpressure, generation cancel, progress watchdog).
 * A generation number tags each request so a superseded request's bytes never
 * reach read(). */

#include "muse_tts_azure.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"
#include "muse_tts_key.h"
#include "muse_tts_stream.h"

static const char *TAG = "muse_tts_azure";

#define RING_CAP (128 * 1024)        /* ~21 s of 48 kbps MP3, PSRAM (Edge's budget) */
#define RING_WAIT_MS 20              /* producer's poll interval while the ring is full */
#ifndef AZURE_STALL_MS               /* no bytes progress for this long: the request failed */
#define AZURE_STALL_MS 30000
#endif
#define VOICE_DEFAULT "zh-CN-XiaoxiaoNeural"

/* The URL host is <region>.tts.speech.microsoft.com and the subscription key
 * goes to it. region is attacker-influenced (BLE provisioning / console), so
 * validate against the documented Azure Speech region tokens — an allowlist,
 * not a charset check: a crafted value like "evil.example/" would otherwise
 * exfiltrate the paid key to another host. A new region needs a firmware edit. */
static const char *const s_regions[] = {
    "eastus", "eastus2", "westus", "westus2", "westus3", "centralus",
    "northcentralus", "southcentralus", "westcentralus", "canadacentral",
    "canadaeast", "brazilsouth", "brazilsoutheast", "chilecentral",
    "mexicocentral", "northeurope", "westeurope", "uksouth", "ukwest",
    "francecentral", "germanywestcentral", "switzerlandnorth",
    "switzerlandwest", "norwayeast", "swedencentral", "uaenorth",
    "southafricanorth", "israelcentral", "italynorth", "polandcentral",
    "spaincentral", "qatarcentral", "australiaeast", "australiasoutheast",
    "centralindia", "southindia", "westindia", "japaneast", "japanwest",
    "koreacentral", "eastasia", "southeastasia", "newzealandnorth",
};

static bool region_valid(const char *r) {
    for (size_t i = 0; i < sizeof s_regions / sizeof s_regions[0]; i++) {
        if (!strcmp(r, s_regions[i])) return true;
    }
    return false;
}

static struct {
    muse_tts_stream_t stream;
    char voice[64];
} s_a;

/* One in-flight request, owned by the fetch task; the handler tags every
 * write with gen so stale events are dropped. */
typedef struct {
    uint32_t gen;
    bool failed;
} azure_req_t;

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
    if (!r || r->gen != muse_tts_stream_gen(&s_a.stream)) return ESP_FAIL;   /* a superseded request: abort perform */
    if (evt->event_id == HTTP_EVENT_ERROR) {
        xSemaphoreTake(s_a.stream.lock, portMAX_DELAY);
        r->failed = true;
        xSemaphoreGive(s_a.stream.lock);
        muse_tts_stream_fail(&s_a.stream, r->gen);
        return ESP_OK;
    }
    if (evt->event_id != HTTP_EVENT_ON_DATA || evt->data_len <= 0) return ESP_OK;
    /* Backpressure in the shared core: wait for ring room rather than drop
     * audio; a cancel (gen advance) or a reader stalled AZURE_STALL_MS aborts. */
    return muse_tts_stream_write(&s_a.stream, r->gen, (const uint8_t *)evt->data,
                                 (size_t)evt->data_len, NULL) ? ESP_OK : ESP_FAIL;
}

/* ---- One request (fetch task context) ---- */

static void process_request(uint32_t gen, const char *text) {
    char key[MUSE_TTS_KEY_MAX + 1], region[MUSE_TTS_REGION_MAX + 1];
    bool have = muse_tts_key_get("azure", key, sizeof key) &&
                muse_tts_region_get("azure", region, sizeof region);
    if (!have) {
        mbedtls_platform_zeroize(key, sizeof key);
        mbedtls_platform_zeroize(region, sizeof region);
        if (gen == muse_tts_stream_gen(&s_a.stream)) {
            ESP_LOGW(TAG, "no API key/region set; speech unavailable");
            muse_tts_stream_finish(&s_a.stream, gen, false);
        }
        return;
    }
    if (gen != muse_tts_stream_gen(&s_a.stream)) goto out;
    if (!region_valid(region)) {
        ESP_LOGW(TAG, "unknown Azure region; speech unavailable");
        muse_tts_stream_finish(&s_a.stream, gen, false);
        goto out;
    }

    char voice[64];
    xSemaphoreTake(s_a.stream.lock, portMAX_DELAY);
    memcpy(voice, s_a.voice, sizeof voice);
    xSemaphoreGive(s_a.stream.lock);

    char url[160];
    snprintf(url, sizeof url, "https://%s.tts.speech.microsoft.com/cognitiveservices/v1", region);
    char *ssml = build_ssml(text, voice);
    if (!ssml) {
        muse_tts_stream_finish(&s_a.stream, gen, false);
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
        muse_tts_stream_finish(&s_a.stream, gen, false);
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
    if (gen != muse_tts_stream_gen(&s_a.stream)) goto out;
    bool ok = err == ESP_OK && status == 200 && !r.failed &&
              !muse_tts_stream_failed(&s_a.stream, gen) && muse_tts_stream_written(&s_a.stream) > 0;
    if (!ok) ESP_LOGW(TAG, "synthesis failed (err %d, status %d)", (int)err, status);
    muse_tts_stream_finish(&s_a.stream, gen, ok);
out:
    mbedtls_platform_zeroize(key, sizeof key);
    mbedtls_platform_zeroize(region, sizeof region);
}

static void fetch_task(void *arg) {
    (void)arg;
    for (;;) {
        muse_tts_stream_wait(&s_a.stream);
        uint32_t gen;
        char *text = muse_tts_stream_take(&s_a.stream, &gen);
        if (!text) continue;
        process_request(gen, text);
        free(text);
    }
}

/* ---- Provider interface (session task, non-blocking) ---- */

static bool azure_start(const char *text) {
    if (!s_a.stream.ready || !text || !text[0]) return false;
    if (!muse_tts_key_present("azure") || !muse_tts_region_present("azure")) return false;
    return muse_tts_stream_start(&s_a.stream, text);
}

static size_t azure_read(uint8_t *buf, size_t len) {
    return muse_tts_stream_read(&s_a.stream, buf, len);
}

static muse_tts_state_t azure_state(void) {
    return muse_tts_stream_state(&s_a.stream);
}

static void azure_cancel(void) {
    muse_tts_stream_cancel(&s_a.stream);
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
    if (s_a.stream.lock) xSemaphoreTake(s_a.stream.lock, portMAX_DELAY);
    if (!voice || !voice[0]) {
        strcpy(s_a.voice, VOICE_DEFAULT);
    } else {
        strncpy(s_a.voice, voice, sizeof s_a.voice - 1);
        s_a.voice[sizeof s_a.voice - 1] = '\0';
    }
    if (s_a.stream.lock) xSemaphoreGive(s_a.stream.lock);
}

void muse_tts_azure_init(void) {
    if (s_a.stream.ready) return;
    strcpy(s_a.voice, VOICE_DEFAULT);
    if (!muse_tts_stream_init(&s_a.stream, RING_CAP, AZURE_STALL_MS, RING_WAIT_MS)) {
        ESP_LOGE(TAG, "init failed: no ring/lock (speech stays off)");
        return;
    }
    if (xTaskCreateWithCaps(fetch_task, "muse_tts_azure", 8192, NULL, 5, NULL,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "init failed: no fetch task");
        return;
    }
    s_a.stream.ready = true;
    ESP_LOGI(TAG, "ready (keyed; ring %u B PSRAM)", (unsigned)RING_CAP);
}