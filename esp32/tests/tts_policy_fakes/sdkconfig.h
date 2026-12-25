/* Copyright (c) Meta Platforms, Inc. and affiliates.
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

/* Host build of muse_tts_policy.c: the test picks the realtime-call build
 * (-DMUSE_TEST_REALTIME=1/0), as the board's sdkconfig would. */
#pragma once

#ifndef MUSE_TEST_REALTIME
#define MUSE_TEST_REALTIME 1
#endif
#define CONFIG_MUSE_REALTIME_VOICE MUSE_TEST_REALTIME
#define CONFIG_MUSE_TTS_EDGE 1   /* the harness tests the built-in Edge registration */