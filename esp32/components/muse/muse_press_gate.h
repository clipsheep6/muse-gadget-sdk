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

/*
 * Start-earcon gate (P1-T6, FR-02 / SPEC §4.1, §5.2): wires the voice loop's
 * talk-press seam (muse_voice.h) to the feedback engine's synchronous start
 * earcon (muse_feedback_start_preroll) and the G5 timepoints
 * (muse_key_roles_note_timepoint). The mic opens only after the earcon
 * finishes; the ready light is not the mic opening. Built when
 * CONFIG_MUSE_FEEDBACK && CONFIG_MUSE_KEY_ROLES. Call once at startup before
 * muse_app_run (the muse_glue.c precedent).
 */
void muse_press_gate_init(void);