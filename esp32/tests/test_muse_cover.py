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

"""Cover-the-screen screen-off gesture decision (muse_cover.c, pure C).

The 216 palm cover (>=3 spread points held still ~400 ms) and the AIDOL static
contact (one point held truly still ~1000 ms) are run here through a small driver.
A swipe/scroll (centroid drift or the busy flag) must never fire; a pinch/close
cluster must never fire; one fire per cover until a full release.
"""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_child import run_child  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"

DRIVER = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "muse_cover.h"

/* argv[1]: "palm" (default) or "static". One frame a line:
 * "<now_ms> <busy> <n> <x1> <y1> ...". Prints 1 when the cover fires, else 0.
 * "reset" clears the state. */
int main(int argc, char **argv)
{
    muse_cover_t c;
    muse_cover_init(&c, (argc > 1 && !strcmp(argv[1], "static")) ? MUSE_COVER_STATIC : MUSE_COVER_PALM);
    char line[256];
    while (fgets(line, sizeof(line), stdin)) {
        char *tok = strtok(line, " \t\r\n");
        if (!tok) continue;
        if (!strcmp(tok, "reset")) { muse_cover_reset(&c); continue; }
        long long now = strtoll(tok, NULL, 10);
        tok = strtok(NULL, " \t\r\n"); int busy = tok ? atoi(tok) : 0;
        tok = strtok(NULL, " \t\r\n"); int n = tok ? atoi(tok) : 0;
        muse_cover_point_t pts[MUSE_COVER_MAX_POINTS];
        for (int i = 0; i < n && i < MUSE_COVER_MAX_POINTS; i++) {
            tok = strtok(NULL, " \t\r\n"); pts[i].x = tok ? (int16_t)atoi(tok) : 0;
            tok = strtok(NULL, " \t\r\n"); pts[i].y = tok ? (int16_t)atoi(tok) : 0;
        }
        printf("%d\n", muse_cover_feed(&c, pts, (uint8_t)n, now, busy) ? 1 : 0);
    }
    return 0;
}
"""


def frame(now, pts, busy=0):
    return f"{now} {busy} {len(pts)} " + " ".join(f"{x} {y}" for x, y in pts)


# Three spread points (max pairwise 200 px >= 120), centroid (200, 183).
PALM = [(100, 100), (300, 100), (200, 350)]
# A close cluster (max pairwise ~57 px < 120): a pinch, not a cover.
PINCH = [(200, 200), (240, 210), (210, 240)]


class CoverTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        cls.tmp = tempfile.TemporaryDirectory()
        src = Path(cls.tmp.name) / "driver.c"
        src.write_text(DRIVER)
        cls.exe = Path(cls.tmp.name) / "driver"
        res = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(MUSE), str(src),
                              str(MUSE / "muse_cover.c"), "-o", str(cls.exe)], text=True, capture_output=True)
        if res.returncode:
            raise AssertionError(res.stdout + res.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_frames(self, mode, *lines):
        res = run_child([str(self.exe), mode], input="".join(l + "\n" for l in lines), text=True,
                        capture_output=True, check=True)
        return [int(x) for x in res.stdout.split()]

    # ---- palm (216) ----
    def test_palm_fires_after_hold_not_before(self):
        out = self.run_frames("palm", *[frame(t, PALM) for t in (0, 100, 200, 300, 399, 400)])
        self.assertEqual(out, [0, 0, 0, 0, 0, 1])

    def test_palm_two_points_never_fire(self):
        two = PALM[:2]
        out = self.run_frames("palm", *[frame(t, two) for t in range(0, 2001, 100)])
        self.assertFalse(any(out))

    def test_palm_pinch_cluster_never_fires(self):
        out = self.run_frames("palm", *[frame(t, PINCH) for t in range(0, 2001, 100)])
        self.assertFalse(any(out))

    def test_palm_swipe_drift_never_fires(self):
        # The centroid moves 40 px (> 24 budget) each frame: a swipe, never a cover.
        lines = [frame(t, [(x + t, y) for x, y in PALM]) for t in range(0, 2001, 40)]
        self.assertFalse(any(self.run_frames("palm", *lines)))

    def test_palm_busy_blocks(self):
        out = self.run_frames("palm", *[frame(t, PALM, busy=1) for t in range(0, 2001, 100)])
        self.assertFalse(any(out))

    def test_palm_one_fire_until_release_then_rearm(self):
        lines = [frame(t, PALM) for t in (0, 400, 800, 1200)]   # fires once at 400, latched after
        lines += [frame(1600, [])]                              # full release re-arms
        lines += [frame(t, PALM) for t in (1700, 2100)]         # fires again at 2100
        self.assertEqual(self.run_frames("palm", *lines), [0, 1, 0, 0, 0, 0, 1])

    def test_palm_jitter_within_budget_still_fires(self):
        # Small centroid jitter (<= 24 px from the anchor) does not reset the streak.
        lines = [frame(0, PALM), frame(200, [(x + 5, y + 5) for x, y in PALM]), frame(400, PALM)]
        self.assertEqual(self.run_frames("palm", *lines), [0, 0, 1])

    # ---- static (AIDOL) ----
    def test_static_fires_after_1s_not_before(self):
        out = self.run_frames("static", *[frame(t, [(180, 180)]) for t in (0, 500, 999, 1000)])
        self.assertEqual(out, [0, 0, 0, 1])

    def test_static_movement_never_fires(self):
        # 9 px drift (> 8 budget) resets the streak.
        lines = [frame(t, [(180 + (t // 100) * 9, 180)]) for t in range(0, 3001, 100)]
        self.assertFalse(any(self.run_frames("static", *lines)))

    def test_static_busy_blocks(self):
        out = self.run_frames("static", *[frame(t, [(180, 180)], busy=1) for t in range(0, 3001, 100)])
        self.assertFalse(any(out))

    def test_static_two_points_block(self):
        out = self.run_frames("static", *[frame(t, [(180, 180), (200, 200)]) for t in range(0, 3001, 100)])
        self.assertFalse(any(out))

    def test_static_release_rearms(self):
        lines = [frame(0, [(180, 180)]), frame(1000, [(180, 180)]), frame(1500, []),
                 frame(1600, [(180, 180)]), frame(2600, [(180, 180)])]
        self.assertEqual(self.run_frames("static", *lines), [0, 1, 0, 0, 1])


if __name__ == "__main__":
    unittest.main()