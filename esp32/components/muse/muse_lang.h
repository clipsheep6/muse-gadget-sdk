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

#include "sdkconfig.h"
#if !CONFIG_MUSE_UI_FREEINK
#include "lvgl.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The screen's own text, English or Chinese, picked at runtime (the Language
 * row in System settings). The code says it in English, and the serial
 * console and the tools that read it keep that; only what's drawn is
 * translated, by these lookups (tables in muse_lang.c). Each returns its
 * translation of `en`, a format string's included, or `en` itself when it
 * has none. Muse's replies and TTS stay in whatever language you speak.
 */

/* The Language preference. Auto follows the account/phone locale once the
 * product protocol provides one (muse_lang_set_locale); until then, English. */
typedef enum {
    MUSE_LANG_AUTO = 0,
    MUSE_LANG_EN = 1,
    MUSE_LANG_ZH = 2,
} muse_lang_t;

/* Set the explicit preference (the settings page persists it and calls this
 * on the LVGL task; pages rebuild their labels after). Any task. */
void muse_lang_set(muse_lang_t lang);

/* The stored preference (what the Language row shows). */
muse_lang_t muse_lang_pref(void);

/* The account/phone locale for Auto ("zh-CN", "en-US", ...): only the zh and
 * en subtags match; anything else keeps English. NULL clears it. Any task. */
void muse_lang_set_locale(const char *locale);

/* True when the lookups below translate to Chinese right now. */
bool muse_lang_is_zh(void);

/* The state label's short names ("READY") and the power label's. */
const char *muse_lang_status(const char *en);

/* Captions ("CAN'T REACH MUSE"). */
const char *muse_lang_message(const char *en);

/* The button menu, the pairing card and the settings pages ("Volume"). */
const char *muse_lang_menu(const char *en);

/* True if `text` has accented letters and all of them are ones the screen
 * language's fonts draw, so it can be shown as it is rather than folded to
 * ASCII (muse_text_showable). Always false: the CN/EN UI has no accented
 * letters of its own (accented captions use CONFIG_MUSE_LATIN_FONT). */
bool muse_lang_showable(const char *text);

#if !CONFIG_MUSE_UI_FREEINK   /* the LVGL UI's fonts; e-paper draws English only */
/* A Montserrat font with the UI language's letters to fall back on, or
 * `font` itself. With CONFIG_MUSE_UI_LANG_ZH the 16/20/28 px fonts fall back
 * on the fixed-UI Noto Sans SC subsets (and the full 16 px CJK font when
 * MUSE_CJK_FONT builds it), so Chinese labels draw at any size. */
const lv_font_t *muse_lang_montserrat(const lv_font_t *font);

/* A label's font for its text: `plain`, or a 16 px font that draws the
 * text's CJK (CONFIG_MUSE_CJK_FONT / CONFIG_MUSE_UI_LANG_ZH) or accented
 * letters (CONFIG_MUSE_LATIN_FONT). */
const lv_font_t *muse_lang_label_font(const char *text, const lv_font_t *plain);
#endif

#ifdef __cplusplus
}
#endif