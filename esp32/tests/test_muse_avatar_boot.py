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

"""The boot avatar hold (components/muse/muse_avatar_boot.h): the first
presented avatar frame is the selected source's own content, never the other
source's fallback flashing first; and its wiring (muse_ui.c's frame tick holds
before drawing, avatar_sync.c's worker never reverts the product's source)."""

import os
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

HARNESS = r"""
#include <stdio.h>
#include "muse_avatar_boot.h"

int main(void)
{
    /* personal source, nothing published yet: hold through the grace. */
    printf("p_none_0 %d\n", muse_avatar_boot_hold(true, false, false, 0));
    printf("p_none_mid %d\n", muse_avatar_boot_hold(true, false, false, MUSE_AVATAR_BOOT_GRACE_MS - 1));
    /* personal content published: the hold lifts at once, even at boot. */
    printf("p_have_0 %d\n", muse_avatar_boot_hold(true, true, false, 0));
    printf("p_have_mid %d\n", muse_avatar_boot_hold(true, true, false, 10));
    /* grace over: the fallback is the settled picture, presented. */
    printf("p_none_end %d\n", muse_avatar_boot_hold(true, false, false, MUSE_AVATAR_BOOT_GRACE_MS));
    printf("p_none_late %d\n", muse_avatar_boot_hold(true, false, false, MUSE_AVATAR_BOOT_GRACE_MS + 5000));
    /* personal definitively unavailable: lift to the settled built-in at once. */
    printf("p_unavail_0 %d\n", muse_avatar_boot_hold(true, false, true, 0));
    printf("p_unavail_mid %d\n", muse_avatar_boot_hold(true, false, true, 10));
    /* built-in source: its still and clip are the same character, never held. */
    printf("b_none_0 %d\n", muse_avatar_boot_hold(false, false, false, 0));
    printf("b_have_0 %d\n", muse_avatar_boot_hold(false, true, false, 0));
    /* a clock that reads behind the start never holds on a negative age. */
    printf("p_none_neg %d\n", muse_avatar_boot_hold(true, false, false, -1));
    return 0;
}
"""


class BootHoldTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = tempfile.TemporaryDirectory()
        src = Path(cls.tmp.name) / "h.c"
        src.write_text(HARNESS)
        cls.exe = Path(cls.tmp.name) / "h"
        cc = shlex.split(os.environ.get("CC", "cc"))
        subprocess.run([*cc, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", *sanitizer_flags(),
                        "-I", str(MUSE), str(src), "-o", str(cls.exe)], check=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.tmp.cleanup()

    def test_decision(self) -> None:
        out = subprocess.run([str(self.exe)], check=True, capture_output=True, text=True).stdout
        got = dict(line.split() for line in out.strip().splitlines())
        self.assertEqual(got, {
            "p_none_0": "1", "p_none_mid": "1",
            "p_have_0": "0", "p_have_mid": "0",
            "p_none_end": "0", "p_none_late": "0",
            "p_unavail_0": "0", "p_unavail_mid": "0",
            "b_none_0": "0", "b_have_0": "0",
            "p_none_neg": "0",
        })


class BootHoldWiringTest(unittest.TestCase):
    def test_frame_tick_holds_before_drawing(self) -> None:
        ui = (MUSE / "muse_ui.c").read_text()
        body = ui[ui.index("static void frame_tick_body(void)"):]
        hold = body.index("muse_avatar_boot_hold(")
        # The hold sits after the paused-tile exit and before any avatar draw.
        self.assertLess(body.index("s_avatar_paused = false;"), hold)
        self.assertLess(hold, body.index("muse_pixel_avatar_acquire()"))
        self.assertLess(hold, body.index("muse_avatar_motion_tick("))
        # While held the canvas stays hidden and the frame returns before drawing.
        seg = body[hold:hold + 1200]
        self.assertIn("LV_OBJ_FLAG_HIDDEN", seg)
        self.assertIn("return;", seg)
        # The grace starts at UI start, before the first frame timer.
        start = ui[ui.index("esp_err_t muse_ui_start(void)"):]
        self.assertLess(start.index("s_avatar_boot_us = esp_timer_get_time()"),
                        start.index("s_frame_timer = lv_timer_create"))

    def test_worker_never_reverts_the_product_source(self) -> None:
        sync = (ROOT / "main" / "avatar_sync.c").read_text()
        worker = sync[sync.index("static void worker_task(void *arg)"):]
        guard = worker.index("#if CONFIG_MUSE_SETTINGS_PRODUCT")
        revert = worker.index("muse_settings_set_avatar_source(source)")
        # The persist-or-revert block lives only in the non-product branch.
        self.assertLess(guard, revert)
        self.assertIn("#else", worker[guard:revert])
        start = sync[sync.index("void muse_avatar_start(void)"):]
        self.assertIn("muse_settings_product_account_avatar()", start)


if __name__ == "__main__":
    unittest.main()