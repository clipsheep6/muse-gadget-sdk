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
 * API credentials for keyed TTS providers (SPEC §8.1: a paid provider's API
 * key lives in NVS, never in the firmware image). One namespace holds every
 * provider's key and its region/endpoint string; the key value is never
 * logged. Keys arrive from the companion path (Phone setup / USB console:
 * tts.key=provider:key), not from on-device typing. Edge TTS is keyless and
 * never touches this store.
 *
 * NVS names cap at 15 chars, so the per-provider keys truncate the name to
 * 12 chars like the policy's nt_ consent keys: registered provider names
 * must differ within their first 12 characters.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUSE_TTS_KEY_MAX 256     /* bytes, without the NUL */
#define MUSE_TTS_REGION_MAX 64

/* Stores (or with NULL/"" clears) the provider's API key. False on a too-long
 * value or an NVS failure. The value is never logged. */
bool muse_tts_key_set(const char *provider, const char *key);
/* Copies the stored key into buf; true only when a non-empty key was read. */
bool muse_tts_key_get(const char *provider, char *buf, size_t cap);
bool muse_tts_key_present(const char *provider);

/* The provider's region/endpoint string (e.g. Azure's "eastasia"), stored and
 * cleared the same way. Not a secret, but kept beside the key. */
bool muse_tts_region_set(const char *provider, const char *region);
bool muse_tts_region_get(const char *provider, char *buf, size_t cap);
bool muse_tts_region_present(const char *provider);

#ifdef __cplusplus
}
#endif