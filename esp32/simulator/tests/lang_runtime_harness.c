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

/* The runtime English/Chinese switch (muse_lang.c): the explicit preference
 * wins over the locale Auto follows, an untranslated key falls back to
 * English, and the Montserrat sizes carry the zh subset fallback so a
 * Chinese label's glyphs resolve at 16/20/28 px. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "lvgl.h"
#include "muse_lang.h"

/* The simulator's strlcpy stand-in (compat/string.h), as the other harnesses. */
size_t muse_sim_strlcpy(char *dst, const char *src, size_t cap)
{
    size_t len = strlen(src);
    if (cap) {
        size_t n = len < cap ? len : cap - 1;
        memcpy(dst, src, n);
        dst[n] = '\0';
    }
    return len;
}

int main(void)
{
    lv_init();

    /* Default Auto with no locale: English. */
    assert(muse_lang_pref() == MUSE_LANG_AUTO);
    assert(!muse_lang_is_zh());
    assert(!strcmp(muse_lang_menu("Settings"), "Settings"));
    assert(!strcmp(muse_lang_status("READY"), "READY"));

    /* Auto follows a zh locale (any region), not other languages. */
    muse_lang_set_locale("zh-CN");
    assert(muse_lang_is_zh());
    assert(!strcmp(muse_lang_menu("Settings"), "设置"));
    assert(!strcmp(muse_lang_status("READY"), "就绪"));
    assert(!strcmp(muse_lang_menu("Privacy"), "隐私"));
    assert(!strcmp(muse_lang_message("Hold to talk"), "按住说话"));
    muse_lang_set_locale("zh-TW");   /* traditional regions use the简体 resources */
    assert(muse_lang_is_zh());
    muse_lang_set_locale("en-US");
    assert(!muse_lang_is_zh());
    muse_lang_set_locale("pt-BR");
    assert(!muse_lang_is_zh());
    muse_lang_set_locale(NULL);
    assert(!muse_lang_is_zh());

    /* An explicit pick overrides the locale both ways. */
    muse_lang_set_locale("zh-CN");
    muse_lang_set(MUSE_LANG_EN);
    assert(!muse_lang_is_zh());
    assert(!strcmp(muse_lang_menu("Settings"), "Settings"));
    muse_lang_set(MUSE_LANG_ZH);
    muse_lang_set_locale("en-US");
    assert(muse_lang_is_zh());
    assert(!strcmp(muse_lang_menu("Settings"), "设置"));
    assert(muse_lang_pref() == MUSE_LANG_ZH);

    /* A key the tables don't know stays English; conversions survive. */
    assert(!strcmp(muse_lang_menu("No such string"), "No such string"));
    assert(strstr(muse_lang_message("Charging %d%%"), "%d%%"));
    assert(!strcmp(muse_lang_status("Battery %d%%"), "电量 %d%%"));

    /* Back to Auto for the font checks (the fallback is attached either way). */
    muse_lang_set(MUSE_LANG_AUTO);
    muse_lang_set_locale(NULL);

    /* The three UI sizes resolve a fixed-UI hanzi through the zh subsets. */
    const lv_font_t *sizes[3] = {
        &lv_font_montserrat_16, &lv_font_montserrat_20, &lv_font_montserrat_28,
    };
    for (int i = 0; i < 3; i++) {
        const lv_font_t *f = muse_lang_montserrat(sizes[i]);
        assert(f != sizes[i]);           /* a copy with the zh fallback */
        assert(f->fallback);
        lv_font_glyph_dsc_t dsc;
        assert(lv_font_get_glyph_dsc(f, &dsc, 0x8BBE, 0));   /* 设 */
        assert(lv_font_get_glyph_dsc(f, &dsc, 'A', 0));      /* ASCII stays Montserrat */
    }
    /* A title character the 28 px subset lacks resolves through the 20 px one. */
    const lv_font_t *f28 = muse_lang_montserrat(&lv_font_montserrat_28);
    lv_font_glyph_dsc_t dsc;
    assert(lv_font_get_glyph_dsc(f28, &dsc, 0x9690, 0));   /* 隐 (in 隐私, a title) */
    assert(lv_font_get_glyph_dsc(f28, &dsc, 0x6309, 0));   /* 按 (body only) */

    printf("muse_lang runtime CN/EN switch ok\n");
    return 0;
}