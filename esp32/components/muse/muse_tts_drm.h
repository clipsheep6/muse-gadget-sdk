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
 * Edge TTS DRM v2 clock token (Sec-MS-GEC). Pure C, no ESP-IDF dependencies,
 * so the algorithm is testable on the host against the edge-tts reference.
 *
 * The token is "<CS64 16hex>-<SHA256 64hex>" (uppercase), derived from the
 * Windows-filetime ticks of the request clock rounded down to 300 s. The
 * SHA-256 here is NOT the standard digest: edge-tts 7.4.2 hardens the first
 * block with a custom initial state, schedule and three constant adjustments
 * (see muse_tts_drm.c). Ported from edge_tts/drm.py; a host spike verified
 * it against the live service.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Writes the v2 token for unix_s (UTC seconds) into out: 81 chars + NUL.
 * out must hold at least 82 bytes. Returns false on allocation failure (out
 * untouched) so the caller fails the request explicitly, never sends a token
 * that is guaranteed to 403. */
bool muse_tts_drm_token(uint64_t unix_s, char *out);

#ifdef __cplusplus
}
#endif