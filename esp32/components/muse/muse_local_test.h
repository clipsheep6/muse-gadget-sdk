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

#pragma once

#include <stdbool.h>

/*
 * Offline audio / UX test harness (CONFIG_MUSE_LOCAL_TEST, P1-T15/T16
 * implementation part). Runs the screen-on UX chain and AEC measurement with
 * no network: a mock cloud reply (muse_chat_mock_reply) plus a local stored
 * MP3 as the TTS source stand in for the cloud and Edge TTS.
 *
 * Console commands (registered through glue_console_command):
 *   aec_play <Hz>     play a test tone (Hz<=0: the built-in MP3)
 *   aec_rec <ms>      record the mic, dump level/peak
 *   aec_cal           L1 echo-path + L2 reference-delay measurement
 *   ux_mock <text>    inject a mock cloud reply through the real reply chain
 *   ux_tts_local      use the built-in MP3 as the TTS source (offline)
 *   ux_tts_off        drop the TTS provider (text-only replies)
 *   ux_state          dump display/key/feedback state
 */

/* muse_voice_request_aec / muse_local_test_aec operation codes. */
#define MUSE_LT_AEC_PLAY 0
#define MUSE_LT_AEC_REC  1
#define MUSE_LT_AEC_CAL  2

/* Registers the local TTS provider option and harness state, before the
 * session starts (the muse_glue.c product-init precedent). */
void muse_local_test_init(void);

/* Handles one console line; true if it was a harness command. */
bool muse_local_test_console(const char *line);

/* Runs an AEC bench op on the voice task (which owns the audio bus); arg is
 * the tone Hz (PLAY) or record ms (REC). Results go to the serial console. */
void muse_local_test_aec(int op, int arg);