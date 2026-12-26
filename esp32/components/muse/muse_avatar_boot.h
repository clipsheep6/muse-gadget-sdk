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

/*
 * The boot avatar hold (muse_ui.c's frame tick): the first avatar frame the
 * panel presents must be the selected source's own content. With the personal
 * source selected, the cached still / clip loads asynchronously; presenting
 * the built-in potato fallback first flashes a different avatar before the
 * personal one settles. While the hold is on the canvas stays hidden (the
 * panel's frame buffers are cleared black at init); it lifts the moment
 * personal content is published, or when the grace runs out and the fallback
 * becomes the settled picture (offline boot with no cache). The built-in
 * source never holds: its still and its clip are the same character.
 * Pure decision, no LVGL: host-tested by tests/test_muse_avatar_boot.py.
 */

#include <stdbool.h>
#include <stdint.h>

#define MUSE_AVATAR_BOOT_GRACE_MS 3000

static inline bool muse_avatar_boot_hold(bool personal_source, bool have_personal,
                                         int64_t elapsed_ms)
{
    return personal_source && !have_personal &&
           elapsed_ms >= 0 && elapsed_ms < MUSE_AVATAR_BOOT_GRACE_MS;
}