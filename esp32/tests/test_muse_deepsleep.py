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

"""The deep-sleep tier's continuous-rest window (muse_deepsleep.c, pure C).

The input task samples once a loop: resting (display paused, Wi-Fi napping,
real battery, nothing that must stay reachable) and a timestamp. The decision
fires once after after_s seconds of continuous rest; any break restarts the
window, and so does a fire (a refused deep sleep waits a full window again).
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
#include "muse_deepsleep.h"

/* argv[1]: after_s. One sample a line: "<now_us> <resting>". Prints 1 when the
 * decision fires, else 0. */
int main(int argc, char **argv)
{
    muse_deepsleep_t d = MUSE_DEEPSLEEP_INIT;
    int after_s = argc > 1 ? atoi(argv[1]) : 600;
    char line[128];
    while (fgets(line, sizeof(line), stdin)) {
        char *tok = strtok(line, " \t\r\n");
        if (!tok) continue;
        long long now = strtoll(tok, NULL, 10);
        tok = strtok(NULL, " \t\r\n");
        int resting = tok ? atoi(tok) : 0;
        printf("%d\n", muse_deepsleep_due(&d, resting != 0, now, after_s) ? 1 : 0);
    }
    return 0;
}
"""


class DeepSleepTest(unittest.TestCase):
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
                              str(MUSE / "muse_deepsleep.c"), "-o", str(cls.exe)], text=True, capture_output=True)
        if res.returncode:
            raise AssertionError(res.stdout + res.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_samples(self, after_s, *lines):
        res = run_child([str(self.exe), str(after_s)], input="".join(l + "\n" for l in lines), text=True,
                        capture_output=True, check=True)
        return [int(x) for x in res.stdout.split()]

    def test_fires_after_window_not_before(self):
        s = 1000000
        out = self.run_samples(600, *[f"{t * s} 1" for t in (0, 100, 599, 600)])
        self.assertEqual(out, [0, 0, 0, 1])

    def test_break_restarts_the_window(self):
        s = 1000000
        lines = [f"{t * s} 1" for t in (0, 300, 500)]
        lines += ["501000000 0"]                    # a wake breaks the rest
        lines += [f"{t * s} 1" for t in (502, 900, 1101, 1102)]
        self.assertEqual(self.run_samples(600, *lines), [0, 0, 0, 0, 0, 0, 0, 1])

    def test_one_fire_per_window(self):
        s = 1000000
        out = self.run_samples(600, *[f"{t * s} 1" for t in (0, 600, 601, 1200, 1201)])
        self.assertEqual(out, [0, 1, 0, 0, 1])

    def test_zero_disables(self):
        out = self.run_samples(0, *[f"{t * 1000000} 1" for t in (0, 10000, 100000)])
        self.assertFalse(any(out))

    def test_not_resting_never_fires(self):
        out = self.run_samples(600, *[f"{t * 1000000} 0" for t in (0, 10000, 100000)])
        self.assertFalse(any(out))

    def test_window_start_at_zero_timestamp(self):
        s = 1000000
        out = self.run_samples(600, *[f"{t * s} 1" for t in (0, 599, 600)])
        self.assertEqual(out, [0, 0, 1])


if __name__ == "__main__":
    unittest.main()