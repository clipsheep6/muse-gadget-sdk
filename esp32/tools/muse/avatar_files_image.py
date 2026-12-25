#!/usr/bin/env python3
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
