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

/* The deep-sleep tier's timing (muse_deepsleep.h): a continuous-rest window. */

#include "muse_deepsleep.h"

bool muse_deepsleep_due(muse_deepsleep_t *d, bool resting, int64_t now_us, int after_s)
{
    if (!resting || after_s <= 0) {
        d->since_us = -1;
        return false;
    }
    if (d->since_us < 0) {
        d->since_us = now_us;   /* the window starts at the first resting sample */
        return false;
    }
    if (now_us - d->since_us < (int64_t)after_s * 1000000) {
        return false;
    }
    d->since_us = -1;   /* one fire per window: a refused sleep waits a full one again */
    return true;
}