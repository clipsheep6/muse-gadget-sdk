#!/usr/bin/env python3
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
"""Create a fresh LittleFS image for initial provisioning only. Never flash automatically.

Install the littlefs-python version pinned by joltwallet__littlefs. Supply the
files partition size in bytes from the target board and a new output filename.
"""
import argparse
from pathlib import Path
from littlefs import LittleFS


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('--size', required=True, type=lambda value: int(value, 0))
    args = parser.parse_args()
    pack = (Path(__file__).resolve().parents[2] / 'avatar/potato_pack.dat').read_bytes()
    if args.size % 4096 or args.size < len(pack) + 16384:
        parser.error('files partition must fit the pack and use whole 4096-byte blocks')
    fs = LittleFS(block_size=4096, block_count=args.size // 4096, name_max=64)
    with fs.open('/potato_pack.dat', 'wb') as dst:
        dst.write(pack)
    fs.unmount()
    fs.mount()
    with fs.open('/potato_pack.dat', 'rb') as src:
        if src.read() != pack:
            raise RuntimeError('avatar image verification failed')
    fs.unmount()
    with args.output.open('xb') as out:
        out.write(fs.context.buffer)


if __name__ == '__main__':
    main()
