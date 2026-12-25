# Copyright (c) Meta Platforms, Inc. and affiliates.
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

"""The battery charge limit (muse_charge_limit.c): hysteresis, confirm runs,
dwell, unknown readings, mid-charge setting changes, boot re-apply and the
charger's done backstop, against a fake charger enable."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"
TESTS = ROOT / "tests"


def cc():
    return shlex.split(os.environ.get("CC", "cc"))


class MuseChargeLimit(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.tmp.name) / "muse_charge_limit"
        built = subprocess.run([*cc(), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I", str(MUSE),
                                str(TESTS / "muse_charge_limit_harness.c"), "-o", str(cls.binary)],
                               capture_output=True, text=True)
        if built.returncode:
            raise AssertionError(built.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case):
        result = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_hysteresis_and_confirm_runs(self):
        self.run_case(0)

    def test_dwell_holds_both_directions(self):
        self.run_case(1)

    def test_unknown_readings_fail_safe_to_full_charge(self):
        self.run_case(2)

    def test_mid_charge_setting_changes_apply_at_once(self):
        self.run_case(3)

    def test_boot_reapplies_on_the_first_good_reading(self):
        self.run_case(4)

    def test_charge_done_backstop(self):
        self.run_case(5)

    def test_unplug_clears_the_hold_and_replug_restops(self):
        self.run_case(6)

    def test_write_failures_fail_safe_to_full_charge(self):
        self.run_case(7)

    def test_holding_reasserts_the_enable_every_reading(self):
        self.run_case(8)


if __name__ == "__main__":
    unittest.main()