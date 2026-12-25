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

#include "lvgl.h"

#include "muse_lang.h"

/*
 * The one type scale and palette every Muse surface shares
 * (wiki/sources/ui-holistic-design-review-2026-12-22.md): 16 px for captions,
 * status and auxiliary text, 20 px for body, buttons, values and replies,
 * 28 px for titles and key numbers. Montserrat only; Chinese falls back on
 * the same-size Noto Sans SC subsets through muse_lang_montserrat().
 */

#define MUSE_UI_FONT_AUX   (&lv_font_montserrat_16)
#define MUSE_UI_FONT_BODY  (&lv_font_montserrat_20)
#define MUSE_UI_FONT_TITLE (&lv_font_montserrat_28)

/* A scale font with the UI language's letters (zh) to fall back on. */
static inline const lv_font_t *muse_ui_font(const lv_font_t *scale_font)
{
    return muse_lang_montserrat(scale_font);
}

/* Pure black background, deep-graphite cards, mint-green accent; colored
 * line icons per settings group live in muse_settings_product.c. */
#define MUSE_UI_COL_BG        0x000000   /* screen background */
#define MUSE_UI_COL_CARD      0x191F27   /* rows / cards */
#define MUSE_UI_COL_PRESSED   0x283542   /* a card under the finger */
#define MUSE_UI_COL_SELECTED  0x123F39   /* a checked choice's background */
#define MUSE_UI_COL_TEXT      0xF6F8FA   /* primary text */
#define MUSE_UI_COL_DIM       0xB5C1CD   /* values, chevrons, auxiliary text */
#define MUSE_UI_COL_DISABLED  0x8995A3   /* disabled rows */
#define MUSE_UI_COL_ACCENT    0x78E8CE   /* actions, selection, progress */
#define MUSE_UI_COL_ON_ACCENT 0x072720   /* text on a solid accent fill */
#define MUSE_UI_COL_TRACK     0x53616E   /* slider / switch track */
#define MUSE_UI_COL_TRACK_BG  0x34404B   /* scroll-position indicator track */
#define MUSE_UI_COL_DANGER    0xFF9D99   /* destructive text */
#define MUSE_UI_COL_DANGER_BG 0x351C22   /* destructive background */