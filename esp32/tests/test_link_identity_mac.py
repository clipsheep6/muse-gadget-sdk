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

"""The cached STA MAC of a hosted build (the Wi-Fi coprocessor's).

A boot names the device from the MAC cached in NVS, with no coprocessor wait;
the first boot reads it (with retries) and caches it. Once the coprocessor is
up, identity_refresh_mac() verifies the cache: a different MAC updates the
cache and the name, but a set-up device keeps its stored node id (its pairing).
"""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
BUILD_TOKEN = "mgst_" + "A" * 43


class LinkIdentityMacHarnessTest(unittest.TestCase):
    def test_cached_mac_paths(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        with tempfile.TemporaryDirectory() as tmpdir:
            binary = Path(tmpdir) / "link_identity_mac_harness"
            compile_proc = subprocess.run(
                [
                    *cc,
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-DCONFIG_ESP_HOSTED_ENABLED=1",
                    f'-DBUILD_TOKEN="{BUILD_TOKEN}"',
                    f'-DCONFIG_GADGET_SDK_TOKEN="{BUILD_TOKEN}"',
                    '-DCONFIG_HOMEHUB_BLE_NAME_PREFIX="MuseGadget"',
                    '-DCONFIG_HOMEHUB_BLE_NAME_SUFFIX=""',
                    '-DCONFIG_HOMEHUB_BLE_PRODUCT_CODE=""',
                    "-I",
                    str(ROOT / "tests" / "identity_fakes"),
                    "-I",
                    str(ROOT / "tests" / "link_fakes"),
                    "-I",
                    str(ROOT / "main"),
                    str(ROOT / "tests" / "link_identity_mac_harness.c"),
                    str(ROOT / "main" / "identity.c"),
                    "-o",
                    str(binary),
                ],
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self.assertEqual(
                compile_proc.returncode,
                0,
                msg=compile_proc.stdout + compile_proc.stderr,
            )
            run_proc = subprocess.run(
                [str(binary)],
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self.assertEqual(
                run_proc.returncode,
                0,
                msg=run_proc.stdout + run_proc.stderr,
            )
            self.assertIn("identity mac harness: PASS", run_proc.stdout)


if __name__ == "__main__":
    unittest.main()