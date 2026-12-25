# Copyright (c) 2026 butter
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
# SPDX-License-Identifier: Apache-2.0
"""The standby caption's single-line scale-to-fit seam (update_status, upstream
#494): paged lines joined (the space the pager consumed put back, CJK joins
space-free), measured, and shrunk to the width one line survives on the panel
instead of wrapping off its bottom chord — down to a readable floor, past
which the label ellipsizes rather than shrinking to sub-pixel glyphs."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_sanitizers import sanitizer_flags  # noqa: E402

UI = Path(__file__).resolve().parents[1] / "components/muse/muse_ui.c"

FAKES = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
typedef struct { int x, y; } lv_point_t;
typedef struct lv_obj_t { int dummy; } lv_obj_t;
typedef struct { int dummy; } lv_font_t;
#define CAPTION_W 256
#define CAPTION_FIT_W 160
#define CAPTION_FIT_SCALE_MIN 128
#define CAPTION_LINE_SPACE 2
#define MUSE_CAPTION_MAX 400
#define MUSE_CAPTION_BSS
#define LV_COORD_MAX 32767
#define LV_TEXT_FLAG_NONE 0
typedef enum { MUSE_TEXT_NOT_CJK, MUSE_TEXT_CJK, MUSE_TEXT_CJK_CLOSE } muse_text_cjk_t;
static muse_text_cjk_t muse_text_cjk(const char *s) {
    return (unsigned char)s[0] >= 0xE0 ? MUSE_TEXT_CJK : MUSE_TEXT_NOT_CJK;
}
static lv_obj_t caption_obj, *s_caption_lbl = &caption_obj, *lbl = &caption_obj;
static int s_caption_fit_w = 256;
static bool s_long, s_small;
static struct { bool round; } board, *muse_board = &board;
static int g_measured_x, g_width, g_scale_x, g_scale_y, g_pivot_x, g_pivot_y;
static char g_measured_text[MUSE_CAPTION_MAX];
static const lv_font_t *lv_obj_get_style_text_font(lv_obj_t *o, int part) {
    assert(o == s_caption_lbl && part == 0); return NULL;
}
static void lv_text_get_size(lv_point_t *sz, const char *text, const lv_font_t *font,
                             int letter_space, int line_space, int max_w, int flags) {
    assert(!font && letter_space == 0 && line_space == CAPTION_LINE_SPACE
           && max_w == LV_COORD_MAX && flags == LV_TEXT_FLAG_NONE);
    snprintf(g_measured_text, sizeof(g_measured_text), "%s", text);
    sz->x = g_measured_x; sz->y = 16;
}
static void lv_obj_set_width(lv_obj_t *o, int w) { assert(o == s_caption_lbl); g_width = w; }
static int lv_obj_get_width(lv_obj_t *o) { assert(o == s_caption_lbl); return g_width; }
static int lv_obj_get_height(lv_obj_t *o) { assert(o == s_caption_lbl); return 34; }
static void lv_obj_set_style_transform_scale_x(lv_obj_t *o, int v, int part) {
    assert(o == s_caption_lbl && part == 0); g_scale_x = v;
}
static void lv_obj_set_style_transform_scale_y(lv_obj_t *o, int v, int part) {
    assert(o == s_caption_lbl && part == 0); g_scale_y = v;
}
static void lv_obj_set_style_transform_pivot_x(lv_obj_t *o, int v, int part) {
    assert(o == s_caption_lbl && part == 0); g_pivot_x = v;
}
static void lv_obj_set_style_transform_pivot_y(lv_obj_t *o, int v, int part) {
    assert(o == s_caption_lbl && part == 0); g_pivot_y = v;
}
'''

CASES = r'''
int main(void) {
    /* A paged caption wider than the line: joined (the pager's consumed space
     * put back), then shrunk to the design width (the 216 rounded square keeps
     * its 256 px caption box). */
    g_measured_x = 400;
    const char *shown = fit("page one\npage two");
    assert(strcmp(shown, "page one page two") == 0);
    assert(strcmp(g_measured_text, "page one page two") == 0);   /* measured joined, not paged */
    assert(g_width == 402 && g_scale_x == 256 * 256 / 400 && g_scale_y == g_scale_x);
    assert(g_pivot_x == g_width / 2 && g_pivot_y == 34 / 2);
    /* An explicit newline joins with a space too; CJK joins stay space-free. */
    g_measured_x = 100;
    shown = fit("hello\nworld");
    assert(strcmp(shown, "hello world") == 0);
    shown = fit("\xe4\xbd\xa0\xe5\xa5\xbd\n\xe4\xb8\x96\xe7\x95\x8c");   /* 你好 / 世界 */
    assert(strcmp(shown, "\xe4\xbd\xa0\xe5\xa5\xbd\xe4\xb8\x96\xe7\x95\x8c") == 0);
    /* A short caption keeps the native size and the design width. */
    g_measured_x = 100;
    shown = fit("Ready");
    assert(strcmp(shown, "Ready") == 0 && g_width == 256 && g_scale_x == 256 && g_scale_y == 256);
    /* A round panel's bottom row survives CAPTION_FIT_W; past the readable
     * floor the scale holds and the label width ellipsizes the overflow. */
    board.round = true;
    g_measured_x = 400;
    fit("page one\npage two");
    assert(g_scale_x == CAPTION_FIT_SCALE_MIN && g_width == 160 * 256 / CAPTION_FIT_SCALE_MIN + 2);
    /* A rim board's narrower design width still wins when it is smaller. */
    s_caption_fit_w = 128;
    fit("page one\npage two");
    assert(g_scale_x == CAPTION_FIT_SCALE_MIN && g_width == 128 * 256 / CAPTION_FIT_SCALE_MIN + 2);
    /* A long caption (the 1600-byte recovery prompts) holds the floor instead
     * of shrinking to sub-pixel glyphs. */
    s_caption_fit_w = 256; board.round = false;
    g_measured_x = 4000;
    fit("page one\npage two");
    assert(g_scale_x == CAPTION_FIT_SCALE_MIN && g_scale_y == CAPTION_FIT_SCALE_MIN
           && g_width == 256 * 256 / CAPTION_FIT_SCALE_MIN + 2);
    /* An empty caption resets the transform for the next one. */
    s_caption_fit_w = 256; board.round = false;
    g_measured_x = 0;
    shown = fit("");
    assert(shown[0] == '\0' && g_width == 256 && g_scale_x == 256 && g_scale_y == 256);
    /* The long layout and the compact band keep their own paging. */
    s_long = true; g_measured_x = 400; g_scale_x = -1;
    shown = fit("page one\npage two");
    assert(g_scale_x == -1 && strchr(shown, '\n'));
    s_long = false; s_small = true;
    shown = fit("page one\npage two");
    assert(g_scale_x == -1 && strchr(shown, '\n'));
    return 0;
}
'''


class CaptionFit(unittest.TestCase):
    def test_standby_caption_joins_and_scales_to_one_line(self):
        ui = UI.read_text()
        start = ui.index("if (lbl == s_caption_lbl && s_caption_fit_w > 0 && !s_long && !s_small) {")
        end = ui.index("shown = fit_text;", start)
        block = ui[start:ui.index("}", end) + 1]
        # The join buffer stays out of internal RAM (the caption-sized statics' rule).
        self.assertIn("MUSE_CAPTION_BSS static char joined[MUSE_CAPTION_MAX];", block)
        wrapper = ("static const char *fit(const char *shown_in) {\n"
                   "    const char *shown = shown_in;\n" + block + "\n    return shown;\n}\n")
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "fit.c"
            binary = Path(tmp) / "fit"
            source.write_text(FAKES + wrapper + CASES)
            subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11",
                            "-Wall", "-Wextra", "-Werror", *sanitizer_flags(),
                            str(source), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()