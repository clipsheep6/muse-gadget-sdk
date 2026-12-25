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

"""Build-time internal-RAM budget gate (CODING_STANDARDS "Memory placement").

Checks used internal DIRAM (IRAM .text/.vectors + DRAM .data/.bss) in a
build's muse-gadget.map against the chip's internal SRAM budget, through
esp_idf_size. The 216 DMA crisis (wiki/memory-dma-budget.md) showed static
usage creeping up while runtime DMA exhaustion crashed the device: this gate
catches the static creep at build time. It cannot see runtime DMA allocation
(I2S/LCD/Wi-Fi/BLE allocate from the heap) — pair it with the board's boot DMA
probe (board_waveshare_s3_216.c dma_probe).

    tools/check_memory_budget.py BUILD_DIR [--archives] [--strict]

BUILD_DIR is a build directory holding muse-gadget.map (or a .map path
directly). Needs ESP-IDF's python (esp_idf_size): `. /home/butter/muse/env.sh`
first, or run it through tools/muse/board.sh build, which hooks it after a
successful S3 build.

Thresholds: used DIRAM > 60% WARN, > 75% FAIL. Override with --warn-pct /
--fail-pct or MUSE_DIRAM_WARN_PCT / MUSE_DIRAM_FAIL_PCT. Exit: 0 pass, 1 warn
with --strict (or MUSE_DIRAM_STRICT=1), 2 fail or check error (fail closed).
--archives adds the per-component internal breakdown (top --top by DIRAM),
so a regression in one module is visible.
"""

import argparse
import csv
import io
import json
import os
import re
import subprocess
import sys

ANSI = re.compile(r"\x1b\[[0-9;]*m")


def die(msg):
    print(f"check_memory_budget: {msg}", file=sys.stderr)
    sys.exit(2)


def run_size(map_path, *extra):
    """esp_idf_size with this interpreter; color off (rich honors FORCE_COLOR
    from the shell even redirected, so strip ANSI regardless)."""
    env = dict(os.environ, NO_COLOR="1", TERM="dumb")
    env.pop("FORCE_COLOR", None)
    env.pop("CLICOLOR_FORCE", None)
    try:
        p = subprocess.run([sys.executable, "-m", "esp_idf_size", *extra, map_path],
                           capture_output=True, text=True, env=env)
    except OSError as e:
        die(f"cannot run esp_idf_size: {e}")
    if p.returncode != 0:
        die("esp_idf_size failed (source env.sh for ESP-IDF's python?):\n"
            + ANSI.sub("", p.stderr or p.stdout).strip())
    return ANSI.sub("", p.stdout)


def diram_usage(map_path, total_override):
    layout = json.loads(run_size(map_path, "--format", "json2"))["layout"]
    by_name = {e["name"]: e for e in layout}
    if "DIRAM" in by_name:                      # esp32s3/c6: one internal SRAM region
        e = by_name["DIRAM"]
        used, total = e["used"], e["total"]
    elif "DRAM" in by_name and "IRAM" in by_name:   # classic esp32: two regions
        used = by_name["DRAM"]["used"] + by_name["IRAM"]["used"]
        total = by_name["DRAM"]["total"] + by_name["IRAM"]["total"]
    else:
        die("no DIRAM/DRAM+IRAM in map summary; unsupported target")
    if total_override:
        total = total_override
    if total <= 0:
        die("map reports no internal SRAM total; pass --total BYTES")
    return used, total


def print_archives(map_path, top):
    # Positional parse: section names (.bss/.data/.text) repeat under each
    # region, so a name-keyed dict would keep the last region's column.
    rows = list(csv.reader(io.StringIO(run_size(map_path, "--format", "csv", "--archives"))))
    if not rows or "DIRAM" not in rows[0]:
        print("\n(per-archive breakdown unavailable for this target)")
        return
    head = rows[0]
    i = head.index("DIRAM")
    parts = {}
    for j in range(i + 1, len(head)):
        if not head[j].startswith("."):
            break
        parts[head[j]] = j
    recs = [(r[0], int(r[i]), {k: int(r[j]) for k, j in parts.items()})
            for r in rows[1:] if len(r) == len(head) and int(r[i]) > 0]
    recs.sort(key=lambda r: r[1], reverse=True)
    cols = [c for c in (".bss", ".data", ".text") if c in parts]
    print(f"\nPer-component internal DIRAM (top {min(top, len(recs))} of {len(recs)}):")
    print(f"  {'archive':<44} {'DIRAM':>8}" + "".join(f"{c:>8}" for c in cols))
    for name, diram, p in recs[:top]:
        print(f"  {name:<44} {diram:>8}" + "".join(f"{p[c]:>8}" for c in cols))


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("build", help="build directory with muse-gadget.map, or a .map path")
    ap.add_argument("--warn-pct", type=float,
                    default=float(os.environ.get("MUSE_DIRAM_WARN_PCT", "60")))
    ap.add_argument("--fail-pct", type=float,
                    default=float(os.environ.get("MUSE_DIRAM_FAIL_PCT", "75")))
    ap.add_argument("--strict", action="store_true",
                    default=os.environ.get("MUSE_DIRAM_STRICT", "") == "1",
                    help="exit 1 on WARN too")
    ap.add_argument("--total", type=int, default=0, help="override the internal SRAM budget (bytes)")
    ap.add_argument("--archives", action="store_true", help="per-component internal breakdown")
    ap.add_argument("--top", type=int, default=15, help="archives to list (default 15)")
    args = ap.parse_args()
    if not 0 < args.warn_pct <= args.fail_pct <= 100:
        ap.error("need 0 < warn-pct <= fail-pct <= 100")

    map_path = args.build
    if os.path.isdir(map_path):
        map_path = os.path.join(map_path, "muse-gadget.map")
    if not os.path.isfile(map_path):
        die(f"no map at {map_path} (build first)")

    used, total = diram_usage(map_path, args.total)
    pct = used * 100.0 / total
    verdict = "FAIL" if pct > args.fail_pct else "WARN" if pct > args.warn_pct else "PASS"
    print(f"Internal DIRAM: {used}/{total} bytes used ({pct:.2f}%)  "
          f"[warn >{args.warn_pct:g}%, fail >{args.fail_pct:g}%]  {verdict}")
    print(f"map: {map_path}")
    if verdict != "PASS":
        print("Static internal RAM over budget: move task-only statics/buffers to PSRAM "
              "(linker.lf / MUSE_BIG_CAPS), or trim. Runtime DMA needs headroom on top "
              "(boot DMA probe); this check alone cannot see it.")
    if args.archives:
        print_archives(map_path, args.top)
    if verdict == "FAIL":
        return 2
    if verdict == "WARN" and args.strict:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())