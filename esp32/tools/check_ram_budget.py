#!/usr/bin/env python3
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

"""Build-time SRAM + PSRAM budget gate, straight from the linker map.

Complements check_memory_budget.py (internal DIRAM via esp_idf_size) and
check_flash_size.py (app slot). Parses muse-gadget.map itself -- no ESP-IDF
python needed -- and gates two budgets the 216 DMA crisis
(wiki/memory-dma-budget.md) showed can kill a boot:

  Internal SRAM: IRAM (.iram0.vectors/.text/.data/.bss) + DRAM
  (.dram0.data/.bss/.noinit, .dram1.* on the P4) against the usable internal
  pool the linker's Memory Configuration declares. On the S3 (and C-series)
  iram0_0_seg and dram0_0_seg are equal-length aliases of one shared pool;
  .dram0.dummy mirrors the IRAM bytes and is not counted twice. On the P4
  the pool is sram_low + sram_high (768 KB HP SRAM less ROM/cache reservations;
  the S3's 512 KB likewise nets out to the linker's dram0_0_seg length).
  Thresholds: >60% WARN, >75% FAIL (the DIRAM gate's, kept).

  PSRAM: .ext_ram.bss/.ext_ram_noinit statics plus the XIP-from-PSRAM copies
  of .flash.text / .flash.rodata when the build enables them
  (CONFIG_SPIRAM_FETCH_INSTRUCTIONS / CONFIG_SPIRAM_RODATA, or the P4's
  CONFIG_SPIRAM_FLASH_LOAD_TO_PSRAM). Each copy is rounded up to a 64 KB MMU
  page, as esp_psram allocates it. Total per board: CONFIG_SPIRAM_SIZE when
  set, else the board table (216: 8 MB octal; AIDOL P4: 32 MB hex).
  Thresholds: >70% WARN, >85% FAIL, leaving runtime heap headroom (LVGL draw
  buffers, replay/TTS rings, Wi-Fi/lwIP and task stacks live in PSRAM too).

Runtime headroom: this gate is static. It cannot see runtime DMA allocation
(I2S/LCD/Wi-Fi/BLE allocate from the internal heap) or fragmentation -- the
216 crashed at a healthy 56.75% static. The boot floor below is the largest
contiguous DMA block link sends need (DMA_BOOT_RESERVE_BYTES, muse_audio.c:
16 KiB TLS TX reserve); a healthy 216 boot measures ~22 KB free after I2S
init, the crash boot 15 bytes. --boot-log parses a captured boot log's DMA
probe lines (muse_audio / s3_216_afe "DMA free=N largest=N", the console's
"internal N free, largest N, lowest N") and warns below the floor. That is
an advisory helper, never a build failure; on-device probes remain the
authority (board dma_probe, dma_fits guards).

    tools/check_ram_budget.py BUILD_DIR [--strict] [--boot-log FILE]

BUILD_DIR holds muse-gadget.map and sdkconfig (or pass a .map path with
--sdkconfig). Overrides: --warn-pct/--fail-pct (internal),
--psram-warn-pct/--psram-fail-pct, --total/--psram-total (bytes),
--heap-floor; env MUSE_SRAM_WARN_PCT / MUSE_SRAM_FAIL_PCT /
MUSE_PSRAM_WARN_PCT / MUSE_PSRAM_FAIL_PCT / MUSE_RAM_STRICT=1.
Exit: 0 pass, 1 warn with --strict, 2 fail or check error (fail closed).
"""

import argparse
import os
import re
import sys
from pathlib import Path

# Per-board PSRAM totals where the build auto-detects the chip at runtime
# (CONFIG_SPIRAM_SIZE unset). Keyed by the board's Kconfig symbol.
BOARD_PSRAM = {
    "CONFIG_MUSE_BOARD_WAVESHARE_S3_216": 8 * 1024 * 1024,   # 8 MB octal
    "CONFIG_MUSE_BOARD_AIDOL_P4": 32 * 1024 * 1024,          # 32 MB hex
}
# Chip internal SRAM ceilings, a sanity bound on the linker-declared pool.
CHIP_SRAM = {"esp32s3": 512 * 1024, "esp32p4": 768 * 1024}
# esp_psram copies XIP code/rodata in whole MMU pages (64 KB on S3 and P4).
MMU_PAGE = 64 * 1024
# Largest contiguous internal DMA block a boot must keep free: the TLS TX
# reserve the boot DMA probe warns under (DMA_BOOT_RESERVE_BYTES, muse_audio.c).
BOOT_HEAP_FLOOR = 16 * 1024


def die(msg):
    print(f"check_ram_budget: {msg}", file=sys.stderr)
    sys.exit(2)


def parse_regions(text):
    """Memory Configuration table -> {name: (origin, length)}."""
    m = re.search(r"^Memory Configuration\s*$", text, re.M)
    if not m:
        die("no Memory Configuration in the map (not a GNU ld map?)")
    regions = {}
    for line in text[m.end():].splitlines():
        if line.startswith("Linker script and memory map"):
            break
        f = line.split()
        if len(f) >= 3 and f[0] != "Name" and f[0] != "*default*":
            try:
                regions[f[0]] = (int(f[1], 16), int(f[2], 16))
            except ValueError:
                continue
    if not regions:
        die("Memory Configuration has no regions")
    return regions


def parse_sections(text):
    """Output sections at column 0 -> [(name, address, size)]. A long name
    sits alone on its line with the address/size on the next; input sections
    are indented and ignored."""
    sections = []
    lines = text.splitlines()
    full = re.compile(r"^(\.\S+)\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)")
    name_only = re.compile(r"^(\.\S+)\s*$")
    cont = re.compile(r"^\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)")
    for i, line in enumerate(lines):
        m = full.match(line)
        if m:
            sections.append((m[1], int(m[2], 16), int(m[3], 16)))
            continue
        m = name_only.match(line)
        if m and i + 1 < len(lines):
            c = cont.match(lines[i + 1])
            if c:
                sections.append((m[1], int(c[1], 16), int(c[2], 16)))
    if not sections:
        die("no output sections in the map")
    return sections


def sdkconfig_values(path):
    vals = {}
    for line in path.read_text().splitlines():
        if "=" in line and not line.startswith("#"):
            k, v = line.split("=", 1)
            vals[k.strip()] = v.strip().strip('"')
    return vals


def in_region(addr, size, region):
    origin, length = region
    return size > 0 and origin <= addr and addr + size <= origin + length


def internal_usage(regions, sections, target):
    """(used, total, iram_bytes, dram_bytes) for the internal SRAM pool."""
    if "sram_low" in regions and "sram_high" in regions:      # ESP32-P4 HP SRAM
        windows = [regions["sram_low"], regions["sram_high"]]
        total = sum(r[1] for r in windows)
        shared = False
    elif "iram0_0_seg" in regions and "dram0_0_seg" in regions:
        iram, dram = regions["iram0_0_seg"], regions["dram0_0_seg"]
        # Equal lengths mean one shared pool seen through two bus aliases
        # (S3/C-series); the classic ESP32 has separate IRAM and DRAM pools.
        shared = iram[1] == dram[1]
        total = dram[1] if shared else iram[1] + dram[1]
        windows = [iram, dram]
    else:
        die("no internal SRAM regions (sram_low/sram_high or iram0_0_seg/"
            "dram0_0_seg) in the map; unsupported target")
    used = iram_used = dram_used = 0
    for name, addr, size in sections:
        if not any(in_region(addr, size, w) for w in windows):
            continue
        if name.endswith(".dummy"):
            continue   # address-space mirror of another region's bytes
        used += size
        if name.startswith(".iram"):
            iram_used += size
        else:
            dram_used += size
    ceiling = CHIP_SRAM.get(target)
    if ceiling and total > ceiling:
        die(f"map's internal pool {total} exceeds the {target}'s "
            f"{ceiling} B SRAM; map and config disagree")
    if used > total:
        die(f"internal statics {used} B exceed the pool {total} B; corrupt map")
    return used, total, iram_used, dram_used


def align_page(n):
    return (n + MMU_PAGE - 1) // MMU_PAGE * MMU_PAGE


def psram_usage(sections, cfg):
    """(used, detail) for PSRAM: ext statics + page-aligned XIP copies."""
    ext = sum(s for n, a, s in sections
              if n.startswith(".ext_ram") and not n.endswith(".dummy"))
    code = sum(s for n, a, s in sections if n == ".flash.text")
    rodata = sum(s for n, a, s in sections if n in
                 (".flash.rodata", ".flash.appdesc", ".flash.init_array", ".flash.tdata"))
    load_all = cfg.get("CONFIG_SPIRAM_FLASH_LOAD_TO_PSRAM") == "y"   # P4
    xip_code = align_page(code) if (load_all or
                                    cfg.get("CONFIG_SPIRAM_FETCH_INSTRUCTIONS") == "y") else 0
    xip_rodata = align_page(rodata) if (load_all or
                                        cfg.get("CONFIG_SPIRAM_RODATA") == "y") else 0
    detail = (f"static .ext_ram {ext} B; XIP code {xip_code} B + rodata "
              f"{xip_rodata} B (64K-page aligned copies)")
    return ext + xip_code + xip_rodata, detail


def verdict(pct, warn, fail):
    return "FAIL" if pct > fail else "WARN" if pct > warn else "PASS"


def boot_log_check(path, floor):
    """Advisory: the lowest internal DMA free/largest a boot log reported."""
    text = Path(path).read_text(errors="replace")
    frees, largests = [], []
    for m in re.finditer(r"DMA free=(\d+) largest=(\d+)", text):
        frees.append(int(m[1]))
        largests.append(int(m[2]))
    for m in re.finditer(r"internal (\d+) free, largest (\d+), lowest (\d+)", text):
        frees.extend((int(m[1]), int(m[3])))
        largests.append(int(m[2]))
    if not frees:
        print(f"Runtime headroom: no DMA probe lines in {path}; "
              "capture a boot log with the board's dma_probe milestones")
        return
    lo_free, lo_largest = min(frees), min(largests)
    low = lo_free < floor or lo_largest < floor
    print(f"Runtime headroom (boot log): min DMA free {lo_free} B, largest "
          f"{lo_largest} B vs {floor} B floor  {'WARN' if low else 'PASS'}")
    if low:
        print("Below the boot floor: link sends may stall and codec opens refuse "
              "(dma_fits). Move stacks/statics to PSRAM or trim internal users; "
              "fragmentation needs the on-device probe, not this static gate.")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("build", help="build directory with muse-gadget.map and sdkconfig, or a .map path")
    ap.add_argument("--sdkconfig", type=Path, help="sdkconfig path when build is a bare .map")
    ap.add_argument("--warn-pct", type=float,
                    default=float(os.environ.get("MUSE_SRAM_WARN_PCT", "60")))
    ap.add_argument("--fail-pct", type=float,
                    default=float(os.environ.get("MUSE_SRAM_FAIL_PCT", "75")))
    ap.add_argument("--psram-warn-pct", type=float,
                    default=float(os.environ.get("MUSE_PSRAM_WARN_PCT", "70")))
    ap.add_argument("--psram-fail-pct", type=float,
                    default=float(os.environ.get("MUSE_PSRAM_FAIL_PCT", "85")))
    ap.add_argument("--strict", action="store_true",
                    default=os.environ.get("MUSE_RAM_STRICT", "") == "1",
                    help="exit 1 on WARN too")
    ap.add_argument("--total", type=int, default=0, help="override the internal SRAM pool (bytes)")
    ap.add_argument("--psram-total", type=int, default=0, help="override the PSRAM total (bytes)")
    ap.add_argument("--heap-floor", type=int, default=BOOT_HEAP_FLOOR,
                    help=f"boot-log DMA free/largest floor (default {BOOT_HEAP_FLOOR})")
    ap.add_argument("--boot-log", type=Path, help="advisory boot-log headroom check (never fails the build)")
    args = ap.parse_args()
    if not 0 < args.warn_pct <= args.fail_pct <= 100:
        ap.error("need 0 < warn-pct <= fail-pct <= 100")
    if not 0 < args.psram_warn_pct <= args.psram_fail_pct <= 100:
        ap.error("need 0 < psram-warn-pct <= psram-fail-pct <= 100")

    build = Path(args.build)
    map_path = build / "muse-gadget.map" if build.is_dir() else build
    if not map_path.is_file():
        die(f"no map at {map_path} (build first)")
    sdkconfig = args.sdkconfig or (build / "sdkconfig" if build.is_dir() else None)
    if not sdkconfig or not sdkconfig.is_file():
        die(f"no build sdkconfig at {sdkconfig} (build first, or pass --sdkconfig)")
    cfg = sdkconfig_values(sdkconfig)
    target = cfg.get("CONFIG_IDF_TARGET", "")

    text = map_path.read_text(errors="replace")
    regions = parse_regions(text)
    sections = parse_sections(text)

    used, total, iram_used, dram_used = internal_usage(regions, sections, target)
    if args.total:
        total = args.total
    if total <= 0:
        die("map reports no internal SRAM total; pass --total BYTES")
    pct = used * 100.0 / total
    v_sram = verdict(pct, args.warn_pct, args.fail_pct)
    print(f"Internal SRAM: {used}/{total} bytes ({pct:.2f}%)  "
          f"[warn >{args.warn_pct:g}%, fail >{args.fail_pct:g}%]  {v_sram}")
    print(f"  IRAM {iram_used} B (.vectors/.text) + DRAM {dram_used} B "
          f"(.data/.bss/.noinit); static free {total - used} B")
    print(f"map: {map_path}")

    v_psram = "PASS"
    if cfg.get("CONFIG_SPIRAM") == "y":
        p_used, detail = psram_usage(sections, cfg)
        p_total = args.psram_total
        if not p_total:
            size = cfg.get("CONFIG_SPIRAM_SIZE", "")
            if size.lstrip("-").isdigit() and int(size) > 0:
                p_total = int(size)
        if not p_total:
            for sym, nbytes in BOARD_PSRAM.items():
                if cfg.get(sym) == "y":
                    p_total = nbytes
                    break
        if p_total:
            p_pct = p_used * 100.0 / p_total
            v_psram = verdict(p_pct, args.psram_warn_pct, args.psram_fail_pct)
            print(f"PSRAM: {p_used}/{p_total} bytes ({p_pct:.2f}%)  "
                  f"[warn >{args.psram_warn_pct:g}%, fail >{args.psram_fail_pct:g}%]  {v_psram}")
            print(f"  {detail}")
        else:
            v_psram = "WARN"
            print(f"PSRAM: {p_used} B used, total unknown (CONFIG_SPIRAM_SIZE unset, "
                  f"board not in table)  WARN; pass --psram-total BYTES to gate it")
            print(f"  {detail}")
    else:
        print("PSRAM: none (CONFIG_SPIRAM off)  SKIP")

    print(f"Runtime headroom: static free {total - used} B internal; boot DMA floor "
          f"{args.heap_floor} B. Runtime DMA (I2S/LCD/Wi-Fi/BLE) and fragmentation "
          "are invisible here: the board's boot DMA probe and dma_fits guards decide.")
    if args.boot_log:
        if not args.boot_log.is_file():
            die(f"no boot log at {args.boot_log}")
        boot_log_check(args.boot_log, args.heap_floor)

    if v_sram != "PASS" or v_psram != "PASS":
        print("Over budget: move task-only statics/buffers/stacks to PSRAM "
              "(linker.lf / MUSE_BIG_CAPS / MUSE_STACKS_IN_PSRAM), or trim.")
    if "FAIL" in (v_sram, v_psram):
        return 2
    if args.strict and "WARN" in (v_sram, v_psram):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())