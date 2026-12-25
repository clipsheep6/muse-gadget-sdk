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

"""The build-time SRAM + PSRAM gate (tools/check_ram_budget.py, run by
tools/muse/board.sh after a successful S3/P4 build).

Internal SRAM (IRAM + DRAM statics from the map) WARN >60% / FAIL >75%;
PSRAM (.ext_ram statics + 64K-page-aligned XIP copies) WARN >70% / FAIL >85%
of the per-board total (216 8 MB / AIDOL 32 MB). The fixtures under
fixtures/ram_budget are the real release maps trimmed to their Memory
Configuration and output-section headers (the only lines the gate reads),
with the sdkconfig keys it consumes.
"""

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "tools" / "check_ram_budget.py"
FIX = ROOT / "tests" / "fixtures" / "ram_budget"


def s3_map(pool, iram=0, dram=0, ext=0, code=0, rodata=0):
    """A synthetic S3 map: one shared pool aliased by iram0_0_seg/dram0_0_seg,
    .dram0.dummy mirroring the IRAM bytes as the real linker lays it out."""
    iram_o, dram_o = 0x40378000, 0x3FC88000
    return f"""Memory Configuration

Name             Origin             Length             Attributes
iram0_0_seg      0x{iram_o:08x}         0x{pool:08x}         xr
dram0_0_seg      0x{dram_o:08x}         0x{pool:08x}         rw
extern_ram_seg   0x3c000020         0x01ffffe0         xrw
*default*        0x00000000         0xffffffff

Linker script and memory map

.iram0.text     0x{iram_o:08x}         0x{iram:x}
.dram0.dummy    0x{dram_o:08x}         0x{iram:x}
.dram0.bss      0x{dram_o + iram:08x}         0x{dram:x}
.ext_ram.bss    0x3c350000         0x{ext:x}
.flash.text     0x42000020         0x{code:x}
.flash.rodata   0x3c210160         0x{rodata:x}
"""


def p4_map(low, high, iram=0, dram0=0, dram1=0, ext=0):
    """A synthetic P4 map: sram_low + sram_high windows, .dram1 in sram_high."""
    low_o, high_o = 0x4FF00000, 0x4FF40000
    return f"""Memory Configuration

Name             Origin             Length             Attributes
sram_low         0x{low_o:08x}         0x{low:08x}         xrw
sram_high        0x{high_o:08x}         0x{high:08x}         rw
extern_ram_seg   0x48000000         0x04000000         xrw
*default*        0x00000000         0xffffffff

Linker script and memory map

.iram0.text     0x{low_o:08x}         0x{iram:x}
.dram0.bss      0x{low_o + iram:08x}         0x{dram0:x}
.dram1.bss      0x{high_o:08x}         0x{dram1:x}
.ext_ram.bss    0x483c0000         0x{ext:x}
"""


S3_CFG = 'CONFIG_IDF_TARGET="esp32s3"\nCONFIG_SPIRAM=y\n'
S3_XIP = "CONFIG_SPIRAM_FETCH_INSTRUCTIONS=y\nCONFIG_SPIRAM_RODATA=y\n"
BOARD_216 = "CONFIG_MUSE_BOARD_WAVESHARE_S3_216=y\n"
BOARD_AIDOL = "CONFIG_MUSE_BOARD_AIDOL_P4=y\n"


class RamBudgetGate(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.build = self.tmp / "build-test"
        self.build.mkdir()

    def map(self, text):
        (self.build / "muse-gadget.map").write_text(text)

    def cfg(self, text):
        (self.build / "sdkconfig").write_text(text)

    def run_tool(self, *args):
        return subprocess.run([sys.executable, str(TOOL), str(self.build), *args],
                              capture_output=True, text=True)

    def test_216_real_map_passes_with_measured_numbers(self):
        shutil.copy2(FIX / "waveshare-s3-216.map", self.build / "muse-gadget.map")
        shutil.copy2(FIX / "waveshare-s3-216.sdkconfig", self.build / "sdkconfig")
        p = self.run_tool()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("Internal SRAM: 167680/341760 bytes (49.06%)", p.stdout)
        self.assertIn("PSRAM: 3545508/8388608 bytes (42.27%)", p.stdout)
        self.assertIn("XIP code 2162688 B + rodata 1310720 B", p.stdout)
        self.assertEqual(p.stdout.count("PASS"), 2)

    def test_aidol_real_map_passes_with_measured_numbers(self):
        shutil.copy2(FIX / "aidol-p4.map", self.build / "muse-gadget.map")
        shutil.copy2(FIX / "aidol-p4.sdkconfig", self.build / "sdkconfig")
        p = self.run_tool()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("Internal SRAM: 163368/572368 bytes (28.54%)", p.stdout)
        self.assertIn("PSRAM: 3986632/33554432 bytes (11.88%)", p.stdout)
        self.assertEqual(p.stdout.count("PASS"), 2)

    def test_sram_warn_boundary_is_60_percent(self):
        self.map(s3_map(100000, dram=60000))
        self.cfg(S3_CFG + BOARD_216)
        p = self.run_tool()
        self.assertEqual(p.returncode, 0)
        self.assertIn("Internal SRAM: 60000/100000 bytes (60.00%)", p.stdout)
        self.assertIn("PASS", p.stdout.splitlines()[0])
        self.map(s3_map(100000, dram=60001))
        p = self.run_tool()
        self.assertEqual(p.returncode, 0)
        self.assertIn("WARN", p.stdout.splitlines()[0])
        p = self.run_tool("--strict")
        self.assertEqual(p.returncode, 1)

    def test_sram_fail_boundary_is_75_percent(self):
        self.map(s3_map(100000, dram=75000))
        self.cfg(S3_CFG + BOARD_216)
        p = self.run_tool()
        self.assertEqual(p.returncode, 0)
        self.assertIn("WARN", p.stdout.splitlines()[0])
        self.map(s3_map(100000, dram=75001))
        p = self.run_tool()
        self.assertEqual(p.returncode, 2)
        self.assertIn("FAIL", p.stdout.splitlines()[0])
        self.assertIn("75001/100000 bytes (75.00%)", p.stdout)

    def test_iram_counts_toward_the_shared_pool(self):
        # DRAM alone is 10%, but IRAM 70% + DRAM 10% = 80% of the one pool.
        self.map(s3_map(100000, iram=70000, dram=10000))
        self.cfg(S3_CFG + BOARD_216)
        p = self.run_tool()
        self.assertEqual(p.returncode, 2)
        self.assertIn("80000/100000 bytes (80.00%)", p.stdout)
        self.assertIn("IRAM 70000 B", p.stdout)
        self.assertIn("DRAM 10000 B", p.stdout)

    def test_p4_dram1_in_sram_high_counts(self):
        self.map(p4_map(0x20000, 0x10000, iram=90000, dram0=20000, dram1=50000))
        self.cfg('CONFIG_IDF_TARGET="esp32p4"\nCONFIG_SPIRAM=y\n' + BOARD_AIDOL)
        p = self.run_tool()
        self.assertEqual(p.returncode, 2)   # 160000/196608 = 81.38%
        self.assertIn("160000/196608 bytes (81.38%)", p.stdout)

    def test_psram_warn_boundary_is_70_percent(self):
        self.cfg(S3_CFG + BOARD_216)
        self.map(s3_map(100000, ext=7000000))   # 83.44% of 8 MB: WARN
        p = self.run_tool("--psram-total", "10000000", "--psram-warn-pct", "70",
                          "--psram-fail-pct", "85")
        self.assertEqual(p.returncode, 0)
        self.assertIn("PSRAM: 7000000/10000000 bytes (70.00%)", p.stdout)
        self.assertIn("PASS", p.stdout.split("PSRAM:")[1].splitlines()[0])
        self.map(s3_map(100000, ext=7000001))
        p = self.run_tool("--psram-total", "10000000")
        self.assertEqual(p.returncode, 0)
        self.assertIn("WARN", p.stdout.split("PSRAM:")[1].splitlines()[0])

    def test_psram_fail_boundary_is_85_percent(self):
        self.cfg(S3_CFG + BOARD_216)
        self.map(s3_map(100000, ext=8500000))
        p = self.run_tool("--psram-total", "10000000")
        self.assertEqual(p.returncode, 0)
        self.assertIn("WARN", p.stdout.split("PSRAM:")[1].splitlines()[0])
        self.map(s3_map(100000, ext=8500001))
        p = self.run_tool("--psram-total", "10000000")
        self.assertEqual(p.returncode, 2)
        self.assertIn("FAIL", p.stdout.split("PSRAM:")[1].splitlines()[0])
        self.assertIn("8500001/10000000 bytes (85.00%)", p.stdout)

    def test_xip_copies_are_page_aligned_and_config_gated(self):
        # 65537 B of code takes two 64 KB pages; rodata one. Without the
        # XIP configs nothing is copied and only the ext statics count.
        self.map(s3_map(100000, ext=1000, code=65537, rodata=1000))
        self.cfg(S3_CFG + S3_XIP + BOARD_216)
        p = self.run_tool()
        self.assertIn("PSRAM: 197608/8388608 bytes", p.stdout)   # 131072+65536+1000
        self.cfg(S3_CFG + BOARD_216)
        p = self.run_tool()
        self.assertIn("PSRAM: 1000/8388608 bytes", p.stdout)
        self.assertIn("XIP code 0 B + rodata 0 B", p.stdout)

    def test_psram_total_from_config_size_then_board_table(self):
        self.map(s3_map(100000, ext=1000))
        self.cfg(S3_CFG + "CONFIG_SPIRAM_SIZE=16777216\n" + BOARD_216)
        p = self.run_tool()
        self.assertIn("1000/16777216 bytes", p.stdout)
        self.cfg(S3_CFG + BOARD_216)
        p = self.run_tool()
        self.assertIn("1000/8388608 bytes", p.stdout)
        self.cfg(S3_CFG + BOARD_AIDOL)
        p = self.run_tool()
        self.assertIn("1000/33554432 bytes", p.stdout)

    def test_unknown_psram_total_warns_but_does_not_fail(self):
        self.map(s3_map(100000, ext=1000))
        self.cfg(S3_CFG)   # no board symbol, no CONFIG_SPIRAM_SIZE
        p = self.run_tool()
        self.assertEqual(p.returncode, 0)
        self.assertIn("total unknown", p.stdout)
        self.assertIn("--psram-total", p.stdout)

    def test_no_psram_skips_the_psram_gate(self):
        self.map(s3_map(100000, dram=1000))
        self.cfg('CONFIG_IDF_TARGET="esp32s3"\n')
        p = self.run_tool()
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("PSRAM: none (CONFIG_SPIRAM off)  SKIP", p.stdout)

    def test_threshold_and_total_overrides(self):
        self.map(s3_map(100000, dram=30000, ext=3000000))
        self.cfg(S3_CFG + BOARD_216)
        p = self.run_tool("--warn-pct", "20", "--fail-pct", "40",
                          "--psram-warn-pct", "20", "--psram-fail-pct", "30")
        self.assertEqual(p.returncode, 2)   # PSRAM 35.76% > 30
        self.assertIn("WARN", p.stdout.splitlines()[0])   # SRAM 30%
        p = self.run_tool("--total", "200000")
        self.assertIn("30000/200000 bytes (15.00%)", p.stdout)

    def test_missing_inputs_fail_closed(self):
        p = self.run_tool()   # no map at all
        self.assertEqual(p.returncode, 2)
        self.assertIn("no map", p.stderr)
        self.map(s3_map(100000, dram=1000))   # map but no sdkconfig
        p = self.run_tool()
        self.assertEqual(p.returncode, 2)
        self.assertIn("no build sdkconfig", p.stderr)
        self.cfg(S3_CFG + BOARD_216)
        self.map("not a linker map\n")
        p = self.run_tool()
        self.assertEqual(p.returncode, 2)
        self.assertIn("no Memory Configuration", p.stderr)
        self.map("Memory Configuration\n\nName Origin Length Attributes\n"
                 "extern_ram_seg 0x3c000020 0x01ffffe0 xrw\n\n"
                 "Linker script and memory map\n\n.ext_ram.bss 0x3c350000 0x10\n")
        p = self.run_tool()
        self.assertEqual(p.returncode, 2)
        self.assertIn("no internal SRAM regions", p.stderr)

    def test_boot_log_helper_warns_below_floor_without_failing(self):
        self.map(s3_map(100000, dram=1000))
        self.cfg(S3_CFG + BOARD_216)
        log = self.tmp / "boot.log"
        log.write_text("I (5000) muse_audio: audio init: DMA free=32839 largest=31744 "
                       "(codec open needs 4092 B: fits)\n"
                       "I (5200) s3_216_afe: i2s inited: DMA free=15 largest=15\n")
        p = self.run_tool("--boot-log", str(log))
        self.assertEqual(p.returncode, 0)
        self.assertIn("min DMA free 15 B, largest 15 B vs 16384 B floor  WARN", p.stdout)
        log.write_text("I (5200) s3_216_afe: i2s inited: DMA free=22127 largest=21504\n"
                       "@tasks 20; internal 30000 free, largest 20000, lowest 18000\n")
        p = self.run_tool("--boot-log", str(log))
        self.assertEqual(p.returncode, 0)
        self.assertIn("min DMA free 18000 B, largest 20000 B vs 16384 B floor  PASS", p.stdout)
        p = self.run_tool("--boot-log", str(log), "--heap-floor", "20000")
        self.assertEqual(p.returncode, 0)
        self.assertIn("WARN", p.stdout.split("boot log")[1])
        p = self.run_tool("--boot-log", str(self.tmp / "absent.log"))
        self.assertEqual(p.returncode, 2)
        self.assertIn("no boot log", p.stderr)


class BoardShGate(unittest.TestCase):
    """board.sh build enforces the RAM gate and returns non-zero when it fails."""

    IDF = """#!/bin/sh
B=build-muse-aidol-p4
while [ $# -gt 0 ]; do
  case $1 in
    -B) B=$2; shift ;;
  esac
  shift
done
mkdir -p "$B"
dd if=/dev/zero of="$B/muse-gadget.bin" bs=1 count=0 seek=4001792 2>/dev/null
printf '%s\\n' 'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions_aidol_p4.csv"' 'CONFIG_GADGET_SDK_TOKEN=""' 'CONFIG_IDF_TARGET="esp32p4"' 'CONFIG_SPIRAM=y' 'CONFIG_MUSE_BOARD_AIDOL_P4=y' > "$B/sdkconfig"
cat "$MAP_FILE" > "$B/muse-gadget.map"
echo "fake idf.py build"
exit 0
"""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.root = self.tmp / "esp32"
        (self.root / "tools" / "muse").mkdir(parents=True)
        shutil.copy2(ROOT / "tools" / "muse" / "board.sh", self.root / "tools" / "muse" / "board.sh")
        shutil.copy2(TOOL, self.root / "tools" / "check_ram_budget.py")
        shutil.copy2(ROOT / "tools" / "check_flash_size.py", self.root / "tools" / "check_flash_size.py")
        shutil.copy2(ROOT / "partitions_aidol_p4.csv", self.root / "partitions_aidol_p4.csv")
        bin_dir = self.tmp / "bin"
        bin_dir.mkdir()
        (bin_dir / "idf.py").write_text(self.IDF)
        (bin_dir / "idf.py").chmod(0o755)
        (bin_dir / "python3").write_text(f'#!/bin/sh\nexec "{sys.executable}" "$@"\n')
        (bin_dir / "python3").chmod(0o755)
        self.env = {"PATH": f"{bin_dir}:{os.environ['PATH']}", "HOME": str(self.tmp)}

    def build(self, dram1_bytes):
        map_file = self.tmp / "fake.map"
        map_file.write_text(p4_map(0x2BBD0, 0x60000, iram=96384, dram0=66984,
                                   dram1=dram1_bytes))
        return subprocess.run(["bash", str(self.root / "tools" / "muse" / "board.sh"),
                               "build", "aidol-p4"], cwd=self.tmp,
                              env={**self.env, "MAP_FILE": str(map_file)},
                              capture_output=True, text=True)

    def test_an_over_budget_build_fails(self):
        p = self.build(300000)   # (96384+66984+300000)/572368 = 80.96% > 75
        self.assertEqual(p.returncode, 1, p.stdout + p.stderr)
        self.assertIn("Internal SRAM:", p.stdout)
        self.assertIn("FAIL", p.stdout)

    def test_a_passing_build_prints_both_gates_and_exits_0(self):
        p = self.build(0)   # the real AIDOL release statics: 28.54%
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn("Internal SRAM: 163368/572368 bytes (28.54%)", p.stdout)
        self.assertIn("PSRAM:", p.stdout)
        self.assertIn("Flash size:", p.stdout)


if __name__ == "__main__":
    unittest.main()