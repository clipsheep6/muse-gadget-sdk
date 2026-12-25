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

/*
 * TTS policy (FR-01 / FR-13, SPEC §8.1): picks the voice mode and provider,
 * gates third-party synthesis behind a first-use notice, caches the Mode A
 * account-capability probe, and makes a fallback provider follow the primary's
 * authorization. Wraps the registered providers (Edge TTS ships built in) and
 * registers the policy provider with muse_tts_set_provider at startup.
 *
 * Mode B (interruptible turn: native ASR + external TTS, captions without it)
 * and Mode A (Muse native realtime call) are both phase 1. Auto resolves by
 * the account's cached capability and probes it with the first call attempt
 * (404 = not enabled); a manual choice overrides Auto. The notice gate blocks
 * any reply text from leaving for a third party until the user acknowledges
 * (muse_tts_policy_ack_notice, wired to Settings by FR-13).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "muse_tts.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MUSE_TTS_MODE_AUTO = 0,   /* by account capability: A when allowed/unchecked, B once rejected */
    MUSE_TTS_MODE_B = 1,      /* force external TTS (never probes) */
    MUSE_TTS_MODE_A = 2,      /* force realtime call (the attempt itself probes) */
} muse_tts_mode_t;

typedef enum {
    MUSE_TTS_CAP_UNKNOWN = 0,
    MUSE_TTS_CAP_ALLOWED = 1,
    MUSE_TTS_CAP_REJECTED = 2,
} muse_tts_cap_t;

/* Loads preferences, initializes Edge TTS and registers the policy provider.
 * Call once at startup, before the Muse session starts. */
void muse_tts_policy_init(void);

/* FR-13 manual mode override (persisted). Re-selecting Auto re-arms a cached
 * rejection (the account may have gained realtime since): the next call probes
 * again. */
void muse_tts_policy_set_mode(muse_tts_mode_t mode);
muse_tts_mode_t muse_tts_policy_mode(void);

/* The mode in effect now: a manual choice as-is; Auto resolves by the cached
 * capability (ALLOWED or UNKNOWN -> A, REJECTED -> B). UNKNOWN probes with the
 * first call attempt, so no per-call probe latency is added afterwards. A build
 * without CONFIG_MUSE_REALTIME_VOICE is always B. */
muse_tts_mode_t muse_tts_policy_effective_mode(void);

/* FR-13 voice selection (persisted and applied to the provider). */
void muse_tts_policy_set_voice(const char *voice);
/* The stored voice ("" = the provider's default) and provider name, for the
 * settings UI's current-value display (P1-T10). */
const char *muse_tts_policy_voice(void);
const char *muse_tts_policy_provider(void);

/* Selects the primary provider by name (a registered one; persisted). Switching
 * to a provider not yet acknowledged re-arms the notice gate; a stored voice
 * outside the new provider's catalog resets to "" (its default). */
void muse_tts_policy_set_provider(const char *name);

/* Provider registry (FR-13): a TTS API registers its name, a display label,
 * its ops, an optional voice setter and its compile-time voice catalog once
 * at startup, before init returns. Edge registers itself in init; Settings
 * lists the registered names and the active provider's voices. `voices` may
 * be NULL/0 (no catalog: Settings hides the Voice row, any stored voice is
 * kept). `keyed` marks a provider whose API key lives in muse_tts_key.h's
 * NVS store: start() declines until the key is set (Settings shows the key
 * state). Names must differ within their first 12 characters (the NVS
 * consent/key slots truncate to that). Returns false on a duplicate name,
 * invalid ops or a full table. */
bool muse_tts_policy_register_provider(const char *name, const char *label,
                                       const muse_tts_provider_t *ops,
                                       void (*set_voice)(const char *),
                                       const muse_tts_voice_t *voices, size_t nvoices,
                                       bool keyed);
size_t muse_tts_policy_provider_count(void);
const char *muse_tts_policy_provider_name(size_t i);
const char *muse_tts_policy_provider_label(size_t i);
/* Whether the registered provider needs an API key, and whether one is stored
 * (always false for a keyless provider). Settings' "key set / no key" state. */
bool muse_tts_policy_provider_keyed(size_t i);
bool muse_tts_policy_provider_key_set(size_t i);

/* The registered provider's voice catalog (FR-13): count 0 when it has none,
 * voice NULL past the end. The active provider's index is provider_count()
 * when the stored name isn't registered. */
size_t muse_tts_policy_provider_voice_count(size_t provider_i);
const muse_tts_voice_t *muse_tts_policy_provider_voice(size_t provider_i, size_t j);
size_t muse_tts_policy_active_provider_index(void);
/* True when `id` is "" (the provider's default) or in the active provider's
 * catalog; a provider without a catalog keeps any id (nothing to validate). */
bool muse_tts_policy_voice_valid(const char *id);

/* Switches to a fallback provider that FOLLOWS the primary's authorization:
 * it inherits the primary's notice acknowledgment, so no second notice is
 * asked (SPEC §8.1 备用授权). The switch is RAM-only: the user's manual primary
 * stays persisted ("prov"), so a transient outage never permanently loses it —
 * a reboot restores the primary and a manual set_provider overrides. The
 * inherited consent is persisted per provider. */
void muse_tts_policy_set_fallback(const char *name);

/* The standby fallback provider (persisted; "" = none). After
 * MUSE_TTS_FALLBACK_FAILS consecutive failed syntheses (start declined —
 * including a keyed provider without its key — or the request ended FAILED),
 * the policy switches to it via set_fallback, so the authorization is
 * inherited and the switch is logged. A completed synthesis resets the
 * streak; a manual set_provider clears the streak and the engaged flag.
 * set_fallback_provider returns false for a name that isn't registered. */
#define MUSE_TTS_FALLBACK_FAILS 3
bool muse_tts_policy_set_fallback_provider(const char *name);
const char *muse_tts_policy_fallback_provider(void);
/* True once the automatic switch happened, until a manual set_provider (or
 * reboot). For Settings' status note; the switch itself is in the log. */
bool muse_tts_policy_fallback_engaged(void);

/* The automatic-fallback opt-in (NVS "autofb" in the policy's namespace,
 * default on). Off: a primary failure stays captions — note_failure never
 * switches to the backup provider. On: the RAM-only transient fallback above.
 * The toggle is the user's control; no consent re-arm or restore machinery. */
void muse_tts_policy_set_autofb(bool on);
bool muse_tts_policy_autofb_enabled(void);

/* True while the active provider still needs its first-use notice: start()
 * declines (captions) and no reply text is sent to the third party. */
bool muse_tts_policy_notice_pending(void);

/* The user acknowledged the notice for the active provider (persisted). After
 * this, synthesis proceeds. The Settings UI calls this (FR-13). */
void muse_tts_policy_ack_notice(void);

/* Mode A account-capability cache (persisted). The realtime-call gate reports
 * each call's verdict: live -> allowed, HTTP 404 -> rejected; any other failure
 * (timeout, 5xx) is NOT a verdict and leaves the cache unchanged. */
muse_tts_cap_t muse_tts_policy_cap_a(void);
void muse_tts_policy_note_cap_a(bool rejected);

#ifdef __cplusplus
}
#endif