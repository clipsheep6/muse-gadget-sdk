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

"""Headless checks for the product status bar harness (status_bar_harness.c):
deterministic frames at 480 square and 360 round, a lit status row, red pixels
on low battery and no amber triangle on an unknown gauge. With --out-dir the
PPMs land there (and convert to PNG when Pillow is available) for review."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

SCENES = ("normal", "low", "charging", "full", "unknown", "usb", "offline")


def run(binary: Path, w: int, h: int, round_: int, shots: Path) -> None:
    proc = subprocess.run(
        [str(binary), str(w), str(h), str(round_), str(shots)],
        env={**os.environ, "SDL_VIDEODRIVER": "dummy", "SDL_AUDIODRIVER": "dummy"},
        text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30,
    )
    assert proc.returncode == 0, f"{w}x{h}:\n{proc.stdout}\n{proc.stderr}"


def read_ppm(path: Path, w: int, h: int) -> bytes:
    raw = path.read_bytes()
    header = f"P6\n{w} {h}\n255\n".encode()
    assert raw.startswith(header), f"{path}: wrong PPM header"
    pixels = raw[len(header):]
    assert len(pixels) == w * h * 3, f"{path}: truncated framebuffer"
    return pixels


def row_pixels(pixels: bytes, w: int, y0: int, y1: int):
    for y in range(y0, y1):
        for x in range(w):
            i = (y * w + x) * 3
            yield pixels[i], pixels[i + 1], pixels[i + 2]


def check_panel(binary: Path, w: int, h: int, round_: int, shots: Path) -> None:
    run(binary, w, h, round_, shots)
    y0 = 20 if round_ else 12
    frames = {}
    for scene in SCENES:
        path = shots / f"status-{w}-{scene}.ppm"
        pixels = read_ppm(path, w, h)
        assert len(set(pixels)) > 8, f"{path}: framebuffer has too few colours"
        lit = sum(1 for r, g, b in row_pixels(pixels, w, y0, y0 + 25) if max(r, g, b) > 24)
        assert lit > 50, f"{path}: status row is blank ({lit} lit pixels)"
        frames[scene] = pixels
    # Low battery draws the danger red (0xFF9D99); unknown never the amber
    # warning triangle (0xFFCC72) — its outline is neutral dim gray.
    red = sum(1 for r, g, b in row_pixels(frames["low"], w, y0, y0 + 25)
              if r >= 200 and r - g >= 40 and r - b >= 40)
    assert red > 0, f"{w}x{h}: low battery drew no red pixels"
    amber = sum(1 for r, g, b in row_pixels(frames["unknown"], w, y0, y0 + 25)
                if r >= 200 and g >= 180 and b <= 160)
    assert amber == 0, f"{w}x{h}: unknown battery drew {amber} amber pixels"
    # Deterministic: a second run draws the same frames.
    again = shots / "again"
    again.mkdir(exist_ok=True)
    run(binary, w, h, round_, again)
    for scene in SCENES:
        assert read_ppm(again / f"status-{w}-{scene}.ppm", w, h) == frames[scene], \
            f"{w}x{h} {scene}: framebuffer is not deterministic"


def to_png(shots: Path) -> None:
    try:
        from PIL import Image
    except ImportError:
        return   # PPMs stand on their own; PNG is a review convenience
    for ppm in shots.glob("status-*.ppm"):
        with Image.open(ppm) as im:
            im.save(ppm.with_suffix(".png"))


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--out-dir", type=Path, default=None)
    args = parser.parse_args()
    binary = args.binary.resolve()
    assert binary.is_file(), binary

    if args.out_dir:
        shots = args.out_dir.resolve()
        shots.mkdir(parents=True, exist_ok=True)
        check_panel(binary, 480, 480, 0, shots)
        check_panel(binary, 360, 360, 1, shots)
        to_png(shots)
        print(f"screenshots: {shots}")
    else:
        with tempfile.TemporaryDirectory(prefix="muse-status-bar-test-") as tmp:
            check_panel(binary, 480, 480, 0, Path(tmp))
            check_panel(binary, 360, 360, 1, Path(tmp))
    print("status bar host checks ok (480 square, 360 round)")


if __name__ == "__main__":
    main()