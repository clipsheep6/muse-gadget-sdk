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
"""The product realtime-call heard layout (muse_ui.c, build_answer): the
shrunk avatar over a three-line rolling tail. 480: 256 px avatar + 3x20 px
lines, 392 px wide; 360 round: 160 px + 3x16 px, 244 px wide inside the round
safe area. The caption top keeps the upstream art_bottom + 6 anti-occlusion
guard. Extracts the product geometry block and runs it on host fakes."""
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
#include <math.h>
#include <stdio.h>
typedef struct { int dummy; } lv_font_t;
typedef enum { LV_TEXT_ALIGN_CENTER } lv_text_align_t;
#define CAPTION_LINE_SPACE 2
#define ART_BLANK_ROWS 3
#define MUSE_PX_W 64
#define MUSE_UI_FONT_BODY ((const lv_font_t *)1)
#define ANSWER_HEARD 0
typedef struct {
    const lv_font_t *font;
    int scale, px, y, cols, lines, w, h, top, pitch;
    lv_text_align_t align;
    bool own_font;
} answer_layout_t;
static answer_layout_t s_answers[1];
static int s_w, s_h;
static struct { bool round; } board, *muse_board = &board;
static const lv_font_t *caption_font(void) { return (const lv_font_t *)2; }
static const lv_font_t *muse_ui_font(const lv_font_t *f) { return f; }
static int lv_font_get_glyph_width(const lv_font_t *f, int a, int b) {
    (void)f; (void)a; (void)b; return 16;   /* a 16 px cell */
}
static int muse_mic_ring_width(int w, int h) { (void)h; return w >= 480 ? 11 : 8; }
static void set_reply_box(answer_layout_t *l, int cols, int lines, int top, int cw, int pitch) {
    l->cols = cols; l->lines = lines; l->w = cols * cw;
    l->h = lines * pitch - CAPTION_LINE_SPACE * l->scale; l->top = top;
}
'''

CASES = r'''
int main(void) {
    /* 480 rounded square: 256 px avatar centred at y -74, 3x20 px lines,
     * 392 px wide, top clear of the avatar art bottom. */
    s_w = s_h = 480; board.round = false;
    build_heard();
    answer_layout_t *l = &s_answers[ANSWER_HEARD];
    assert(l->px == 256 && l->y == -74);
    assert(l->lines == 3 && l->pitch == 30 && l->w == 392);
    assert(l->font == MUSE_UI_FONT_BODY && l->own_font);
    int art_bottom = l->y + l->px / 2 - ART_BLANK_ROWS * (l->px / MUSE_PX_W);
    assert(l->top >= art_bottom + 6);
    assert(l->top + l->h <= s_h / 2 - 28);   /* inside the bottom margin */

    /* 360 round: 160 px avatar at y -62, 3x16 px lines, <=244 px wide, the
     * bottom corners inside the mic-ring safe chord. */
    s_w = s_h = 360; board.round = true;
    build_heard();
    assert(l->px == 160 && l->y == -62);
    assert(l->lines == 3 && l->pitch == 26 && l->w <= 244);
    assert(l->font == caption_font());
    art_bottom = l->y + l->px / 2 - ART_BLANK_ROWS * (l->px / MUSE_PX_W);
    assert(l->top >= art_bottom + 6);
    int r = s_w / 2 - muse_mic_ring_width(s_w, s_h) - 2;
    int dy = l->top + l->h;
    assert(dy < r && l->w <= 2 * (int)sqrtf((float)(r * r - dy * dy)));
    return 0;
}
'''


class CallHeardLayout(unittest.TestCase):
    def test_product_heard_geometry(self):
        ui = UI.read_text()
        start = ui.index("answer_layout_t *hl = &s_answers[ANSWER_HEARD];")
        end = ui.index("hl->w = hw;", start) + len("hl->w = hw;")
        block = ui[start:end]
        wrapper = "static void build_heard(void) {\n" + block + "\n}\n"
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "call.c"
            binary = Path(tmp) / "call"
            source.write_text(FAKES + wrapper + CASES)
            subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11",
                            "-Wall", "-Wextra", "-Werror", *sanitizer_flags(),
                            str(source), "-o", str(binary), "-lm"], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()