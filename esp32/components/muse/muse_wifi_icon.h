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
#include <stdint.h>

#include "lvgl.h"

#include "muse_ui_scale.h"
#include "muse_wifi.h"

/* The product status bar's Wi-Fi state -> glyph / color / slash mapping
 * (status-bar-persistent-elements-2026-12-23): connected is the accent Wi-Fi
 * glyph, joining/failed amber, and offline/unprovisioned the dim glyph under
 * a diagonal slash (no Wi-Fi-off glyph exists in the symbol font). Pure so a
 * host test can assert it. */
typedef struct {
    const char *glyph;
    uint32_t color;
    bool slash;
} muse_wifi_icon_t;

static inline muse_wifi_icon_t muse_wifi_icon_style(muse_wifi_state_t state)
{
    if (state == MUSE_WIFI_CONNECTED) {
        return (muse_wifi_icon_t){ LV_SYMBOL_WIFI, MUSE_UI_COL_ACCENT, false };
    }
    if (state == MUSE_WIFI_CONNECTING || state == MUSE_WIFI_FAILED) {
        return (muse_wifi_icon_t){ LV_SYMBOL_WIFI, 0xFFCC72, false };
    }
    return (muse_wifi_icon_t){ LV_SYMBOL_WIFI, MUSE_UI_COL_DISABLED, true };
}