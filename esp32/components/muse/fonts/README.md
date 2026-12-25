<!--
Copyright (c) Meta Platforms, Inc. and affiliates.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# Fonts

`muse_font_cjk_16.c` is the CJK fallback for the caption font, built in only
with `CONFIG_MUSE_CJK_FONT`. It holds GNU Unifont 16.0.04's 16x16 bitmaps,
the same cell as unscii-16, for CJK punctuation, kana, every CJK Unified
Ideograph (U+4E00 to U+9FFF), fullwidth forms, Hangul jamo (U+1100 to
U+11FF), Hangul compatibility jamo (U+3130 to U+318F) and Hangul syllables
(U+AC00 to U+D7AF): about 1.2 MB of read-only font data, 33,024 glyphs.
`tools/muse/gen_cjk_font.sh` regenerates it.

`muse_font_latin_16.c` is the caption font for accented Latin letters, built
in only with `CONFIG_MUSE_LATIN_FONT`: GNU Unifont 16.0.04's 8x16 bitmaps for
ASCII, Latin-1's letters, Latin Extended-A, the horned O and U, and the
Vietnamese letters U+1EA0 to U+1EF9, about 10 KB of flash. A caption with
accented letters in it is drawn wholly in it. The same script regenerates it.

`muse_font_zh_16.c`, `_20.c` and `_28.c` are the fixed UI's Chinese, built in
only with `CONFIG_MUSE_UI_LANG_ZH`: Noto Sans SC Medium at the three UI sizes
(`muse_ui_scale.h`), 4 bpp, holding only the characters the zh tables in
`muse_lang.c` use; the 28 px font holds just the settings group names' and
page titles' characters. About 39 KB, 58 KB and 12 KB of flash. The 16 px
subset ships only without `CONFIG_MUSE_CJK_FONT`, whose 16 px CJK font
covers that size. `muse_lang_montserrat()` chains each Montserrat size
through its subset (28 px also through the 20 px one) to the CJK font,
so a character outside the subsets draws smaller rather than as a box.
`tools/muse/gen_zh_ui_fonts.sh` regenerates them from the same pinned Noto
Sans SC Medium as the CJK font.

`type/muse_font_<role>_<S>.c` are the home, Settings and passcode screens'
type at four panel sizes S (368, 412, 466 and 480 px), nine roles each, 4 bpp:
Montserrat Medium from that same file, and Montserrat SemiBold for the titles.
The time has its digits, `:` and `-`, the passcode keypad's digits only the
digits, the titles printable ASCII and the ellipsis, the other roles printable
ASCII plus the degree sign, middle dot, em dash, right single quote and
ellipsis. `tools/muse/gen_ui_assets.py --fonts` regenerates them. A board
builds only its own set, with `CONFIG_MUSE_UI_PANEL_TYPE` (off by default; on
in the overlays of the Waveshare C6 1.8, StopWatch and ESP-Mosaico and the
SenseCAP Watcher's gadget profile). A set takes about 105 KB of flash at
368 px, 107 KB at 412, 120 KB at 466 and 134 KB at 480. Other boards draw the
home's time in LVGL's Montserrat 28, from the sizes `devices/sdkconfig.muse`
builds in; a board's own overlay may turn on `CONFIG_LV_FONT_MONTSERRAT_48`
for a larger time, about 94 KB of flash (the apps overlay does).

Montserrat is by Julieta Ulanovsky and the Montserrat Project Authors, under
the SIL Open Font License, version 1.1. `LICENSE-montserrat.txt` is its license
as the lvgl component ships it with that `Montserrat-Medium.ttf`.

GNU Unifont is by Roman Czyborra, Paul Hardy and contributors
(https://unifoundry.com/unifont/). Its compiled fonts are licensed under the
SIL Open Font License, version 1.1 (https://openfontlicense.org), and under
the GNU GPL version 2 or later with the GNU font embedding exception. This
file and `muse_font_latin_16.c` are conversions of unaltered subsets of the
font; each carries Unifont's copyright notice, and `LICENSE-unifont.txt` has
the release's license terms in full.

`muse_font_cjk_noto_16.c` is the anti-aliased alternative, built in instead
with `CONFIG_MUSE_CJK_FONT_NOTO`: Noto Sans SC Medium at 16 px, 4 bpp, in the
same cell, for CJK punctuation, kana, the fullwidth forms and the 3500
level-1 hanzi of the 《通用规范汉字表》 (2013) unioned with the fixed zh UI's
characters. The level-1 list is vendored as `hanzi_level1_3500.txt` (source
commit and SHA-256 pins in the script header); it covers about 99.5% of
modern Chinese text, and rarer hanzi draw LVGL's placeholder box
(`LV_USE_FONT_PLACEHOLDER`). It has no Hangul, so Korean shows as boxes with
it. `tools/muse/gen_cjk_noto_font.sh` regenerates it from Noto Sans SC Medium
2.004 at a fixed noto-cjk commit, and stops if the download's SHA-256 is not
the one it names.

`muse_font_cjk_noto_tc_16.c` is its Traditional Chinese counterpart, built in
instead of Unifont with `CONFIG_MUSE_CJK_FONT_NOTO_TC`: Noto Sans TC Medium at
16 px, 4 bpp, for CJK punctuation, kana, bopomofo, the 5401 frequently used
hanzi of Big5 (2073 of which GB2312, and so the font above, lacks) and the
fullwidth forms, about 770 KB of flash. It has no Hangul, and most
Simplified-only hanzi show as boxes with it.
`tools/muse/gen_cjk_noto_tc_font.sh` regenerates it from Noto Sans TC Medium
2.004 at the same noto-cjk commit, and stops if the download's SHA-256 is not
the one it names.

`muse_font_cjk_24.c` is the ESP-Mosaico's 24 px Korean caption font, built
in instead of Unifont with `CONFIG_MUSE_CJK_FONT_24` (which needs
`CONFIG_MUSE_CJK_FONT`, excludes `CONFIG_MUSE_CJK_FONT_NOTO` and is offered
only on that board, whose layout is sized for it): Noto Sans KR Medium 2.004
at 24 px, 2 bpp. It
is the caption font itself rather than a fallback, so ASCII, digits and
punctuation are 24 px too: ASCII, Latin-1 punctuation, common and CJK
punctuation, kana, fullwidth forms, Hangul jamo, Hangul compatibility jamo
and every assigned Hangul syllable (U+AC00 to U+D7A3). It has no CJK Unified
Ideographs. Its glyphs are left as lv_font_conv draws them, with the line box
set to 28 px (base line 6 px) for 24 px captions; the two vertical kana
repeat marks U+3031 and U+3032 are left out, as their 46 px glyph boxes would
make the line box much taller. About 1.5 MB of flash.
`tools/muse/gen_cjk_korean_font.sh` regenerates it from the pinned Noto Sans
KR Medium at the same noto-cjk commit, stops if the download's SHA-256 or
lv_font_conv's line metrics change, and leaves the font as it was on failure.

Noto Sans SC, Noto Sans TC and Noto Sans KR are by Adobe and Google
(https://github.com/notofonts/noto-cjk), licensed under the SIL Open Font
License, version 1.1. The three Noto files here are conversions of unaltered
subsets of those fonts; they carry Adobe's copyright notice, and
`LICENSE-noto-cjk.txt` has the license in full, as noto-cjk gives them.
(`licenses/LICENSE-noto-sans-sc.txt`, for the OLIGHKER's
`epd420_cjk.bin`, is Google Fonts' packaging of the same family, from another
source font.)

`muse_font_emoji_16.c` is the caption font's colour emoji, built in only with
`CONFIG_MUSE_EMOJI`: 190 of the emoji most common in chat replies, as 16x16
RGB565A8 images, the height of unscii-16 and two of its cells wide, about
150 KB of flash. `muse_font_emoji_16` is an LVGL font whose glyphs are those
images. The caption font falls back to it last, and `muse_text.c` keeps in
captions only the emoji in `muse_emoji.h`, its list, so the others still go
rather than show as boxes. To change the set, edit `EMOJI` in
`tools/muse/gen_emoji_font.py` and run it with Pillow installed:
`python3 tools/muse/gen_emoji_font.py`. It downloads the pinned Twemoji
release, checks its SHA-256 and writes both files; pass a checkout of the
release instead to work offline.

The emoji are Twemoji v16.0.1's 72x72 graphics (https://github.com/jdecked/twemoji),
copyright Twitter, Inc and other contributors, and Jason Sofonia, Justine De
Caires and other contributors, licensed under CC-BY 4.0
(https://creativecommons.org/licenses/by/4.0/; the full text is in
`LICENSE-twemoji.txt`). They are changed: scaled to 16x16 and converted to
RGB565A8.
`muse_font_ellipsis_20.c` and `muse_font_ellipsis_28.c` hold one glyph, the
ellipsis (U+2026), as fallbacks for LVGL's `lv_font_montserrat_20` and `_28`,
which stop at ASCII and their symbols: the Live call's "Calling…" and
"Waiting for phone…" (`muse_call.c`). They're converted from
the `Montserrat-Medium.ttf` LVGL ships for its own Montserrat builds, with the
same options; `tools/muse/gen_ellipsis_font.sh` regenerates them. Montserrat
is by Julieta Ulanovsky and contributors, under the SIL Open Font License,
version 1.1, as LVGL's built-in Montserrat fonts are.
