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

/*
 * Edge TTS streaming provider (Mode B, FR-01). Implements muse_tts_provider_t
 * over the free Edge read-aloud WSS endpoint: DRM v2 clock token, SSML request,
 * streaming 24 kHz mono MP3 into a PSRAM ring the session drains. The session
 * decodes (minimp3) and resamples to 16 kHz; this module only delivers MP3.
 *
 * Needs an accurate clock (SNTP, via noise_device_key_time) and network reach
 * to speech.platform.bing.com. On failure the session falls back to captions.
 * Protocol reference: wiki/sources/p1-t1-edge-tts-spike.md (host-verified).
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

/* Voice name for synthesis (FR-13), e.g. "zh-CN-XiaoxiaoNeural" (the default).
 * Copies the string; pass NULL to restore the default. */
void muse_tts_edge_set_voice(const char *voice);

/* The compile-time voice catalog (FR-13) the policy registry carries for
 * Settings; *n receives its length. Valid without init. */
const muse_tts_voice_t *muse_tts_edge_voices(size_t *n);

#ifdef __cplusplus
}
#endif