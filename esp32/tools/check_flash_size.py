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

"""Build-time flash-size gate.

Checks the app binary a board.sh build produced (muse-gadget.bin, the image
board.sh flashes) against its app slot in the board's partition table. The
table is the build sdkconfig's CONFIG_PARTITION_TABLE_CUSTOM_FILENAME, relative
to the project root. The slot is ota_0 when the table has one (the OTA slot
Muse writes on the S3/P4 profile tables), else the factory app partition.

Thresholds: app >= 90% of the slot WARN, >= 98% FAIL (exit 2, blocks the build
and flash), app larger than the slot HARD FAIL (exit 2). Override with
--warn-pct / --fail-pct or MUSE_FLASH_SIZE_WARN_PCT /
MUSE_FLASH_SIZE_FAIL_PCT.

    tools/check_flash_size.py BUILD_DIR [--root ROOT] [--warn-pct 90] [--fail-pct 98]
"""

import argparse
import csv
import os
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def die(msg):
    print(f"check_flash_size: {msg}", file=sys.stderr)
    sys.exit(2)


def parse_size(text):
    m = re.fullmatch(r"\s*(0x[0-9a-f]+|\d+)\s*([km]i?b?|b)?\s*", text.lower())
    if not m:
        die(f"cannot parse partition size {text!r}")
    digits, suffix = m.groups()
    value = int(digits, 16) if digits.lower().startswith("0x") else int(digits, 10)
    suffix = suffix or ""
    if suffix.startswith("m"):
        value *= 1024 * 1024
    elif suffix.startswith("k"):
        value *= 1024
    if value <= 0:
        die(f"partition size {text!r} is not positive")
    return value


def app_slot(parts_path):
    rows = []
    with parts_path.open(newline="") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            fields = [x.strip() for x in next(csv.reader([line]))]
            if len(fields) >= 5:
                rows.append((fields[0], fields[1].lower(), fields[2].lower(),
                             fields[3], fields[4]))
    apps = [r for r in rows if r[1] == "app"]
    slots = [r for r in apps if r[2] == "ota_0"]
    if not slots:
        slots = [r for r in apps if r[2] == "factory"]
    if not slots and len(apps) == 1:
        slots = apps
    if len(slots) != 1:
        names = ", ".join(f"{r[0]}({r[1]},{r[2]})" for r in apps) or "none"
        die(f"need one app slot (ota_0 or factory) in {parts_path}; app partitions: {names}")
    name, _type, subtype, _offset, size = slots[0]
    return name, subtype, parse_size(size)


def sdkconfig_filename(path):
    key = "CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="
    for line in path.read_text().splitlines():
        if line.startswith(key):
            value = line[len(key):].strip()
            if len(value) >= 2 and value[0] == value[-1] == '"':
                value = value[1:-1]
            return value
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("build", help="build directory with muse-gadget.bin and sdkconfig")
    ap.add_argument("--root", type=Path, default=ROOT,
                    help="project root for a relative partition table filename")
    ap.add_argument("--warn-pct", type=float,
                    default=float(os.environ.get("MUSE_FLASH_SIZE_WARN_PCT", "90")))
    ap.add_argument("--fail-pct", type=float,
                    default=float(os.environ.get("MUSE_FLASH_SIZE_FAIL_PCT", "98")))
    args = ap.parse_args()
    if not 0 < args.warn_pct <= args.fail_pct <= 100:
        ap.error("need 0 < warn-pct <= fail-pct <= 100")

    build = Path(args.build)
    app_bin = build / "muse-gadget.bin"
    if not app_bin.is_file():
        die(f"no app binary at {app_bin} (build first)")
    sdkconfig = build / "sdkconfig"
    if not sdkconfig.is_file():
        die(f"no build sdkconfig at {sdkconfig} (build first)")
    parts_name = sdkconfig_filename(sdkconfig)
    if not parts_name:
        die(f"no CONFIG_PARTITION_TABLE_CUSTOM_FILENAME in {sdkconfig}")
    parts_path = Path(parts_name)
    if not parts_path.is_absolute():
        parts_path = args.root / parts_path
    if not parts_path.is_file():
        die(f"no partition table at {parts_path} (from {sdkconfig})")

    slot_name, slot_subtype, slot = app_slot(parts_path)
    app = app_bin.stat().st_size
    pct = app * 100.0 / slot
    free = slot - app
    head = (f"Flash size: {app_bin} {app} bytes / {slot_name} ({slot_subtype}) "
            f"{slot} bytes: {pct:.2f}% used, {free} bytes free "
            f"[warn >={args.warn_pct:g}%, fail >={args.fail_pct:g}%]")
    print(f"slot: {slot_name} ({slot_subtype}) in {parts_path}")
    if app > slot:
        print(f"{head}  HARD FAIL: over the slot by {-free} bytes; flashing blocked")
        return 2
    if pct >= args.fail_pct:
        print(f"{head}  FAIL: at or above {args.fail_pct:g}% of the slot; flashing blocked")
        return 2
    if pct >= args.warn_pct:
        print(f"{head}  WARN")
        return 0
    print(f"{head}  PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())