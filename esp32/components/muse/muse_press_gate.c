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
 * Start-earcon gate adapter (muse_press_gate.h): the thin product wiring
 * between the voice loop's generic talk-press seam and the feedback engine +
 * key-role timepoints. The earcon itself (rising ~120 ms, <200 ms per B2) is
 * synthesized and played by muse_feedback_start_preroll(); its exact
 * frequencies/durations are calibration placeholders (待标定, SPEC §11.2).
 */

#include "muse_press_gate.h"

#include "muse_feedback.h"
#include "muse_key_roles.h"
#include "muse_voice.h"

/* The press's listening ring just lit (voice task): the ready feedback, which
 * is not the mic opening. */
static void ready_feedback(void)
{
    muse_key_roles_note_timepoint(MUSE_KEY_TP_READY_FEEDBACK);
}

/* Hold confirmed, turn can record, mic not open yet: play the start earcon to
 * completion. False (Silent / earcon volume 0) means no sound played, so no
 * earcon-end timepoint is recorded — the mic opens at once and first_sample
 * still marks it. */
static bool preroll(void)
{
    if (!muse_feedback_start_preroll()) {
        return false;
    }
    muse_key_roles_note_timepoint(MUSE_KEY_TP_EARCON_END);
    return true;
}

/* The turn's first live uplink sample (voice task): the mic is open. */
static void first_sample(void)
{
    muse_key_roles_note_timepoint(MUSE_KEY_TP_FIRST_SAMPLE);
}

static const muse_voice_press_gate_t s_gate = {
    .ready_feedback = ready_feedback,
    .preroll = preroll,
    .first_sample = first_sample,
};

void muse_press_gate_init(void)
{
    muse_voice_set_press_gate(&s_gate);
}