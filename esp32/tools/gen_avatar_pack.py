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

"""Build a MAVPK01 avatar clip pack from per-state MP4 files.

Follows tools/gen_happy_anim.py's precedent (a generator for a bundled
avatar asset). Each state clip is re-encoded to constrained-baseline H.264
(the original black-background MP4s are High profile, which tinyh264 does not decode)
and written as Annex-B access units, the same framing -bsf:v h264_mp4toannexb
produces on a copy pass. x264's aud=1 prefixes every access unit with an AUD
NAL; a stream without one gets 00 00 00 01 09 F0 inserted at each access-unit
start. The pack layout matches muse_avatar_pack_parse exactly: 64-byte
header, per-clip entries, per-frame len/CRC, CRC32 throughout.

State files (native black masters):
  idle-connecting-black.mp4     -> MUSE_CLIP_IDLE     (loops)
  waking-black.mp4              -> MUSE_CLIP_WAKING   (one-shot, falls back to idle)
  working-7x12-black.mp4             -> MUSE_CLIP_WORKING  (loops)
  making-something-black.mp4    -> MUSE_CLIP_MAKING   (loops)
  working-waiting-black.mp4     -> MUSE_CLIP_WAITING  (loops)

Usage:
  gen_avatar_pack.py --input-dir /home/butter/muse/device-backlog/muse-animation/ --output ../avatar/potato_pack.dat \
      [--edge 192] [--fps 12] [--crf 23] [--source muse-potato-builtin-v1]

Requires ffmpeg with libx264. Scratch stays beside the output (or --workdir),
never in a system temp directory.
"""
import argparse
import json
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import zlib

MAX_PACK = 1024 * 1024
FRAME_MAX = 32768
HEADER = struct.Struct('<8sIHHHHII32sI')   # magic size w h fps count coverage crc source crc
CLIP = struct.Struct('<HHIII')             # kind flags frames bytes crc
FRAME = struct.Struct('<II')               # len crc
AUD = b'\x00\x00\x00\x01\x09\xf0'

# kind index -> (accepted file names, loop flag)
STATES = {
    0: (('idle-connecting-black.mp4', 'idle-black.mp4'), True),
    1: (('waking-black.mp4',), False),
    2: (('working-7x12-black.mp4',), True),
    3: (('making-something-black.mp4', 'making-black.mp4'), True),
    4: (('working-waiting-black.mp4', 'waiting-black.mp4'), True),
}


def split_units(data):
    """Split an Annex-B elementary stream into AUD-prefixed access units."""
    nals = list(re.finditer(b'\x00\x00(?:\x00)?\x01', data))
    if not nals or nals[0].start() != 0:
        raise ValueError('Expected an Annex-B H.264 stream')
    aud = [m.start() for m in nals if m.end() < len(data) and data[m.end()] & 31 == 9]
    if aud:
        if aud[0] != 0:
            raise ValueError('First access unit must start with an AUD')
        units = [data[a:b] for a, b in zip(aud, aud[1:] + [len(data)])]
        # Normalize a three-byte prefix so the firmware sees one format.
        units = [b'\x00' + u if u.startswith(b'\x00\x00\x01') else u for u in units]
    else:
        # No AUD from the encoder: one access unit per VCL NAL (the converter
        # emits single-slice pictures), parameter sets attached to the next one.
        units, pending, cur = [], b'', None
        for i, m in enumerate(nals):
            end = nals[i + 1].start() if i + 1 < len(nals) else len(data)
            nal = data[m.start():end]
            if data[m.end()] & 31 in (1, 5):
                if cur is not None:
                    units.append(cur)
                cur, pending = AUD + pending + nal, b''
            elif cur is None:
                pending += nal
            else:
                cur += nal
        if cur is not None:
            units.append(cur)
        if pending:
            raise ValueError('Trailing non-VCL NALs without an access unit')
    u0 = units[0]
    first = {u0[m.end()] & 31 for m in re.finditer(b'\x00\x00(?:\x00)?\x01', u0)}
    if not {5, 7, 8}.issubset(first):
        raise ValueError('First access unit must carry SPS, PPS and IDR')
    if not 1 <= len(units) <= 240 or any(not 6 <= len(u) <= FRAME_MAX for u in units):
        raise ValueError('Frame count or access-unit size exceeds firmware bounds')
    return units


def convert_clip(path, workdir, edge, fps, crf, ffmpeg):
    output = Path(workdir) / (Path(path).stem + '.h264')
    filters = f"fps={fps},crop='min(iw,ih)':'min(iw,ih)',scale={edge}:{edge}:flags=lanczos+accurate_rnd,setsar=1"
    # The close-ups end mid-body. Blend only the cropped edges into the panel.
    if Path(path).name.startswith(('idle-', 'waking-')):
        ramp = 'clip((0.98-Y/H)*6,0,1)'
        if Path(path).name.startswith('idle-'):
            ramp += '*clip((min(X,W-1-X)/W-0.01)*14,0,1)'
        filters += f",geq=lum='16+(lum(X,Y)-16)*{ramp}':cb='128+(cb(X,Y)-128)*{ramp}':cr='128+(cr(X,Y)-128)*{ramp}'"
    subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-y', '-i', str(path),
        '-map', '0:v:0', '-an', '-sn', '-dn', '-t', '20', '-frames:v', '240',
        # Center-crop square first (portrait sources), then scale to the edge.
        '-vf', filters,
        '-c:v', 'libx264', '-profile:v', 'baseline', '-level:v', '2.0',
        '-pix_fmt', 'yuv420p', '-preset', 'medium', '-crf', str(crf),
        '-maxrate', '400k', '-bufsize', '400k',
        '-x264-params', 'aud=1:repeat-headers=1:ref=1:bframes=0:cabac=0:keyint=240:min-keyint=240:scenecut=0:open-gop=0',
        '-f', 'h264', str(output)], check=True, timeout=180, capture_output=True)
    return split_units(output.read_bytes())


def make_pack(source, clips, edge, fps):
    """clips: {kind index: (units, loop)}. Byte layout per muse_avatar_pack_parse."""
    if len(source) != 32 or not clips or 0 not in clips:
        raise ValueError('Pack needs a 32-byte source identity and an idle clip')
    if not 16 <= edge <= 240 or edge % 16 or not 1 <= fps <= 24:
        raise ValueError('Unsupported dimensions or frame rate')
    payload = bytearray()
    mask = 0
    for kind, (units, loop) in sorted(clips.items()):
        if kind >= 6 or not 1 <= len(units) <= 240 or any(not 6 <= len(u) <= FRAME_MAX for u in units):
            raise ValueError('Clip kind or frame bounds exceeded')
        if kind == 0 and not loop:
            raise ValueError('The idle clip must loop')
        body = b''.join(FRAME.pack(len(u), zlib.crc32(u)) + u for u in units)
        payload.extend(CLIP.pack(kind, int(loop), len(units), len(body), zlib.crc32(body)))
        payload.extend(body)
        mask |= 1 << kind
    size = HEADER.size + len(payload)
    if size > MAX_PACK:
        raise ValueError('Pack exceeds 1 MiB; lower resolution, fps or quality')
    header = HEADER.pack(b'MAVPK01\0', size, edge, edge, fps, len(clips), mask,
                         zlib.crc32(payload), source, 0)
    return header[:-4] + struct.pack('<I', zlib.crc32(header[:-4])) + payload


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--input-dir', required=True, help='directory holding the state MP4 files')
    parser.add_argument('--output', required=True, help='pack file to write (.dat)')
    parser.add_argument('--edge', type=int, default=192, help='square edge, 16..240, multiple of 16 (default 192)')
    parser.add_argument('--fps', type=int, default=12, help='source timeline rate, 1..24 (default 12)')
    parser.add_argument('--crf', type=int, default=23, help='H.264 quality, 16..32; lower is sharper (default 23)')
    parser.add_argument('--source', default='muse-potato-builtin-v1',
                        help='source[32] identity, ASCII up to 32 bytes, zero-padded (default: the builtin potato identity)')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--workdir', help='scratch directory (default: beside the output)')
    args = parser.parse_args()
    if not 16 <= args.edge <= 240 or args.edge % 16 or not 1 <= args.fps <= 24 or not 16 <= args.crf <= 32:
        parser.error('edge must be 16..240 and a multiple of 16, fps 1..24, crf 16..32')
    identity = args.source.encode('ascii')
    if len(identity) > 32:
        parser.error('--source must be at most 32 ASCII bytes')
    source = identity.ljust(32, b'\0')
    directory = Path(args.input_dir)
    output = Path(args.output)
    output.parent.mkdir(parents=True, exist_ok=True)
    workdir = Path(args.workdir) if args.workdir else output.parent
    workdir.mkdir(parents=True, exist_ok=True)
    clips, summary = {}, {}
    with tempfile.TemporaryDirectory(prefix='gen-avatar-pack-', dir=workdir) as tmp:
        for kind, (names, loop) in STATES.items():
            path = next((directory / n for n in names if (directory / n).exists()), None)
            if path is None:
                continue
            units = convert_clip(path, tmp, args.edge, args.fps, args.crf, args.ffmpeg)
            clips[kind] = (units, loop)
            summary[names[0]] = {'kind': kind, 'frames': len(units),
                                 'bytes': sum(len(u) for u in units), 'loop': loop}
    if 0 not in clips:
        parser.error('no idle clip (idle-connecting-black.mp4 or idle-black.mp4) in --input-dir')
    pack = make_pack(source, clips, args.edge, args.fps)
    output.write_bytes(pack)
    print(json.dumps({'pack_bytes': len(pack), 'edge': args.edge, 'fps': args.fps,
                      'crf': args.crf, 'source': args.source, 'clips': summary}, indent=2))


if __name__ == '__main__':
    main()