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
 * The baseline settings palette (muse_settings_ui.c). Product builds
 * (CONFIG_MUSE_SETTINGS_PRODUCT) render the baseline pages under the product
 * theme: the product settings overlay owns the groups, and its Network group
 * delegates the Wi-Fi scan/join/forget page to the baseline
 * (muse_ui_goto("settings/wifi")); that page must not flash the upstream
 * blue-purple. Values mirror muse_ui_scale.h (the product's one palette);
 * tests/test_muse_settings_palette.py pins the match. Upstream builds keep
 * the baseline colors. Type already matches: both use Montserrat 16/20/28.
 */

#if CONFIG_MUSE_SETTINGS_PRODUCT
#define COLOR_TEXT          0xF6F8FA   /* MUSE_UI_COL_TEXT */
#define COLOR_DIM           0xB5C1CD   /* MUSE_UI_COL_DIM */
#define COLOR_CARD          0x191F27   /* MUSE_UI_COL_CARD */
#define COLOR_CARD_PRESSED  0x283542   /* MUSE_UI_COL_PRESSED */
#define COLOR_ACCENT        0x78E8CE   /* MUSE_UI_COL_ACCENT */
#define COLOR_OK            0x78E8CE   /* connected reads as the accent */
#define COLOR_WARN          0xFFCC72   /* the product's amber (Display group) */
#define COLOR_DANGER        0xFF9D99   /* MUSE_UI_COL_DANGER */
#define COLOR_SWITCH_TRACK  0x53616E   /* MUSE_UI_COL_TRACK */
#define COLOR_SLIDER_TRACK  0x53616E   /* MUSE_UI_COL_TRACK */
#else
#define COLOR_TEXT          0xf2efff
#define COLOR_DIM           0x8b84a8
#define COLOR_CARD          0x1a1530
#define COLOR_CARD_PRESSED  0x2e2552
#define COLOR_ACCENT        0xa77dff
#define COLOR_OK            0x6ff0bf
#define COLOR_WARN          0xffb45c
#define COLOR_DANGER        0xff5c5c
#define COLOR_SWITCH_TRACK  0x3a3358
#define COLOR_SLIDER_TRACK  0x2a2345
#endif