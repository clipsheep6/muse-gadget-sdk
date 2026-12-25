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

"""Local per-build size trend (upstream #660's idea, no third-party service).

The four budget gates (check_memory_budget / check_ram_budget /
check_flash_size) are absolute thresholds and stay FAIL-CLOSED. They miss
sub-threshold creep: a few hundred bytes per commit, each reasonable alone,
until a board stops booting. This records every build's flash / internal
SRAM / PSRAM to a local history and prints the delta vs the previous build of
the same profile, plus a dual-board delta table so a shared-core change that
grows both boards is visible. Trend reporting is FAIL-OPEN: board.sh hooks it
after a successful build and ignores any error here; it never fails a build.

    tools/muse/size_trend.py record BUILD_DIR --board NAME [--history F] [--archives]
    tools/muse/size_trend.py report [--history F] [--boards a,b]
    tools/muse/size_trend.py self-test

History: JSONL, one record per build, default
<esp32>/build-muse-size-trend/history.jsonl (gitignored by build-*/).
MUSE_SIZE_TREND_HISTORY overrides the path (point it at device-backlog for a
shared history). MUSE_SIZE_TREND_BOARDS overrides the dual-board table's
profiles (comma-separated build-directory names; default the two product
boards: build-muse-waveshare-s3-216, build-muse-aidol-p4).

Metrics reuse the gates' own parsers (adopt, don't reinvent):
check_ram_budget.py for the map's internal SRAM and PSRAM, check_flash_size.py
for the app slot. Internal SRAM here is the same shared pool esp_idf_size
calls DIRAM on the S3/C-series, so the SRAM/DIRAM column covers both gates.
--archives adds the per-component internal breakdown (esp_idf_size --archives,
needs ESP-IDF's python; skipped fail-open when unavailable) and its delta.
Stdlib only; no network, no third party.
"""

import argparse
import csv
import io
import json
import os
import subprocess
import sys
import tempfile
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]          # the esp32 checkout dir
sys.path.insert(0, str(ROOT / "tools"))
import check_ram_budget as crb                      # noqa: E402
import check_flash_size as cfs                      # noqa: E402
import check_memory_budget as cmb                   # noqa: E402

DEFAULT_BOARDS = ["build-muse-waveshare-s3-216", "build-muse-aidol-p4"]
METRIC_KEYS = ("bin", "sram_used", "psram_used")


def default_history():
    env = os.environ.get("MUSE_SIZE_TREND_HISTORY")
    return Path(env) if env else ROOT / "build-muse-size-trend" / "history.jsonl"


def table_boards():
    env = os.environ.get("MUSE_SIZE_TREND_BOARDS")
    return [b.strip() for b in env.split(",") if b.strip()] if env else list(DEFAULT_BOARDS)


def map_metrics(text, cfg):
    """Internal SRAM/DIRAM + PSRAM from a linker map and its sdkconfig values.
    Pure (no files), so self-test can feed a synthetic map."""
    regions = crb.parse_regions(text)
    sections = crb.parse_sections(text)
    used, total, iram, dram = crb.internal_usage(
        regions, sections, cfg.get("CONFIG_IDF_TARGET", ""))
    rec = {
        # On the S3/C-series this shared pool is esp_idf_size's DIRAM; the
        # alias keeps the trend's columns aligned with both RAM gates.
        "sram_used": used, "sram_total": total,
        "sram_pct": round(used * 100.0 / total, 2),
        "diram_used": used, "diram_total": total,
        "iram_used": iram, "dram_used": dram,
    }
    if cfg.get("CONFIG_SPIRAM") == "y":
        p_used, _detail = crb.psram_usage(sections, cfg)
        p_total = 0
        size = cfg.get("CONFIG_SPIRAM_SIZE", "")
        if size.lstrip("-").isdigit() and int(size) > 0:
            p_total = int(size)
        if not p_total:
            for sym, nbytes in crb.BOARD_PSRAM.items():
                if cfg.get(sym) == "y":
                    p_total = nbytes
                    break
        rec["psram_used"] = p_used
        rec["psram_total"] = p_total or None
        rec["psram_pct"] = round(p_used * 100.0 / p_total, 2) if p_total else None
    else:
        rec["psram_used"] = 0
        rec["psram_total"] = None
        rec["psram_pct"] = None
    return rec


def build_metrics(build):
    """Metrics for a finished build directory (map + sdkconfig + app bin)."""
    build = Path(build)
    cfg = crb.sdkconfig_values(build / "sdkconfig")
    text = (build / "muse-gadget.map").read_text(errors="replace")
    rec = map_metrics(text, cfg)
    rec["bin"] = (build / "muse-gadget.bin").stat().st_size
    slot = None
    parts_name = cfs.sdkconfig_filename(build / "sdkconfig")
    if parts_name:
        parts = Path(parts_name)
        if not parts.is_absolute():
            parts = ROOT / parts
        if parts.is_file():
            _name, _subtype, slot = cfs.app_slot(parts)
    rec["slot"] = slot
    rec["flash_pct"] = round(rec["bin"] * 100.0 / slot, 2) if slot else None
    return rec


def git_rev():
    try:
        sha = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "--short", "HEAD"],
                             capture_output=True, text=True, timeout=10).stdout.strip()
        if not sha:
            return "unknown"
        dirty = subprocess.run(["git", "-C", str(ROOT), "status", "--porcelain"],
                               capture_output=True, text=True, timeout=60).stdout.strip()
        return sha + ("+dirty" if dirty else "")
    except (OSError, subprocess.SubprocessError):
        return "unknown"


def archives_breakdown(map_path, top=15):
    """Per-component internal DIRAM via esp_idf_size --archives (the same
    positional parse as check_memory_budget.print_archives). None when
    esp_idf_size is unavailable or the target has no DIRAM column."""
    try:
        out = cmb.run_size(str(map_path), "--format", "csv", "--archives")
    except SystemExit:
        return None
    rows = list(csv.reader(io.StringIO(out)))
    if not rows or "DIRAM" not in rows[0]:
        return None
    head = rows[0]
    i = head.index("DIRAM")
    recs = [(r[0], int(r[i])) for r in rows[1:]
            if len(r) == len(head) and r[i].isdigit() and int(r[i]) > 0]
    recs.sort(key=lambda r: r[1], reverse=True)
    return {name: size for name, size in recs[:top]}


def load_history(path):
    records = []
    if not Path(path).is_file():
        return records
    for line in Path(path).read_text(errors="replace").splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            records.append(json.loads(line))
        except json.JSONDecodeError:
            continue                      # a corrupt line never breaks the trend
    return records


def append_record(path, rec):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("a") as f:
        f.write(json.dumps(rec, sort_keys=True) + "\n")


def latest_by_key(records):
    """{build-dir name: (latest, previous)} — previous is the record before
    the latest for that profile, or None on its first build."""
    by_key = {}
    for rec in records:
        by_key.setdefault(rec.get("build", "?"), []).append(rec)
    return {k: (v[-1], v[-2] if len(v) >= 2 else None) for k, v in by_key.items()}


def delta(cur, prev):
    if not prev:
        return None
    out = {}
    for k in METRIC_KEYS:
        a, b = cur.get(k), prev.get(k)
        out[k] = a - b if isinstance(a, int) and isinstance(b, int) else None
    return out


def fmt_delta(d):
    if d is None:
        return "n/a"
    return f"{d:+d} B" if d else "0 B"


def fmt_pct(rec, key):
    pct = rec.get(key)
    return f"{pct:.2f}%" if isinstance(pct, (int, float)) else "n/a"


def dual_table(records, keys):
    """The dual-board delta table: latest vs previous build per profile."""
    by_key = latest_by_key(records)
    lines = ["Dual-board size delta (latest vs previous build per profile):",
             f"  {'profile':<34} {'flash B':>12} {'Δflash':>10} "
             f"{'SRAM/DIRAM':>11} {'ΔSRAM':>10} {'PSRAM':>9} {'ΔPSRAM':>10}"]
    for key in keys:
        pair = by_key.get(key)
        if not pair:
            lines.append(f"  {key:<34} {'(no build recorded)':>12}")
            continue
        cur, prev = pair
        d = delta(cur, prev) or {}
        lines.append(
            f"  {key:<34} {cur.get('bin', 0):>12} {fmt_delta(d.get('bin')):>10} "
            f"{fmt_pct(cur, 'sram_pct'):>11} {fmt_delta(d.get('sram_used')):>10} "
            f"{fmt_pct(cur, 'psram_pct'):>9} {fmt_delta(d.get('psram_used')):>10}")
    return "\n".join(lines)


def print_archives_delta(cur, prev):
    a = cur.get("archives") or {}
    b = (prev or {}).get("archives") or {}
    if not a:
        return
    print(f"  Per-component internal DIRAM (top {len(a)}):")
    rows = []
    for name, size in a.items():
        d = size - b[name] if name in b else None
        rows.append((name, size, d))
    rows.sort(key=lambda r: abs(r[2]) if r[2] is not None else r[1], reverse=True)
    for name, size, d in rows:
        print(f"    {name:<44} {size:>8} B  {fmt_delta(d) if prev else '(first)'}")
    gone = sorted(set(b) - set(a))
    if gone:
        print(f"    (no longer in top: {', '.join(gone)})")


def cmd_record(args):
    build = Path(args.build)
    rec = build_metrics(build)
    rec.update({
        "ts": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "board": args.board,
        "build": build.name,
        "git": git_rev(),
    })
    if args.archives:
        arch = archives_breakdown(build / "muse-gadget.map", args.top)
        if arch is None:
            print(">> size trend: --archives unavailable (esp_idf_size/DIRAM); skipped")
        else:
            rec["archives"] = arch
    history = Path(args.history) if args.history else default_history()
    prev = latest_by_key(load_history(history)).get(build.name, (None, None))[0]
    append_record(history, rec)
    d = delta(rec, prev)
    print(f">> size trend: {args.board} ({build.name}) @ {rec['git']}")
    flash = f"{rec['bin']} B"
    if rec.get("slot"):
        flash += f" / {rec['slot']} B slot ({fmt_pct(rec, 'flash_pct')})"
    print(f"   flash      {flash}   Δ {fmt_delta(d.get('bin') if d else None)}")
    print(f"   SRAM/DIRAM {rec['sram_used']}/{rec['sram_total']} B "
          f"({fmt_pct(rec, 'sram_pct')})   Δ {fmt_delta(d.get('sram_used') if d else None)}")
    if rec.get("psram_total"):
        print(f"   PSRAM      {rec['psram_used']}/{rec['psram_total']} B "
              f"({fmt_pct(rec, 'psram_pct')})   Δ {fmt_delta(d.get('psram_used') if d else None)}")
    else:
        print(f"   PSRAM      {rec['psram_used']} B (total unknown)")
    if prev is None:
        print("   (first build recorded for this profile: no delta yet)")
    if args.archives:
        print_archives_delta(rec, prev)
    print(dual_table(load_history(history), table_boards()))
    print(f"   history: {history}")
    return 0


def cmd_report(args):
    history = Path(args.history) if args.history else default_history()
    records = load_history(history)
    if not records:
        print(f"size trend: no history at {history}")
        return 0
    keys = [b.strip() for b in args.boards.split(",") if b.strip()] if args.boards else table_boards()
    print(dual_table(records, keys))
    print(f"history: {history} ({len(records)} records)")
    return 0


def self_test():
    failures = []
    # A synthetic S3 map: one shared 256 KiB internal pool, 4 KiB IRAM +
    # 8 KiB DRAM statics, 64 KiB ext_ram, XIP code 128 KiB + rodata 32 KiB.
    text = (
        "Memory Configuration\n\n"
        "Name             Origin             Length             Attributes\n"
        "iram0_0_seg      0x40370000         0x00040000         xr\n"
        "dram0_0_seg      0x3fc90000         0x00040000         rw\n"
        "*default*        0x00000000         0xffffffff\n\n"
        "Linker script and memory map\n\n"
        ".iram0.text     0x40370000      0x1000\n"
        ".dram0.bss      0x3fc90000      0x2000\n"
        ".ext_ram.bss    0x3c000000      0x10000\n"
        ".flash.text     0x42000000      0x20000\n"
        ".flash.rodata   0x3c010000      0x8000\n"
    )
    cfg = {"CONFIG_IDF_TARGET": "esp32s3", "CONFIG_SPIRAM": "y",
           "CONFIG_SPIRAM_SIZE": "8388608",
           "CONFIG_SPIRAM_FETCH_INSTRUCTIONS": "y", "CONFIG_SPIRAM_RODATA": "y"}
    rec = map_metrics(text, cfg)
    expect = {"sram_used": 0x3000, "sram_total": 0x40000,
              "psram_used": 0x10000 + 0x20000 + 0x10000, "psram_total": 8388608}
    for k, v in expect.items():
        if rec.get(k) != v:
            failures.append(f"map_metrics {k}={rec.get(k)}, expected {v}")
    if rec.get("diram_used") != rec.get("sram_used"):
        failures.append("DIRAM alias should equal the shared-pool SRAM used")
    # delta and table rendering on synthetic records
    a = {"build": "build-muse-waveshare-s3-216", "board": "s3-216",
         "bin": 3500000, "sram_used": 300000, "sram_pct": 57.2,
         "psram_used": 4000000, "psram_pct": 47.7}
    b = dict(a, bin=3500448, sram_used=300448, psram_used=4000000)
    d = delta(b, a)
    if d != {"bin": 448, "sram_used": 448, "psram_used": 0}:
        failures.append(f"delta wrong: {d}")
    if delta(a, None) is not None:
        failures.append("delta with no previous should be None")
    table = dual_table([a, b], DEFAULT_BOARDS)
    if "+448 B" not in table or "build-muse-aidol-p4" not in table:
        failures.append(f"dual_table missing delta/second board:\n{table}")
    if fmt_delta(0) != "0 B" or fmt_delta(None) != "n/a" or fmt_delta(-12) != "-12 B":
        failures.append("fmt_delta wrong")
    # history round-trip in a gitignored scratch dir (never /tmp)
    scratch = default_history().parent
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch) as tmp:
        hist = Path(tmp) / "history.jsonl"
        append_record(hist, a)
        append_record(hist, b)
        loaded = load_history(hist)
        if len(loaded) != 2:
            failures.append(f"history round-trip lost records: {len(loaded)}")
        pair = latest_by_key(loaded).get(a["build"])
        if not pair or pair[0]["bin"] != b["bin"] or pair[1]["bin"] != a["bin"]:
            failures.append("latest_by_key picked the wrong latest/previous")
        hist.write_text(hist.read_text() + "{corrupt\n")
        if len(load_history(hist)) != 2:
            failures.append("a corrupt history line should be skipped, not fatal")
    if failures:
        for f in failures:
            print(f"self-test FAIL: {f}", file=sys.stderr)
        return 1
    print("size_trend self-test: map parse, delta, dual-board table, history PASS")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    rec = sub.add_parser("record", help="record a build's sizes and print deltas")
    rec.add_argument("build", help="finished build directory (map, sdkconfig, muse-gadget.bin)")
    rec.add_argument("--board", required=True, help="board alias (s3-216, aidol-p4, ...)")
    rec.add_argument("--history", help="history JSONL path (default MUSE_SIZE_TREND_HISTORY "
                                       "or <esp32>/build-muse-size-trend/history.jsonl)")
    rec.add_argument("--archives", action="store_true",
                     help="per-component internal DIRAM breakdown + delta (esp_idf_size)")
    rec.add_argument("--top", type=int, default=15, help="archives to keep (default 15)")
    rec.set_defaults(func=cmd_record)
    rep = sub.add_parser("report", help="print the dual-board delta table from history")
    rep.add_argument("--history")
    rep.add_argument("--boards", help="comma-separated build-dir names for the table")
    rep.set_defaults(func=cmd_report)
    st = sub.add_parser("self-test", help="synthetic map/delta/history checks")
    st.set_defaults(func=lambda args: self_test())
    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())