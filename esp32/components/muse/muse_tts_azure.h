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
 * Azure AI Speech TTS provider (Mode B, FR-01, keyed). A second provider
 * behind the TTS policy, off by default (CONFIG_MUSE_TTS_AZURE). Uses the
 * official REST synthesis endpoint with the same Neural voice ids as Edge,
 * streaming 24 kHz mono MP3 into a PSRAM ring the session drains.
 *
 * Credentials: an API key + region in NVS (muse_tts_key.h), set from Phone
 * setup or the USB console (tts.key=azure:<key>, tts.region=azure:<region>).
 * Without them start() declines (captions). The key is never logged.
 *
 * Endpoint, headers and output-format name follow Azure's public docs but
 * are NOT verified against the live service (no key available yet); treat
 * this as the keyed-provider skeleton until an on-device run with a real
 * key validates it.
 */
#pragma once

#include "muse_tts.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Allocates the ring and starts the fetch task. Call once at startup, before
 * the provider is registered. Safe to call again (no-op after the first).
 * Like Edge, holds its own 128 KB PSRAM ring + fetch task while enabled. */
void muse_tts_azure_init(void);

/* The provider to register with the TTS policy (valid after init). */
const muse_tts_provider_t *muse_tts_azure_provider(void);

/* Voice name for synthesis (FR-13), e.g. "zh-CN-XiaoxiaoNeural" (the default;
 * Azure shares Edge's Neural ids). Copies; NULL restores the default. */
void muse_tts_azure_set_voice(const char *voice);

/* The compile-time voice catalog (FR-13); *n receives its length. Valid
 * without init. */
const muse_tts_voice_t *muse_tts_azure_voices(size_t *n);

#ifdef __cplusplus
}
#endif