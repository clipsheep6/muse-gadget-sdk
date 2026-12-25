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

/* TTS policy. See muse_tts_policy.h. Mode B wraps the registered TTS providers
 * (Edge when CONFIG_MUSE_TTS_EDGE); Mode A is the Muse realtime call, gated by
 * the account's cached capability. The notice gate, manual preferences,
 * capability cache and provider registry are the product seams SPEC §8.1 /
 * PRD FR-01/FR-13 require. Preferences persist in NVS ("muse_tts"). */

#include "muse_tts_policy.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"
#include "muse_tts.h"
#include "muse_tts_key.h"
#if CONFIG_MUSE_TTS_EDGE
#include "muse_tts_edge.h"
#endif
#if CONFIG_MUSE_TTS_AZURE
#include "muse_tts_azure.h"
#endif
#include "nvs.h"
#if CONFIG_MUSE_REALTIME_VOICE
#include "muse_voice_call.h"
#endif

static const char *TAG = "muse_tts_policy";
#define NS "muse_tts"

static struct {
    muse_tts_mode_t mode;
    muse_tts_cap_t cap_a;
    char provider[16];
    char voice[64];
    char fbprov[16];   /* standby fallback provider; "" = none */
    bool ready;
} s_p;

/* Provider registry: Edge registers itself in init; a later TTS API registers
 * the same way. Small and static — the settings UI lists it, the hot path
 * dispatches through the active entry. */
#define PROVIDER_MAX 4
typedef struct {
    char name[16];
    char label[24];
    const muse_tts_provider_t *ops;
    void (*set_voice)(const char *);
    const muse_tts_voice_t *voices;   /* compile-time catalog; NULL/0 = none */
    size_t nvoices;
    bool keyed;                       /* needs an API key from muse_tts_key's NVS store */
} provider_entry_t;
static provider_entry_t s_providers[PROVIDER_MAX];
static size_t s_provider_n;

static bool s_notice_active;   /* the active provider's first-use notice acknowledged */
static bool s_notice_shown;    /* surfaced the pending notice once already */
static bool s_key_shown;       /* surfaced the missing-key warning once already */
static int s_fail_streak;      /* consecutive failed syntheses (start declined or FAILED) */
static bool s_req_open;        /* a started request whose outcome hasn't been counted yet */
static bool s_fb_engaged;      /* the automatic fallback switch happened (manual choice clears) */
static bool s_autofb;          /* the automatic fallback opt-in (NVS "autofb", default on) */

/* Settings (LVGL task) mutates provider/voice/consent while the session task
 * runs start/read/state/cancel. One mutex serializes them so a name is never
 * read mid-write and a switch cancels the superseded provider atomically.
 * Created in init before either task runs; NULL guards keep pre-init calls safe. */
static SemaphoreHandle_t s_lock;
static void policy_lock(void) { if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); }
static void policy_unlock(void) { if (s_lock) xSemaphoreGive(s_lock); }

/* ---- NVS ---- */

static void consent_key(const char *name, char *out, size_t n) {
    snprintf(out, n, "nt_%.12s", name);   /* "nt_edge"; NVS keys cap at 15 chars */
}

static bool load_consent(const char *name) {
    char key[16];
    consent_key(name, key, sizeof key);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t v = 0;
    nvs_get_u8(h, key, &v);
    nvs_close(h);
    return v != 0;
}

static void save_consent(const char *name, bool v) {
    char key[16];
    consent_key(name, key, sizeof key);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, key, v ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

static void save_u8(const char *key, uint8_t v) {
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, key, v);
    nvs_commit(h);
    nvs_close(h);
}

static void save_str(const char *key, const char *v) {
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, key, v);
    nvs_commit(h);
    nvs_close(h);
}

static void load_prefs(void) {
    s_p.mode = MUSE_TTS_MODE_AUTO;
    s_p.cap_a = MUSE_TTS_CAP_UNKNOWN;
    strcpy(s_p.provider, "edge");
    s_p.voice[0] = '\0';
    s_p.fbprov[0] = '\0';
    s_autofb = true;   /* default on: the documented automatic fallback */
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t u;
    if (nvs_get_u8(h, "mode", &u) == ESP_OK && u <= MUSE_TTS_MODE_A) s_p.mode = (muse_tts_mode_t)u;
    if (nvs_get_u8(h, "cap_a", &u) == ESP_OK && u <= MUSE_TTS_CAP_REJECTED) s_p.cap_a = (muse_tts_cap_t)u;
    if (nvs_get_u8(h, "autofb", &u) == ESP_OK) s_autofb = u != 0;
    size_t len = sizeof s_p.provider;
    nvs_get_str(h, "prov", s_p.provider, &len);
    len = sizeof s_p.voice;
    nvs_get_str(h, "voice", s_p.voice, &len);
    len = sizeof s_p.fbprov;
    nvs_get_str(h, "fbprov", s_p.fbprov, &len);
    nvs_close(h);
}

/* ---- Provider selection ---- */

static size_t provider_index(const char *name) {
    for (size_t i = 0; i < s_provider_n; i++) {
        if (!strcmp(s_providers[i].name, name)) return i;
    }
    return s_provider_n;   /* not registered */
}

/* The active provider's entry, or NULL when the stored name isn't registered
 * (an unknown provider: captions). */
static const provider_entry_t *active_provider(void) {
    size_t i = provider_index(s_p.provider);
    return i < s_provider_n ? &s_providers[i] : NULL;
}

/* "" (the provider's default) is always valid; a provider without a catalog
 * keeps any id — there is nothing to validate against. */
static bool voice_in_catalog(const provider_entry_t *p, const char *id) {
    if (!id[0] || !p->nvoices) return true;
    for (size_t j = 0; j < p->nvoices; j++) {
        if (!strcmp(p->voices[j].id, id)) return true;
    }
    return false;
}

/* Applies the stored voice to the active provider; one outside its catalog
 * resets to "" (default) and persists, so a switch never carries a voice the
 * new endpoint would reject. */
static void apply_voice(void) {
    const provider_entry_t *p = active_provider();
    if (!p) return;
    if (!voice_in_catalog(p, s_p.voice)) {
        s_p.voice[0] = '\0';
        save_str("voice", "");
    }
    if (p->set_voice) p->set_voice(s_p.voice[0] ? s_p.voice : NULL);
}

/* One failed synthesis (start declined, or the request ended FAILED). At
 * MUSE_TTS_FALLBACK_FAILS in a row the standby fallback takes over via
 * fallback_locked, inheriting the primary's authorization (SPEC §8.1).
 * Called with s_lock held (from policy_start / policy_state). */
static void fallback_locked(const char *name);
static void note_failure(void) {
    s_req_open = false;
    if (++s_fail_streak < MUSE_TTS_FALLBACK_FAILS) return;
    s_fail_streak = 0;
    if (!s_autofb) return;   /* the user opted out: primary failure stays captions, no third-party switch */
    const char *fb = s_p.fbprov;
    if (!fb[0] || !strcmp(fb, s_p.provider) || provider_index(fb) >= s_provider_n) return;
    ESP_LOGW(TAG, "provider %s failed %d syntheses in a row; switching to fallback %s",
             s_p.provider, MUSE_TTS_FALLBACK_FAILS, fb);
    fallback_locked(fb);
    s_fb_engaged = true;
}

static bool policy_start_locked(const char *text) {
    if (!s_p.ready) return false;
    const provider_entry_t *p = active_provider();
    if (!p) return false;
    if (!s_notice_active) {
        if (!s_notice_shown) {
            s_notice_shown = true;
            ESP_LOGW(TAG, "first use: reply text would go to %s TTS (third party); "
                          "acknowledge in Settings to enable voice replies", s_p.provider);
        }
        return false;   /* no reply text leaves before the notice is acknowledged */
    }
    if (p->keyed && !muse_tts_key_present(p->name)) {
        if (!s_key_shown) {
            s_key_shown = true;
            ESP_LOGW(TAG, "no API key set for %s; send tts.key=%s:<key> from Phone setup "
                          "or the USB console", s_p.provider, s_p.provider);
        }
        note_failure();   /* a start failure: counts toward the fallback streak */
        return false;
    }
    bool ok = p->ops->start(text);
    if (ok) s_req_open = true;
    else note_failure();
    return ok;
}

static bool policy_start(const char *text) {
    policy_lock();
    bool ok = policy_start_locked(text);
    policy_unlock();
    return ok;
}

static size_t policy_read(uint8_t *buf, size_t len) {
    policy_lock();
    const provider_entry_t *p = active_provider();
    size_t n = p ? p->ops->read(buf, len) : 0;
    policy_unlock();
    return n;
}

static muse_tts_state_t policy_state(void) {
    policy_lock();
    const provider_entry_t *p = active_provider();
    muse_tts_state_t st = p ? p->ops->state() : MUSE_TTS_IDLE;
    /* The session polls state(): count each request's outcome once. DONE
     * resets the failure streak; FAILED feeds the fallback trigger. */
    if (s_req_open && (st == MUSE_TTS_DONE || st == MUSE_TTS_FAILED)) {
        s_req_open = false;
        if (st == MUSE_TTS_DONE) s_fail_streak = 0;
        else note_failure();
    }
    policy_unlock();
    return st;
}

static void policy_cancel(void) {
    policy_lock();
    s_req_open = false;   /* an interruption is not a synthesis failure */
    const provider_entry_t *p = active_provider();
    if (p) p->ops->cancel();
    policy_unlock();
}

static const muse_tts_provider_t s_policy_provider = {
    .start = policy_start,
    .read = policy_read,
    .state = policy_state,
    .cancel = policy_cancel,
};

/* ---- Mode A call gate (the realtime-call seam, FR-13) ---- */

#if CONFIG_MUSE_REALTIME_VOICE
static bool call_allowed(void) {
    return muse_tts_policy_effective_mode() == MUSE_TTS_MODE_A;
}

/* Session task: the gate reports every call's verdict; only a changed one
 * writes NVS (once per account state, never per call). */
static void call_outcome(int status) {
    if (status == 0) muse_tts_policy_note_cap_a(false);        /* live: allowed */
    else if (status == 404) muse_tts_policy_note_cap_a(true);  /* not enabled */
    /* any other status (timeout, 5xx) is not a capability verdict */
}

static const muse_voice_call_gate_t s_call_gate = {
    .allowed = call_allowed,
    .outcome = call_outcome,
};
#endif

/* ---- Public API ---- */

void muse_tts_policy_init(void) {
    if (s_p.ready) return;
    s_lock = xSemaphoreCreateMutex();
    load_prefs();
    s_notice_active = load_consent(s_p.provider);
#if CONFIG_MUSE_TTS_EDGE
    {
        muse_tts_edge_init();
        size_t nvoices;
        const muse_tts_voice_t *voices = muse_tts_edge_voices(&nvoices);
        muse_tts_policy_register_provider("edge", "Edge TTS", muse_tts_edge_provider(), muse_tts_edge_set_voice,
                                          voices, nvoices, false);
    }
#endif
#if CONFIG_MUSE_TTS_AZURE
    {
        muse_tts_azure_init();
        size_t nvoices;
        const muse_tts_voice_t *voices = muse_tts_azure_voices(&nvoices);
        muse_tts_policy_register_provider("azure", "Azure TTS", muse_tts_azure_provider(), muse_tts_azure_set_voice,
                                          voices, nvoices, true);
    }
#endif
    apply_voice();
    muse_tts_set_provider(&s_policy_provider);
#if CONFIG_MUSE_REALTIME_VOICE
    muse_voice_call_set_gate(&s_call_gate);
#endif
    s_p.ready = true;
    ESP_LOGI(TAG, "ready: mode %d provider %s notice %s", (int)s_p.mode, s_p.provider,
             s_notice_active ? "acknowledged" : "pending");
}

void muse_tts_policy_set_mode(muse_tts_mode_t mode) {
    policy_lock();
    s_p.mode = mode;
    save_u8("mode", (uint8_t)mode);
    /* Re-selecting Auto re-arms a stale rejection: the account may have gained
     * realtime since, so the next call probes again. */
    if (mode == MUSE_TTS_MODE_AUTO && s_p.cap_a == MUSE_TTS_CAP_REJECTED) {
        s_p.cap_a = MUSE_TTS_CAP_UNKNOWN;
        save_u8("cap_a", (uint8_t)s_p.cap_a);
    }
    policy_unlock();
}

muse_tts_mode_t muse_tts_policy_mode(void) { return s_p.mode; }

muse_tts_mode_t muse_tts_policy_effective_mode(void) {
#if CONFIG_MUSE_REALTIME_VOICE
    policy_lock();
    muse_tts_mode_t m;
    if (s_p.mode != MUSE_TTS_MODE_AUTO) m = s_p.mode;
    /* UNKNOWN probes with the first call attempt; REJECTED goes straight to B. */
    else m = s_p.cap_a == MUSE_TTS_CAP_REJECTED ? MUSE_TTS_MODE_B : MUSE_TTS_MODE_A;
    policy_unlock();
    return m;
#else
    return MUSE_TTS_MODE_B;   /* no realtime calls in this build */
#endif
}

void muse_tts_policy_set_voice(const char *voice) {
    if (!voice) voice = "";
    policy_lock();
    strncpy(s_p.voice, voice, sizeof s_p.voice - 1);
    s_p.voice[sizeof s_p.voice - 1] = '\0';
    save_str("voice", s_p.voice);
    const provider_entry_t *p = active_provider();
    if (p && p->set_voice) p->set_voice(s_p.voice[0] ? s_p.voice : NULL);
    policy_unlock();
}

const char *muse_tts_policy_voice(void) { return s_p.voice; }
const char *muse_tts_policy_provider(void) { return s_p.provider; }

void muse_tts_policy_set_provider(const char *name) {
    if (!name || !name[0]) name = "edge";
    policy_lock();
    const provider_entry_t *old = active_provider();
    if (old && strcmp(old->name, name)) old->ops->cancel();   /* stop the superseded reply */
    strncpy(s_p.provider, name, sizeof s_p.provider - 1);
    s_p.provider[sizeof s_p.provider - 1] = '\0';
    save_str("prov", s_p.provider);
    s_notice_active = load_consent(s_p.provider);   /* a new provider re-arms the gate */
    s_notice_shown = false;
    s_key_shown = false;
    s_fail_streak = 0;      /* a manual choice overrides the automatic fallback */
    s_req_open = false;
    s_fb_engaged = false;
    apply_voice();
    policy_unlock();
}

/* The automatic switch, called with s_lock held (note_failure) or via the
 * public wrapper. RAM-only: the user's manual primary stays in NVS ("prov"),
 * so a transient outage doesn't permanently lose it — a reboot restores it and
 * a manual set_provider overrides. Consent inheritance is the documented
 * SPEC §8.1 design (flagged for owner review), persisted per provider. */
static void fallback_locked(const char *name) {
    if (!name || !name[0]) return;
    bool inherited = s_notice_active;   /* the fallback follows the primary's authorization */
    const provider_entry_t *old = active_provider();
    if (old && strcmp(old->name, name)) old->ops->cancel();   /* stop the superseded reply */
    strncpy(s_p.provider, name, sizeof s_p.provider - 1);
    s_p.provider[sizeof s_p.provider - 1] = '\0';
    save_consent(s_p.provider, inherited);
    s_notice_active = inherited;
    s_notice_shown = false;
    s_key_shown = false;
    s_fail_streak = 0;
    s_req_open = false;
    apply_voice();
}

void muse_tts_policy_set_fallback(const char *name) {
    policy_lock();
    fallback_locked(name);
    policy_unlock();
}

bool muse_tts_policy_set_fallback_provider(const char *name) {
    policy_lock();
    bool ok = true;
    if (name && name[0] && provider_index(name) >= s_provider_n) ok = false;
    else {
        snprintf(s_p.fbprov, sizeof s_p.fbprov, "%s", name ? name : "");
        save_str("fbprov", s_p.fbprov);
    }
    policy_unlock();
    return ok;
}

const char *muse_tts_policy_fallback_provider(void) { return s_p.fbprov; }
bool muse_tts_policy_fallback_engaged(void) { return s_fb_engaged; }

void muse_tts_policy_set_autofb(bool on) {
    policy_lock();
    s_autofb = on;
    save_u8("autofb", on ? 1 : 0);
    policy_unlock();
}

bool muse_tts_policy_autofb_enabled(void) { return s_autofb; }

bool muse_tts_policy_notice_pending(void) {
    policy_lock();
    bool pending = s_p.ready && active_provider() != NULL && !s_notice_active;
    policy_unlock();
    return pending;
}

void muse_tts_policy_ack_notice(void) {
    policy_lock();
    s_notice_active = true;
    s_notice_shown = false;
    save_consent(s_p.provider, true);
    ESP_LOGI(TAG, "notice acknowledged for %s", s_p.provider);
    policy_unlock();
}

muse_tts_cap_t muse_tts_policy_cap_a(void) { return s_p.cap_a; }

void muse_tts_policy_note_cap_a(bool rejected) {
    policy_lock();
    muse_tts_cap_t cap = rejected ? MUSE_TTS_CAP_REJECTED : MUSE_TTS_CAP_ALLOWED;
    if (s_p.cap_a != cap) {   /* the gate reports every call: write only on a change */
        s_p.cap_a = cap;
        save_u8("cap_a", (uint8_t)cap);
    }
    policy_unlock();
}

bool muse_tts_policy_register_provider(const char *name, const char *label,
                                       const muse_tts_provider_t *ops,
                                       void (*set_voice)(const char *),
                                       const muse_tts_voice_t *voices, size_t nvoices,
                                       bool keyed) {
    if (!name || !name[0] || !ops || !ops->start || !ops->read || !ops->state || !ops->cancel) return false;
    if (provider_index(name) < s_provider_n) return false;   /* duplicate name */
    if (s_provider_n >= PROVIDER_MAX) return false;
    provider_entry_t *e = &s_providers[s_provider_n++];
    strncpy(e->name, name, sizeof e->name - 1);
    e->name[sizeof e->name - 1] = '\0';
    snprintf(e->label, sizeof e->label, "%s", label && label[0] ? label : name);
    e->ops = ops;
    e->set_voice = set_voice;
    e->voices = nvoices ? voices : NULL;
    e->nvoices = nvoices ? nvoices : 0;
    e->keyed = keyed;
    return true;
}

size_t muse_tts_policy_provider_count(void) { return s_provider_n; }
const char *muse_tts_policy_provider_name(size_t i) { return i < s_provider_n ? s_providers[i].name : ""; }
const char *muse_tts_policy_provider_label(size_t i) { return i < s_provider_n ? s_providers[i].label : ""; }
bool muse_tts_policy_provider_keyed(size_t i) { return i < s_provider_n && s_providers[i].keyed; }
bool muse_tts_policy_provider_key_set(size_t i) {
    return i < s_provider_n && s_providers[i].keyed && muse_tts_key_present(s_providers[i].name);
}

size_t muse_tts_policy_provider_voice_count(size_t provider_i) {
    return provider_i < s_provider_n ? s_providers[provider_i].nvoices : 0;
}

const muse_tts_voice_t *muse_tts_policy_provider_voice(size_t provider_i, size_t j) {
    if (provider_i >= s_provider_n || j >= s_providers[provider_i].nvoices) return NULL;
    return &s_providers[provider_i].voices[j];
}

size_t muse_tts_policy_active_provider_index(void) { return provider_index(s_p.provider); }

bool muse_tts_policy_voice_valid(const char *id) {
    const provider_entry_t *p = active_provider();
    return !p || voice_in_catalog(p, id ? id : "");
}