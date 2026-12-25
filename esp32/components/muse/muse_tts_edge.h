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
 * Edge TTS streaming provider (Mode B, FR-01). Implements muse_tts_provider_t
 * over the free Edge read-aloud WSS endpoint: DRM v2 clock token, SSML request,
 * streaming 24 kHz mono MP3 into a PSRAM ring the session drains. One WSS
 * connection serves every sentence of a reply (a fresh turn per sentence) and
 * reconnects on failure or idle close. The session
 * decodes (minimp3) and resamples to 16 kHz; this module only delivers MP3.
 *
 * Needs an accurate clock (SNTP, via noise_device_key_time) and network reach
 * to speech.platform.bing.com. On failure the session falls back to captions.
 * Protocol reference: docs/design/tts.md (host-verified against the service).
 *
 * Microsoft rotates the handshake credentials; NVS overrides recover without a
 * firmware update (a reboot applies them). Namespace "muse_tts", string keys:
 *   edge_token  TrustedClientToken (default 6A5AA1D4EAFF4E9FB37E23D68491D6F4)
 *   edge_gec    Sec-MS-GEC-Version (default 2-143.0.3650.75)
 *   edge_ua     the HTTP User-Agent (default the compiled Edge UA)
 * An unset/empty key keeps the compiled default.
 */
#pragma once

#include "muse_tts.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Allocates the ring and starts the fetch task. Call once at startup, before
 * the provider is registered. Safe to call again (no-op after the first). */
void muse_tts_edge_init(void);

/* The provider to hand to muse_tts_set_provider (valid after init). */
const muse_tts_provider_t *muse_tts_edge_provider(void);

/* Closes the retained Edge connection (one WSS socket is kept across the
 * sentences of a reply). Non-blocking: the fetch task performs the bounded
 * teardown. Call at session end / provider stop; cancel() already closes it
 * at turn end or interruption. A turn still in flight finishes first. */
void muse_tts_edge_session_end(void);

/* Voice name for synthesis (FR-13), e.g. "zh-CN-XiaoxiaoNeural" (the default).
 * Copies the string; pass NULL to restore the default. */
void muse_tts_edge_set_voice(const char *voice);

/* The compile-time voice catalog (FR-13) the policy registry carries for
 * Settings; *n receives its length. Valid without init. */
const muse_tts_voice_t *muse_tts_edge_voices(size_t *n);

#ifdef __cplusplus
}
#endif