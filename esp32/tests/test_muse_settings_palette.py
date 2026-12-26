#!/usr/bin/env python3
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

"""The baseline settings palette (components/muse/muse_settings_ui_palette.h):
product builds render the delegated Wi-Fi page in the product theme (the
muse_ui_scale.h values, no upstream blue-purple); upstream builds keep the
baseline colors; muse_settings_ui.c takes its colors only from the header."""

import os
import re
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"

NAMES = ["COLOR_TEXT", "COLOR_DIM", "COLOR_CARD", "COLOR_CARD_PRESSED", "COLOR_ACCENT",
         "COLOR_OK", "COLOR_WARN", "COLOR_DANGER", "COLOR_SWITCH_TRACK", "COLOR_SLIDER_TRACK"]

HARNESS = r"""
#include <stdio.h>
#include "muse_settings_ui_palette.h"

int main(void)
{
#define P(x) printf("%s %06X\n", #x, (unsigned)(x))
    P(COLOR_TEXT); P(COLOR_DIM); P(COLOR_CARD); P(COLOR_CARD_PRESSED); P(COLOR_ACCENT);
    P(COLOR_OK); P(COLOR_WARN); P(COLOR_DANGER); P(COLOR_SWITCH_TRACK); P(COLOR_SLIDER_TRACK);
    return 0;
}
"""


def build_and_run(product: bool) -> dict:
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "h.c"
        src.write_text(HARNESS)
        exe = Path(tmp) / "h"
        cc = shlex.split(os.environ.get("CC", "cc"))
        subprocess.run([*cc, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", *sanitizer_flags(),
                        f"-DCONFIG_MUSE_SETTINGS_PRODUCT={int(product)}",
                        "-I", str(MUSE), str(src), "-o", str(exe)], check=True)
        out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout
        return {k: int(v, 16) for k, v in (line.split() for line in out.strip().splitlines())}


def scale_colors() -> dict:
    text = (MUSE / "muse_ui_scale.h").read_text()
    return {m.group(1): int(m.group(2), 16)
            for m in re.finditer(r"#define\s+(MUSE_UI_COL_\w+)\s+0x([0-9A-Fa-f]{6})", text)}


class PaletteTest(unittest.TestCase):
    def test_product_matches_the_product_scale(self) -> None:
        got = build_and_run(True)
        scale = scale_colors()
        self.assertEqual(got["COLOR_TEXT"], scale["MUSE_UI_COL_TEXT"])
        self.assertEqual(got["COLOR_DIM"], scale["MUSE_UI_COL_DIM"])
        self.assertEqual(got["COLOR_CARD"], scale["MUSE_UI_COL_CARD"])
        self.assertEqual(got["COLOR_CARD_PRESSED"], scale["MUSE_UI_COL_PRESSED"])
        self.assertEqual(got["COLOR_ACCENT"], scale["MUSE_UI_COL_ACCENT"])
        self.assertEqual(got["COLOR_DANGER"], scale["MUSE_UI_COL_DANGER"])
        self.assertEqual(got["COLOR_SWITCH_TRACK"], scale["MUSE_UI_COL_TRACK"])
        self.assertEqual(got["COLOR_SLIDER_TRACK"], scale["MUSE_UI_COL_TRACK"])

    def test_product_has_no_upstream_blue_purple(self) -> None:
        got = build_and_run(True)
        upstream = build_and_run(False)
        for name in NAMES:
            self.assertNotEqual(got[name], upstream[name], name)
        for name, value in got.items():
            r, g, b = (value >> 16) & 255, (value >> 8) & 255, value & 255
            # The upstream card/dim/accent family leans blue-purple (b > r > g).
            self.assertFalse(b > r > g and b - g > 24, f"{name}={value:06X} reads blue-purple")

    def test_upstream_keeps_the_baseline(self) -> None:
        got = build_and_run(False)
        self.assertEqual(got["COLOR_ACCENT"], 0xA77DFF)
        self.assertEqual(got["COLOR_CARD"], 0x1A1530)
        self.assertEqual(got["COLOR_SWITCH_TRACK"], 0x3A3358)
        self.assertEqual(got["COLOR_SLIDER_TRACK"], 0x2A2345)


class PaletteWiringTest(unittest.TestCase):
    def test_settings_ui_takes_colors_only_from_the_header(self) -> None:
        ui = (MUSE / "muse_settings_ui.c").read_text()
        self.assertIn('#include "muse_settings_ui_palette.h"', ui)
        self.assertNotRegex(ui, r"#define\s+COLOR_(TEXT|DIM|CARD|ACCENT|OK|WARN|DANGER)\b")
        # No stray blue-purple literals left in the baseline pages.
        for lit in ("0x3a3358", "0x2a2345", "0xa77dff", "0x1a1530", "0x2e2552"):
            self.assertNotIn(lit, ui.lower(), lit)

    def test_delegation_is_documented(self) -> None:
        prod = (MUSE / "muse_settings_product.c").read_text()
        at = prod.index('muse_ui_goto("settings/wifi")')
        comment = prod[max(0, at - 400):at]
        self.assertIn("baseline", comment)
        self.assertIn("muse_settings_ui_palette.h", comment)


if __name__ == "__main__":
    unittest.main()