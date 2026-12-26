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

"""Mute and mic-off, one store each (muse_settings / product settings), and
the desktop status row showing both: the read-only mute glyph and a
slashed mic for privacy mic-off, synced with Settings both directions (the
row reads the live mirror; an open Settings page follows the store). Mute is
set only in Settings > Sound & voice, never from a desktop control."""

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
UI = (MUSE / "muse_ui.c").read_text()
PROD = (MUSE / "muse_settings_product.c").read_text()
HDR = (MUSE / "muse_settings_product.h").read_text()

HARNESS = r"""
#include <stdio.h>
#include "muse_settings_product.h"

int main(void)
{
#if CONFIG_MUSE_SETTINGS_PRODUCT
    /* The real branch only declares it (the definition lives in the .c). */
    printf("declared %d\n", 1);
#else
    printf("stub %d\n", muse_settings_product_mic_off_live());
#endif
    return 0;
}
"""


class HeaderTest(unittest.TestCase):
    def build_and_run(self, product: bool) -> str:
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, "sdkconfig.h").write_text("")   # the header's only config dependency
            src = Path(tmp) / "h.c"
            src.write_text(HARNESS)
            exe = Path(tmp) / "h"
            cc = shlex.split(os.environ.get("CC", "cc"))
            subprocess.run([*cc, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", *sanitizer_flags(),
                            f"-DCONFIG_MUSE_SETTINGS_PRODUCT={int(product)}",
                            "-I", tmp, "-I", str(MUSE), str(src), "-o", str(exe)], check=True)
            return subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout.strip()

    def test_both_config_branches_compile(self) -> None:
        self.assertEqual(self.build_and_run(True), "declared 1")
        self.assertEqual(self.build_and_run(False), "stub 0")

    def test_live_accessor_declared_and_stubbed(self) -> None:
        self.assertIn("bool muse_settings_product_mic_off_live(void);", HDR)
        self.assertIn("static inline bool muse_settings_product_mic_off_live(void) { return false; }", HDR)


class SingleStoreTest(unittest.TestCase):
    def test_mic_off_has_one_writer_and_one_mirror(self) -> None:
        # One persisted store (the NVS key), written only by the switch; the
        # RAM mirror is written only by the switch and init.
        self.assertEqual(PROD.count('muse_settings_set_product_u8("mic_off"'), 1)
        self.assertEqual(PROD.count("atomic_store(&s_mic_off"), 2)
        live = PROD[PROD.index("bool muse_settings_product_mic_off_live(void)"):]
        self.assertIn("return atomic_load(&s_mic_off);", live[:200])

    def test_speaker_mute_uses_the_one_predicate(self) -> None:
        # The row computes mute from muse_settings through muse_vol_muted,
        # never a private mute flag.
        self.assertIn("muse_vol_muted(muse_settings_speaker_on(), muse_settings_volume())", UI)
        self.assertNotRegex(UI, r"static\s+(atomic_)?bool\s+s_muted\b")

    def test_hot_paths_read_the_mirror_not_nvs(self) -> None:
        self.assertIn("muse_settings_product_mic_off_live()", UI)
        self.assertNotIn("muse_settings_product_mic_off()", UI)   # no per-frame NVS read left


class DesktopRowTest(unittest.TestCase):
    def test_row_shows_both_icons(self) -> None:
        # The mute glyph (s_mute_icon, read-only) and a slashed mic, both in
        # the status row; no speaker control; the mic slot is hidden unless mic-off.
        self.assertNotIn("build_speaker", UI)
        self.assertIn("s_mute_icon = muse_board->audio_init && !s_home", UI)
        self.assertIn("muted ? LV_SYMBOL_MUTE", UI)
        self.assertIn("s_mic_off_icon = box;", UI)
        seg = UI[UI.index("s_mic_off_icon = box;"):]
        seg = seg[:seg.index("#endif")]
        self.assertIn("make_mic(box, sz)", seg)
        self.assertIn("lv_line_create(box)", seg)   # the slash
        self.assertIn("LV_OBJ_FLAG_HIDDEN", seg)
        sync = UI[UI.index("if (s_mic_off_icon) {"):]
        sync = sync[:sync.index("\n    }")]
        self.assertIn("muse_settings_product_mic_off_live()", sync)
        self.assertIn("lv_obj_set_flag(s_mic_off_icon, LV_OBJ_FLAG_HIDDEN, !off)", sync)

    def test_settings_syncs_both_directions(self) -> None:
        # The switch writes the one store; an open page follows external
        # changes (the tick), and nav drops the old page's widget handles.
        self.assertIn("s_mic_sw = switch_row(\"Microphone off\"", PROD)
        self.assertIn("s_vol_sl = slider_row(\"Reply volume\"", PROD)
        tick = PROD[PROD.index("static void tick(lv_timer_t *t)"):]
        tick = tick[:tick.index("\n}\n")]
        self.assertIn("muse_settings_product_mic_off_live()", tick)
        self.assertIn("lv_obj_set_state(s_mic_sw, LV_STATE_CHECKED, off)", tick)
        self.assertIn("lv_slider_get_value(s_vol_sl) != muse_settings_volume()", tick)
        self.assertIn("LV_STATE_PRESSED", tick)   # a finger on the slider owns it
        nav = PROD[PROD.index("static void nav(page_t page, choice_t choice)\n{"):]
        nav = nav[:nav.index("\n}\n")]
        self.assertIn("s_mic_sw = NULL;", nav)
        self.assertIn("s_vol_sl = NULL;", nav)


if __name__ == "__main__":
    unittest.main()