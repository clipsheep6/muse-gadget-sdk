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

"""The build-time flash-size gate (tools/check_flash_size.py, run by
tools/muse/board.sh after a successful build).

The app binary is checked against its app slot from the build sdkconfig's
partition table: WARN at >=90%, FAIL at >=98% (non-zero, blocks the build and
flash), HARD FAIL when the binary is larger than the slot. The 216 4 MiB and
AIDOL 8 MiB ota_0 slots come straight from their partition CSVs.
"""

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "tools" / "check_flash_size.py"
MUSE_SLOT = 4 * 1024 * 1024
AIDOL_SLOT = 8 * 1024 * 1024


class FlashSizeGate(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.root = self.tmp / "esp32"
        self.root.mkdir()
        self.build = self.root / "build-test"
        self.build.mkdir()

    def partition(self, name, rows):
        (self.root / name).write_text("# Name, Type, SubType, Offset, Size, Flags\n" + "\n".join(rows) + "\n")
        (self.build / "sdkconfig").write_text(f'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="{name}"\n')

    def app(self, size):
        (self.build / "muse-gadget.bin").write_bytes(b"\0" * size)

    def run_tool(self, *args):
        return subprocess.run([sys.executable, str(TOOL), str(self.build), "--root", str(self.root), *args],
                              capture_output=True, text=True)

    def test_216_4mib_slot_passes_a_3_55mb_app(self):
        self.partition("partitions_muse.csv", (ROOT / "partitions_muse.csv").read_text().splitlines())
        self.app(3_545_184)
        p = self.run_tool()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("4194304 bytes", p.stdout)
        self.assertIn("84.52%", p.stdout)
        self.assertIn("PASS", p.stdout)

    def test_aidol_8mib_slot_passes_a_4mb_app(self):
        self.partition("partitions_aidol_p4.csv", (ROOT / "partitions_aidol_p4.csv").read_text().splitlines())
        self.app(4_001_792)
        p = self.run_tool()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("8388608 bytes", p.stdout)
        self.assertIn("PASS", p.stdout)

    def test_warn_boundary_is_90_percent(self):
        self.partition("p.csv", ["ota_0, app, ota_0, 0x20000, 4M"])
        self.app(3_774_873)   # 89.99997%
        p = self.run_tool()
        self.assertEqual(p.returncode, 0)
        self.assertIn("PASS", p.stdout)
        self.app(3_774_874)   # 90.00002%
        p = self.run_tool()
        self.assertEqual(p.returncode, 0)
        self.assertIn("WARN", p.stdout)
        self.assertIn("3774874 bytes", p.stdout)
        self.assertIn("90.00%", p.stdout)

    def test_fail_boundary_is_98_percent(self):
        self.partition("p.csv", ["ota_0, app, ota_0, 0x20000, 4M"])
        self.app(4_110_417)   # 97.99999%
        p = self.run_tool()
        self.assertEqual(p.returncode, 0)
        self.assertIn("WARN", p.stdout)
        self.app(4_110_418)   # 98.00001%
        p = self.run_tool()
        self.assertEqual(p.returncode, 2)
        self.assertIn("FAIL", p.stdout)
        self.assertIn("4110418 bytes", p.stdout)
        self.assertIn("98.00%", p.stdout)
        self.assertIn("flashing blocked", p.stdout)

    def test_a_full_but_fitting_app_fails_and_an_oversized_one_hard_fails(self):
        self.partition("p.csv", ["ota_0, app, ota_0, 0x20000, 4M"])
        self.app(MUSE_SLOT)
        p = self.run_tool()
        self.assertEqual(p.returncode, 2)
        self.assertIn("FAIL", p.stdout)
        self.assertNotIn("HARD FAIL", p.stdout)
        self.app(MUSE_SLOT + 1)
        p = self.run_tool()
        self.assertEqual(p.returncode, 2)
        self.assertIn("HARD FAIL", p.stdout)
        self.assertIn("over the slot by 1 bytes", p.stdout)

    def test_factory_only_table_uses_the_factory_slot(self):
        self.partition("p.csv", ["factory, app, factory, 0x20000, 0x100000"])
        self.app(900_000)
        p = self.run_tool()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("factory (factory) 1048576 bytes", p.stdout)
        self.assertIn("PASS", p.stdout)

    def test_ota_0_wins_over_a_smaller_factory_slot(self):
        # Mosaico: factory holds Vibe Mode, the app goes to ota_0.
        self.partition("p.csv", ["factory, app, factory, 0x20000, 0x1c0000",
                                 "ota_0, app, ota_0, 0x220000, 0x600000"])
        self.app(3_500_000)
        p = self.run_tool()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("ota_0 (ota_0) 6291456 bytes", p.stdout)
        self.assertIn("PASS", p.stdout)

    def test_a_table_in_a_subdirectory_resolves_from_the_root(self):
        (self.root / "devices").mkdir()
        (self.root / "devices" / "p.csv").write_text("ota_0, app, ota_0, 0x20000, 2M\n")
        (self.build / "sdkconfig").write_text('CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="devices/p.csv"\n')
        self.app(1_000_000)
        p = self.run_tool()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("2097152 bytes", p.stdout)

    def test_missing_inputs_fail_closed(self):
        self.partition("p.csv", ["ota_0, app, ota_0, 0x20000, 4M"])
        p = self.run_tool()   # no muse-gadget.bin
        self.assertEqual(p.returncode, 2)
        self.assertIn("no app binary", p.stderr)
        self.app(1)
        (self.build / "sdkconfig").unlink()
        p = self.run_tool()
        self.assertEqual(p.returncode, 2)
        self.assertIn("no build sdkconfig", p.stderr)
        (self.build / "sdkconfig").write_text('CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="missing.csv"\n')
        p = self.run_tool()
        self.assertEqual(p.returncode, 2)
        self.assertIn("no partition table", p.stderr)

    def test_threshold_overrides(self):
        self.partition("p.csv", ["ota_0, app, ota_0, 0x20000, 4M"])
        self.app(1_000_000)   # 23.84%
        p = self.run_tool("--warn-pct", "20", "--fail-pct", "30")
        self.assertEqual(p.returncode, 0)
        self.assertIn("WARN", p.stdout)
        p = self.run_tool("--warn-pct", "10", "--fail-pct", "20")
        self.assertEqual(p.returncode, 2)
        self.assertIn("FAIL", p.stdout)


class BoardShGate(unittest.TestCase):
    """board.sh build enforces the gate and returns non-zero when it fails."""

    IDF = """#!/bin/sh
B=build-muse-aidol-p4
while [ $# -gt 0 ]; do
  case $1 in
    -B) B=$2; shift ;;
  esac
  shift
done
mkdir -p "$B"
dd if=/dev/zero of="$B/muse-gadget.bin" bs=1 count=0 seek="$APP_SIZE" 2>/dev/null
printf '%s\\n' 'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions_aidol_p4.csv"' 'CONFIG_GADGET_SDK_TOKEN=""' 'CONFIG_IDF_TARGET="esp32p4"' 'CONFIG_SPIRAM=y' 'CONFIG_MUSE_BOARD_AIDOL_P4=y' > "$B/sdkconfig"
cat > "$B/muse-gadget.map" <<'MAP'
Memory Configuration

Name             Origin             Length             Attributes
sram_low         0x4ff00000         0x0002bbd0         xrw
sram_high        0x4ff40000         0x00060000         rw
extern_ram_seg   0x48000000         0x04000000         xrw
*default*        0x00000000         0xffffffff

Linker script and memory map

.dram0.bss      0x4ff00000         0x1000
MAP
echo "fake idf.py build"
exit 0
"""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.root = self.tmp / "esp32"
        (self.root / "tools" / "muse").mkdir(parents=True)
        shutil.copy2(ROOT / "tools" / "muse" / "board.sh", self.root / "tools" / "muse" / "board.sh")
        shutil.copy2(TOOL, self.root / "tools" / "check_flash_size.py")
        shutil.copy2(ROOT / "tools" / "check_ram_budget.py", self.root / "tools" / "check_ram_budget.py")
        shutil.copy2(ROOT / "partitions_aidol_p4.csv", self.root / "partitions_aidol_p4.csv")
        bin_dir = self.tmp / "bin"
        bin_dir.mkdir()
        (bin_dir / "idf.py").write_text(self.IDF)
        (bin_dir / "idf.py").chmod(0o755)
        (bin_dir / "python3").write_text(f'#!/bin/sh\nexec "{sys.executable}" "$@"\n')
        (bin_dir / "python3").chmod(0o755)
        self.env = {"PATH": f"{bin_dir}:{os.environ['PATH']}", "HOME": str(self.tmp)}

    def build(self, size):
        return subprocess.run(["bash", str(self.root / "tools" / "muse" / "board.sh"), "build", "aidol-p4"],
                              cwd=self.tmp, env={**self.env, "APP_SIZE": str(size)}, capture_output=True, text=True)

    def test_a_build_at_98_percent_or_more_fails_and_blocks_flash(self):
        p = self.build(8_300_000)   # 98.94% of the 8 MiB ota_0
        self.assertEqual(p.returncode, 1, p.stdout + p.stderr)
        self.assertIn("Flash size:", p.stdout)
        self.assertIn("FAIL", p.stdout)
        self.assertIn("flashing blocked", p.stdout)

    def test_a_passing_build_prints_the_gate_and_exits_0(self):
        p = self.build(4_001_792)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("Flash size:", p.stdout)
        self.assertIn("8388608 bytes", p.stdout)
        self.assertIn("PASS", p.stdout)


if __name__ == "__main__":
    unittest.main()