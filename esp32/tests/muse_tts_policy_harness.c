/* Copyright (c) 2026 butter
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

/* Host harness for muse_tts_policy.c + muse_tts_key.c (test_muse_tts_policy.py):
 * the mode resolution (Auto/B/A by the cached account capability), the
 * realtime-call gate's outcome wiring (404 rejects, live allows, other failures
 * say nothing), the notice gate, the provider registry, the per-provider voice
 * catalogs (a switch resets a voice the new provider doesn't have), the keyed
 * providers' NVS key store and the automatic fallback switch (d83). NVS, Edge
 * TTS and the session's call gate are fakes here; the policy and key store are
 * the real sources. */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvs.h"
#include "sdkconfig.h"
#include "freertos/semphr.h"

#include "muse_tts.h"
#include "muse_tts_edge.h"
#include "muse_tts_key.h"
#include "muse_tts_policy.h"
#if CONFIG_MUSE_REALTIME_VOICE
#include "muse_voice_call.h"
#endif

/* ---- FreeRTOS fake: a single-threaded no-op mutex (the policy's s_lock) ---- */
struct fake_sem { int unused; };
static struct fake_sem s_sem;
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &s_sem; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t wait) { (void)s; (void)wait; return pdTRUE; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { (void)s; return pdTRUE; }

/* ---- NVS fake: a few namespaces, a small key table, a write counter ---- */

typedef struct {
    char ns[16];
    char key[16];
    uint8_t u8;
    char str[64];
    int is_str;
    int used;
} nvs_slot_t;
static nvs_slot_t s_nvs[48];
static char s_ns[4][16];
static int s_ns_n;
int muse_test_nvs_writes;

static nvs_slot_t *nvs_slot(const char *ns, const char *key, int create)
{
    nvs_slot_t *free_slot = NULL;
    for (size_t i = 0; i < sizeof(s_nvs) / sizeof(s_nvs[0]); i++) {
        if (s_nvs[i].used && !strcmp(s_nvs[i].ns, ns) && !strcmp(s_nvs[i].key, key)) return &s_nvs[i];
        if (!s_nvs[i].used && !free_slot) free_slot = &s_nvs[i];
    }
    if (!create || !free_slot) return NULL;
    free_slot->used = 1;
    snprintf(free_slot->ns, sizeof(free_slot->ns), "%s", ns);
    snprintf(free_slot->key, sizeof(free_slot->key), "%s", key);
    return free_slot;
}

esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *h)
{
    for (int i = 0; i < s_ns_n; i++) {
        if (!strcmp(s_ns[i], ns)) { *h = (nvs_handle_t)(i + 1); return ESP_OK; }
    }
    /* Like real NVS: a read-only open of a namespace nothing wrote yet fails. */
    if (mode == NVS_READONLY || s_ns_n >= 4) return ESP_FAIL;
    snprintf(s_ns[s_ns_n], sizeof(s_ns[0]), "%s", ns);
    *h = (nvs_handle_t)(++s_ns_n);
    return ESP_OK;
}
void nvs_close(nvs_handle_t h) { assert(h >= 1 && h <= (nvs_handle_t)s_ns_n); }
esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *out)
{
    nvs_slot_t *s = nvs_slot(s_ns[h - 1], key, 0);
    if (!s || s->is_str) return ESP_FAIL;
    *out = s->u8;
    return ESP_OK;
}
esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v)
{
    nvs_slot_t *s = nvs_slot(s_ns[h - 1], key, 1);
    assert(s);
    s->is_str = 0;
    s->u8 = v;
    muse_test_nvs_writes++;
    return ESP_OK;
}
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len)
{
    nvs_slot_t *s = nvs_slot(s_ns[h - 1], key, 0);
    if (!s || !s->is_str) return ESP_FAIL;
    size_t need = strlen(s->str) + 1;
    if (!out) { *len = need; return ESP_OK; }   /* size query */
    if (*len < need) return ESP_FAIL;
    memcpy(out, s->str, need);
    *len = need;
    return ESP_OK;
}
esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *v)
{
    nvs_slot_t *s = nvs_slot(s_ns[h - 1], key, 1);
    assert(s && strlen(v) < sizeof(s->str));
    s->is_str = 1;
    strcpy(s->str, v);
    muse_test_nvs_writes++;
    return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    nvs_slot_t *s = nvs_slot(s_ns[h - 1], key, 0);
    if (!s) return ESP_ERR_NVS_NOT_FOUND;
    s->used = 0;
    muse_test_nvs_writes++;
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }

static int nvs_u8_is(const char *key, uint8_t v)
{
    nvs_slot_t *s = nvs_slot("muse_tts", key, 0);
    return s && !s->is_str && s->u8 == v;
}
static int nvs_str_is(const char *key, const char *v)
{
    nvs_slot_t *s = nvs_slot("muse_tts", key, 0);
    return s && s->is_str && !strcmp(s->str, v);
}

/* ---- Edge TTS fake (the failure knobs drive the fallback tests) ---- */

static int s_edge_starts;
static int s_edge_cancels;
static char s_edge_text[128];
char muse_test_edge_voice[64];
static bool s_edge_fail_start;
static muse_tts_state_t s_edge_state;   /* MUSE_TTS_IDLE */

static bool edge_start(const char *text)
{
    if (s_edge_fail_start) return false;
    s_edge_starts++;
    snprintf(s_edge_text, sizeof(s_edge_text), "%s", text);
    return true;
}
static size_t edge_read(uint8_t *buf, size_t len) { (void)buf; (void)len; return 0; }
static muse_tts_state_t edge_state(void) { return s_edge_state; }
static void edge_cancel(void) { s_edge_cancels++; }
static const muse_tts_provider_t s_edge_ops = {
    .start = edge_start, .read = edge_read, .state = edge_state, .cancel = edge_cancel,
};

void muse_tts_edge_init(void) {}
const muse_tts_provider_t *muse_tts_edge_provider(void) { return &s_edge_ops; }
void muse_tts_edge_set_voice(const char *voice)
{
    snprintf(muse_test_edge_voice, sizeof(muse_test_edge_voice), "%s", voice ? voice : "");
}
static const muse_tts_voice_t s_edge_voices[] = {
    { "zh-CN-XiaoxiaoNeural", "Xiaoxiao", "zh-CN" },
    { "zh-CN-YunxiNeural", "Yunxi", "zh-CN" },
};
const muse_tts_voice_t *muse_tts_edge_voices(size_t *n)
{
    *n = sizeof(s_edge_voices) / sizeof(s_edge_voices[0]);
    return s_edge_voices;
}

/* ---- the session's provider and call gate, captured ---- */

static const muse_tts_provider_t *s_session_provider;
#if CONFIG_MUSE_REALTIME_VOICE
static const muse_voice_call_gate_t *s_call_gate;
#endif

void muse_tts_set_provider(const muse_tts_provider_t *provider) { s_session_provider = provider; }
#if CONFIG_MUSE_REALTIME_VOICE
void muse_voice_call_set_gate(const muse_voice_call_gate_t *gate) { s_call_gate = gate; }
#endif

/* ---- a second registered provider (the registry's point) ---- */

static int s_t2_starts;
static int s_t2_cancels;
char muse_test_t2_voice[64];
static bool t2_start(const char *text) { (void)text; s_t2_starts++; return true; }
static size_t t2_read(uint8_t *buf, size_t len) { (void)buf; (void)len; return 0; }
static muse_tts_state_t t2_state(void) { return MUSE_TTS_IDLE; }
static void t2_cancel(void) { s_t2_cancels++; }
static const muse_tts_provider_t s_t2_ops = {
    .start = t2_start, .read = t2_read, .state = t2_state, .cancel = t2_cancel,
};
static void t2_set_voice(const char *voice)
{
    snprintf(muse_test_t2_voice, sizeof(muse_test_t2_voice), "%s", voice ? voice : "");
}
/* Shares one Edge voice id (kept across a switch); "v2" is its own. */
static const muse_tts_voice_t s_t2_voices[] = {
    { "v2", "Voice Two", "en-US" },
    { "zh-CN-YunxiNeural", "Yunxi", "zh-CN" },
};

int main(int argc, char **argv)
{
    assert(argc == 2);
    int mode = atoi(argv[1]);
    muse_tts_policy_init();
    assert(s_session_provider && s_session_provider->start);
#if CONFIG_MUSE_REALTIME_VOICE
    assert(s_call_gate && s_call_gate->allowed && s_call_gate->outcome);
#endif

    switch (mode) {
    case 0:   /* defaults: Auto probes with the first call; edge registered */
        assert(muse_tts_policy_mode() == MUSE_TTS_MODE_AUTO);
        assert(muse_tts_policy_cap_a() == MUSE_TTS_CAP_UNKNOWN);
        assert(!strcmp(muse_tts_policy_provider(), "edge"));
        assert(muse_tts_policy_notice_pending());
        assert(muse_tts_policy_provider_count() == 1);
        assert(!strcmp(muse_tts_policy_provider_name(0), "edge"));
        assert(!strcmp(muse_tts_policy_provider_label(0), "Edge TTS"));
#if CONFIG_MUSE_REALTIME_VOICE
        assert(muse_tts_policy_effective_mode() == MUSE_TTS_MODE_A);   /* UNKNOWN: the first call probes */
        assert(s_call_gate->allowed());
#else
        assert(muse_tts_policy_effective_mode() == MUSE_TTS_MODE_B);
#endif
        break;
    case 1:   /* 404 caches the rejection once; Auto falls back to B */
#if CONFIG_MUSE_REALTIME_VOICE
        s_call_gate->outcome(404);
        assert(muse_tts_policy_cap_a() == MUSE_TTS_CAP_REJECTED);
        assert(muse_tts_policy_effective_mode() == MUSE_TTS_MODE_B);
        assert(!s_call_gate->allowed());
        assert(nvs_u8_is("cap_a", MUSE_TTS_CAP_REJECTED));
        int writes = muse_test_nvs_writes;
        s_call_gate->outcome(404);   /* the same verdict: no second flash write */
        assert(muse_test_nvs_writes == writes);
#endif
        break;
    case 2:   /* a live call caches ALLOWED once */
#if CONFIG_MUSE_REALTIME_VOICE
        s_call_gate->outcome(0);
        assert(muse_tts_policy_cap_a() == MUSE_TTS_CAP_ALLOWED);
        assert(muse_tts_policy_effective_mode() == MUSE_TTS_MODE_A);
        assert(s_call_gate->allowed());
        assert(nvs_u8_is("cap_a", MUSE_TTS_CAP_ALLOWED));
        int writes2 = muse_test_nvs_writes;
        s_call_gate->outcome(0);
        assert(muse_test_nvs_writes == writes2);
#endif
        break;
    case 3:   /* a non-404 failure is not a capability verdict */
#if CONFIG_MUSE_REALTIME_VOICE
        s_call_gate->outcome(500);
        assert(muse_tts_policy_cap_a() == MUSE_TTS_CAP_UNKNOWN);
        s_call_gate->outcome(403);
        assert(muse_tts_policy_cap_a() == MUSE_TTS_CAP_UNKNOWN);
        s_call_gate->outcome(0);
        s_call_gate->outcome(503);   /* nor does it undo an allowed verdict */
        assert(muse_tts_policy_cap_a() == MUSE_TTS_CAP_ALLOWED);
#endif
        break;
    case 4:   /* manual override: force B never probes; force A attempts */
#if CONFIG_MUSE_REALTIME_VOICE
        s_call_gate->outcome(0);
        muse_tts_policy_set_mode(MUSE_TTS_MODE_B);
        assert(muse_tts_policy_effective_mode() == MUSE_TTS_MODE_B);
        assert(!s_call_gate->allowed());
        s_call_gate->outcome(404);
        muse_tts_policy_set_mode(MUSE_TTS_MODE_A);
        assert(muse_tts_policy_effective_mode() == MUSE_TTS_MODE_A);   /* the attempt itself re-probes */
        assert(s_call_gate->allowed());
#else
        muse_tts_policy_set_mode(MUSE_TTS_MODE_A);
        assert(muse_tts_policy_effective_mode() == MUSE_TTS_MODE_B);   /* no realtime in this build */
#endif
        break;
    case 5:   /* re-selecting Auto re-arms a stale rejection */
#if CONFIG_MUSE_REALTIME_VOICE
        s_call_gate->outcome(404);
        assert(muse_tts_policy_effective_mode() == MUSE_TTS_MODE_B);
        muse_tts_policy_set_mode(MUSE_TTS_MODE_AUTO);
        assert(muse_tts_policy_cap_a() == MUSE_TTS_CAP_UNKNOWN);
        assert(muse_tts_policy_effective_mode() == MUSE_TTS_MODE_A);
        assert(nvs_u8_is("cap_a", MUSE_TTS_CAP_UNKNOWN));
#endif
        break;
    case 6:   /* the registry dispatches ops and voice to the chosen provider */
        assert(muse_tts_policy_register_provider("test2", "Test Two", &s_t2_ops, t2_set_voice, s_t2_voices, 2, false));
        assert(muse_tts_policy_provider_count() == 2);
        assert(!strcmp(muse_tts_policy_provider_name(1), "test2"));
        assert(!strcmp(muse_tts_policy_provider_label(1), "Test Two"));
        assert(!muse_tts_policy_register_provider("test2", "Again", &s_t2_ops, NULL, NULL, 0, false));   /* no duplicate */
        muse_tts_policy_set_provider("test2");
        assert(s_edge_cancels == 1);   /* the switch cancels the superseded provider */
        assert(muse_tts_policy_notice_pending());   /* a new provider re-arms the notice */
        muse_tts_policy_ack_notice();
        muse_tts_policy_set_voice("v2");
        assert(!strcmp(muse_test_t2_voice, "v2"));
        assert(s_session_provider->start("hello"));
        assert(s_t2_starts == 1 && s_edge_starts == 0);
        muse_tts_policy_set_provider("edge");
        assert(s_t2_cancels == 1);   /* and back again cancels test2 */
        muse_tts_policy_ack_notice();
        assert(s_session_provider->start("hello"));
        assert(s_edge_starts == 1 && s_t2_starts == 1);
        assert(!strcmp(s_edge_text, "hello"));
        break;
    case 7:   /* the notice gate blocks reply text until acknowledged */
        assert(!s_session_provider->start("secret"));
        assert(s_edge_starts == 0);
        muse_tts_policy_ack_notice();
        assert(!muse_tts_policy_notice_pending());
        assert(s_session_provider->start("hello"));
        assert(s_edge_starts == 1);
        break;
    case 8:   /* the fallback inherits the primary's authorization */
        muse_tts_policy_ack_notice();
        assert(muse_tts_policy_register_provider("test2", "Test Two", &s_t2_ops, t2_set_voice, s_t2_voices, 2, false));
        muse_tts_policy_set_fallback("test2");
        assert(!muse_tts_policy_notice_pending());
        assert(s_session_provider->start("hello"));
        assert(s_t2_starts == 1);
        break;
    case 9:   /* preferences persist under their NVS keys */
        muse_tts_policy_set_mode(MUSE_TTS_MODE_B);
        muse_tts_policy_set_voice("zh-CN-YunxiNeural");
        muse_tts_policy_set_provider("edge");
        muse_tts_policy_ack_notice();
        assert(nvs_u8_is("mode", MUSE_TTS_MODE_B));
        assert(nvs_str_is("voice", "zh-CN-YunxiNeural"));
        assert(nvs_str_is("prov", "edge"));
        assert(nvs_u8_is("nt_edge", 1));
        assert(!strcmp(muse_test_edge_voice, "zh-CN-YunxiNeural"));
        break;
    case 10:   /* a build without realtime calls is always Mode B */
#if !CONFIG_MUSE_REALTIME_VOICE
        assert(muse_tts_policy_effective_mode() == MUSE_TTS_MODE_B);
        muse_tts_policy_note_cap_a(false);
        muse_tts_policy_set_mode(MUSE_TTS_MODE_A);
        assert(muse_tts_policy_effective_mode() == MUSE_TTS_MODE_B);
#endif
        break;
    case 11:   /* voice catalogs are per-provider; a switch resets an absent voice */
        assert(muse_tts_policy_active_provider_index() == 0);
        assert(muse_tts_policy_provider_voice_count(0) == 2);
        assert(!strcmp(muse_tts_policy_provider_voice(0, 0)->id, "zh-CN-XiaoxiaoNeural"));
        assert(!strcmp(muse_tts_policy_provider_voice(0, 1)->name, "Yunxi"));
        assert(!strcmp(muse_tts_policy_provider_voice(0, 1)->locale, "zh-CN"));
        assert(!muse_tts_policy_provider_voice(0, 2));   /* past the end */
        assert(!muse_tts_policy_provider_voice(1, 0));   /* past the registry */
        assert(muse_tts_policy_provider_voice_count(1) == 0);
        assert(muse_tts_policy_voice_valid(""));
        assert(muse_tts_policy_voice_valid("zh-CN-YunxiNeural"));
        assert(!muse_tts_policy_voice_valid("v2"));
        assert(muse_tts_policy_register_provider("test2", "Test Two", &s_t2_ops, t2_set_voice, s_t2_voices, 2, false));
        muse_tts_policy_set_voice("zh-CN-YunxiNeural");
        muse_tts_policy_set_provider("test2");   /* shared id: kept */
        assert(muse_tts_policy_active_provider_index() == 1);
        assert(!strcmp(muse_tts_policy_voice(), "zh-CN-YunxiNeural"));
        assert(!strcmp(muse_test_t2_voice, "zh-CN-YunxiNeural"));
        assert(muse_tts_policy_provider_voice_count(1) == 2);
        muse_tts_policy_set_voice("v2");
        muse_tts_policy_set_provider("edge");    /* edge has no "v2": reset + persist */
        assert(!muse_tts_policy_voice()[0]);
        assert(nvs_str_is("voice", ""));
        assert(!muse_test_edge_voice[0]);        /* the provider got its default */
        muse_tts_policy_set_voice("zh-CN-XiaoxiaoNeural");
        muse_tts_policy_ack_notice();
        muse_tts_policy_set_fallback("test2");   /* the fallback path resets too */
        assert(!muse_tts_policy_voice()[0]);
        assert(nvs_str_is("voice", ""));
        break;
    case 12:   /* a provider without a catalog keeps any stored voice */
        assert(muse_tts_policy_register_provider("test2", "Test Two", &s_t2_ops, t2_set_voice, NULL, 0, false));
        muse_tts_policy_set_voice("anything");
        muse_tts_policy_set_provider("test2");
        assert(!strcmp(muse_tts_policy_voice(), "anything"));
        assert(muse_tts_policy_voice_valid("anything"));
        assert(muse_tts_policy_provider_voice_count(1) == 0);
        break;
    case 13: {   /* the key store: per-provider NVS keys, regions, limits, clearing */
        char buf[MUSE_TTS_KEY_MAX + 1];
        assert(!muse_tts_key_present("test2"));
        assert(!muse_tts_key_get("test2", buf, sizeof buf));
        assert(muse_tts_key_set("test2", "secret-key"));
        assert(muse_tts_key_present("test2"));
        assert(muse_tts_key_get("test2", buf, sizeof buf) && !strcmp(buf, "secret-key"));
        assert(!muse_tts_key_present("edge"));   /* one provider's key is not another's */
        assert(muse_tts_region_set("test2", "eastasia"));
        assert(muse_tts_region_get("test2", buf, sizeof buf) && !strcmp(buf, "eastasia"));
        assert(!muse_tts_region_present("edge"));
        char big[MUSE_TTS_KEY_MAX + 2];
        memset(big, 'x', sizeof big - 1);
        big[sizeof big - 1] = '\0';
        assert(!muse_tts_key_set("test2", big));   /* too long: refused, the old key stays */
        assert(muse_tts_key_get("test2", buf, sizeof buf) && !strcmp(buf, "secret-key"));
        assert(muse_tts_key_set("test2", ""));     /* an empty value clears */
        assert(!muse_tts_key_present("test2"));
        assert(muse_tts_key_set("test2", NULL));   /* clearing an unset key is fine */
        assert(muse_tts_region_set("test2", ""));
        assert(!muse_tts_region_present("test2"));
        break;
    }
    case 14:   /* start failures switch to the configured fallback, authorization inherited */
        assert(muse_tts_policy_register_provider("test2", "Test Two", &s_t2_ops, t2_set_voice, s_t2_voices, 2, false));
        muse_tts_policy_set_provider("edge");   /* persist the manual primary the fallback must not lose */
        assert(muse_tts_policy_set_fallback_provider("test2"));
        assert(!muse_tts_policy_set_fallback_provider("nope"));   /* unregistered: refused */
        assert(!strcmp(muse_tts_policy_fallback_provider(), "test2"));
        assert(nvs_str_is("fbprov", "test2"));
        muse_tts_policy_ack_notice();
        s_edge_fail_start = true;
        assert(!s_session_provider->start("one"));
        assert(!s_session_provider->start("two"));
        assert(!strcmp(muse_tts_policy_provider(), "edge"));   /* below the streak: no switch */
        assert(!muse_tts_policy_fallback_engaged());
        assert(!s_session_provider->start("three"));   /* third failure: the fallback takes over */
        assert(!strcmp(muse_tts_policy_provider(), "test2"));
        assert(muse_tts_policy_fallback_engaged());
        assert(s_edge_cancels == 1);   /* the auto-switch cancels the failing primary */
        assert(!muse_tts_policy_notice_pending());   /* inherited, no second notice */
        assert(nvs_str_is("prov", "edge"));   /* RAM-only switch: the manual primary stays persisted */
        assert(nvs_u8_is("nt_test2", 1));
        assert(s_session_provider->start("hello"));
        assert(s_t2_starts == 1 && s_edge_starts == 0);
        muse_tts_policy_set_provider("edge");   /* a manual choice overrides the switch */
        assert(!muse_tts_policy_fallback_engaged());
        break;
    case 15:   /* FAILED counts once per request; DONE resets the streak; cancel is not a failure */
        assert(muse_tts_policy_register_provider("test2", "Test Two", &s_t2_ops, t2_set_voice, s_t2_voices, 2, false));
        assert(muse_tts_policy_set_fallback_provider("test2"));
        muse_tts_policy_ack_notice();
        s_edge_state = MUSE_TTS_RUNNING;
        assert(s_session_provider->start("a"));
        assert(s_session_provider->state() == MUSE_TTS_RUNNING);
        s_edge_state = MUSE_TTS_FAILED;
        assert(s_session_provider->state() == MUSE_TTS_FAILED);
        assert(s_session_provider->state() == MUSE_TTS_FAILED);   /* polled again: still one failure */
        s_edge_state = MUSE_TTS_RUNNING;
        assert(s_session_provider->start("b"));
        s_edge_state = MUSE_TTS_FAILED;
        s_session_provider->state();   /* streak 2 */
        assert(!strcmp(muse_tts_policy_provider(), "edge"));
        s_edge_state = MUSE_TTS_RUNNING;
        assert(s_session_provider->start("c"));
        s_edge_state = MUSE_TTS_DONE;
        s_session_provider->state();   /* a completed synthesis resets the streak */
        for (int i = 0; i < 2; i++) {
            s_edge_state = MUSE_TTS_RUNNING;
            assert(s_session_provider->start("d"));
            s_edge_state = MUSE_TTS_FAILED;
            s_session_provider->state();
        }
        assert(!strcmp(muse_tts_policy_provider(), "edge"));   /* streak 2 again: no switch */
        s_edge_state = MUSE_TTS_RUNNING;
        assert(s_session_provider->start("e"));
        s_session_provider->cancel();   /* an interruption is not a synthesis failure */
        s_edge_state = MUSE_TTS_IDLE;
        s_session_provider->state();
        assert(!strcmp(muse_tts_policy_provider(), "edge"));
        s_edge_state = MUSE_TTS_RUNNING;
        assert(s_session_provider->start("f"));
        s_edge_state = MUSE_TTS_FAILED;
        s_session_provider->state();   /* third failure */
        assert(!strcmp(muse_tts_policy_provider(), "test2"));
        assert(muse_tts_policy_fallback_engaged());
        break;
    case 16:   /* no fallback (or itself) configured: failures never switch */
        muse_tts_policy_ack_notice();
        s_edge_fail_start = true;
        for (int i = 0; i < 5; i++) assert(!s_session_provider->start("x"));
        assert(!strcmp(muse_tts_policy_provider(), "edge"));
        assert(!muse_tts_policy_fallback_engaged());
        assert(muse_tts_policy_set_fallback_provider("edge"));   /* itself: never a switch */
        for (int i = 0; i < 3; i++) assert(!s_session_provider->start("x"));
        assert(!strcmp(muse_tts_policy_provider(), "edge"));
        assert(!muse_tts_policy_fallback_engaged());
        assert(muse_tts_policy_set_fallback_provider(""));   /* empty clears */
        assert(!muse_tts_policy_fallback_provider()[0]);
        assert(nvs_str_is("fbprov", ""));
        break;
    case 17:   /* a keyed provider stays silent until its key is set; a missing key feeds the fallback */
        assert(muse_tts_policy_register_provider("test2", "Test Two", &s_t2_ops, t2_set_voice, s_t2_voices, 2, true));
        assert(muse_tts_policy_provider_keyed(1));
        assert(!muse_tts_policy_provider_keyed(0));
        muse_tts_policy_set_provider("test2");
        muse_tts_policy_ack_notice();
        assert(!muse_tts_policy_provider_key_set(1));
        assert(!s_session_provider->start("secret"));   /* no key: captions, nothing sent */
        assert(s_t2_starts == 0);
        assert(muse_tts_key_set("test2", "k"));
        assert(muse_tts_policy_provider_key_set(1));
        assert(s_session_provider->start("hello"));
        assert(s_t2_starts == 1);
        assert(muse_tts_key_set("test2", ""));   /* key removed: start failures again */
        assert(muse_tts_policy_set_fallback_provider("edge"));
        assert(!s_session_provider->start("a"));   /* failure 2 (the first keyless start counted) */
        assert(!strcmp(muse_tts_policy_provider(), "test2"));
        assert(!s_session_provider->start("b"));   /* third: fall back to keyless edge */
        assert(!strcmp(muse_tts_policy_provider(), "edge"));
        assert(!muse_tts_policy_notice_pending());
        assert(s_session_provider->start("hello"));
        assert(s_edge_starts == 1);
        break;
    case 18:   /* the auto-fallback toggle gates the switch (default on) */
        assert(muse_tts_policy_register_provider("test2", "Test Two", &s_t2_ops, t2_set_voice, s_t2_voices, 2, false));
        assert(muse_tts_policy_set_fallback_provider("test2"));
        muse_tts_policy_set_provider("edge");
        muse_tts_policy_ack_notice();
        assert(muse_tts_policy_autofb_enabled());   /* default on */
        muse_tts_policy_set_autofb(false);
        assert(!muse_tts_policy_autofb_enabled());
        assert(nvs_u8_is("autofb", 0));
        s_edge_fail_start = true;
        for (int i = 0; i < 4; i++) assert(!s_session_provider->start("x"));   /* past the streak, off */
        assert(!strcmp(muse_tts_policy_provider(), "edge"));   /* no switch */
        assert(!muse_tts_policy_fallback_engaged());
        assert(s_edge_cancels == 0);   /* the primary was never canceled */
        muse_tts_policy_set_autofb(true);
        assert(nvs_u8_is("autofb", 1));
        muse_tts_policy_set_provider("edge");   /* reset the streak */
        muse_tts_policy_ack_notice();
        assert(!s_session_provider->start("a"));
        assert(!s_session_provider->start("b"));
        assert(!strcmp(muse_tts_policy_provider(), "edge"));   /* below the streak */
        assert(!s_session_provider->start("c"));   /* third: on, the fallback takes over */
        assert(!strcmp(muse_tts_policy_provider(), "test2"));
        assert(muse_tts_policy_fallback_engaged());
        assert(nvs_str_is("prov", "edge"));   /* still RAM-only */
        break;
    default:
        assert(!"unknown case");
    }
    return 0;
}