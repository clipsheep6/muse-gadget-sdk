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

#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * The deep-sleep tier's timing decision, pure C (no IDF), run on the host by
 * tests/test_muse_deepsleep.py. The input task feeds one sample per loop:
 * resting says the gadget is in its low-power rest (display paused, Wi-Fi
 * napping, on real battery, nothing that must stay reachable), now_us is
 * esp_timer_get_time(). After after_s seconds of CONTINUOUS rest the decision
 * fires once; any break (a wake, a key, USB, a turn) starts the window over.
 * A fire also starts the window over, so a deep sleep that failed to start
 * retries only after another full window, never in a tight loop.
 *
 * Small static state only: no task, no heap. after_s <= 0 disables the tier.
 */

typedef struct {
    int64_t since_us;   /* the continuous-rest window's start (-1: none) */
} muse_deepsleep_t;

/* Initializer: no window yet. */
#define MUSE_DEEPSLEEP_INIT { .since_us = -1 }

/* Returns true exactly once when the rest has lasted after_s seconds. */
bool muse_deepsleep_due(muse_deepsleep_t *d, bool resting, int64_t now_us, int after_s);