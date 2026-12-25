# Copyright (c) Meta Platforms, Inc. and affiliates.
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""The potato built-in pack and its converter, through the production parser.

Feeds avatar/potato_pack.dat (tools/gen_avatar_pack.py output) to
muse_avatar_pack_parse with the built-in source identity, walks every clip's
frames, and decodes them with the real tinyh264 decoder. A converter round
trip on synthetic inputs proves the tool's byte layout independently of the
committed asset. Follows test_avatar_clips.py's harness pattern.
"""
import importlib.util
import os
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'
PACK = ROOT / 'avatar/potato_pack.dat'
TOOL = ROOT / 'tools/gen_avatar_pack.py'
SOURCE = b'muse-potato-builtin-v1'.ljust(32, b'\0')

spec = importlib.util.spec_from_file_location('gen_avatar_pack', TOOL)
gen = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gen)

# Parse with the built-in identity, check coverage/loops/frame walk, then
# reject a wrong identity, sampled truncations and single-bit corruptions.
HARNESS = r'''
#include "muse_avatar_pack.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void put32(unsigned char *p,uint32_t n) {for(int i=0;i<4;i++)p[i]=(unsigned char)(n>>(8*i));}
static void repair(unsigned char *p,size_t n) {
    put32(p+24,muse_avatar_pack_crc(p+64,n-64));put32(p+60,muse_avatar_pack_crc(p,60));
}
int main(int argc,char **argv) {
    assert(argc==3);FILE *f=fopen(argv[1],"rb");assert(f);fseek(f,0,SEEK_END);long length=ftell(f);rewind(f);
    assert(length>64 && length<MUSE_AVATAR_PACK_MAX);size_t n=(size_t)length;
    unsigned char *p=malloc(n),*copy=malloc(n);assert(p&&copy&&fread(p,1,n,f)==n);fclose(f);
    unsigned char key[32]={0};size_t kl=strlen(argv[2]);assert(kl<=32);memcpy(key,argv[2],kl);
    muse_avatar_pack_t pack;
    assert(muse_avatar_pack_parse(p,n,key,&pack));
    assert(pack.coverage==0x1f && pack.width==192 && pack.height==192 && pack.fps==12);
    assert(pack.clip[MUSE_CLIP_IDLE].loop && !pack.clip[MUSE_CLIP_WAKING].loop);
    assert(pack.clip[MUSE_CLIP_WORKING].loop && pack.clip[MUSE_CLIP_MAKING].loop && pack.clip[MUSE_CLIP_WAITING].loop);
    unsigned total=0;
    for(unsigned k=0;k<5;k++) {uint32_t cursor=0,len,count=0;const uint8_t *data;
        while(muse_avatar_pack_frame(&pack,k,&cursor,&data,&len)) {
            assert(len>=6 && !memcmp(data,"\0\0\0\1\11",5) && data>=p && data+len<=p+n);count++;
        }
        assert(count==pack.clip[k].frames);total+=count;
    }
    assert(total==329);
    key[0]^=1;assert(!muse_avatar_pack_parse(p,n,key,&pack));key[0]^=1;
    for(size_t i=0;i<n;i+=997)assert(!muse_avatar_pack_parse(p,i,key,&pack));
    for(size_t i=0;i<n;i+=997) {memcpy(copy,p,n);copy[i]^=0x80;assert(!muse_avatar_pack_parse(copy,n,key,&pack));}
    /* A valid-CRC one-shot idle would spin at EOF: rejected. */
    memcpy(copy,p,n);copy[66]=0;repair(copy,n);assert(!muse_avatar_pack_parse(copy,n,key,&pack));
    free(copy);free(p);puts("PASS potato pack: identity, coverage, loops, 329 frames, corruption refused");
}
'''

# Decode every clip twice (loop reset) with the production decoder wrapper.
DECODE = r'''
#include "muse_avatar_pack.h"
#include "muse_vdec.h"
#include "muse_vstream.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc,char **argv) {
    assert(argc==3);FILE *f=fopen(argv[1],"rb");assert(f);fseek(f,0,SEEK_END);size_t n=(size_t)ftell(f);rewind(f);
    unsigned char *p=malloc(n);assert(p&&fread(p,1,n,f)==n);fclose(f);
    unsigned char key[32]={0};size_t kl=strlen(argv[2]);assert(kl<=32);memcpy(key,argv[2],kl);
    muse_avatar_pack_t pack;assert(muse_avatar_pack_parse(p,n,key,&pack));unsigned total=0;
    for(unsigned k=0;k<MUSE_AVATAR_CLIPS;k++) if(pack.coverage&(1u<<k)) {
        for(int loop=0;loop<2;loop++) {
            muse_vdec_t *d=muse_vdec_open(MUSE_VIDEO_CODEC_H264,pack.width,pack.height);assert(d);muse_vdec_limit_refs(d,1);
            const uint8_t *data;uint32_t cursor=0,len,count=0;
            while(muse_avatar_pack_frame(&pack,k,&cursor,&data,&len)) {
                uint8_t *scratch=malloc(len);assert(scratch);memcpy(scratch,data,len);
                muse_pic_t pic;int rc=muse_vdec_decode(d,scratch,len,&pic);free(scratch);
                if(rc!=MUSE_VDEC_PICTURE) fprintf(stderr,"clip %u loop %d frame %u rc %d\n",k,loop,count,rc);
                assert(rc==MUSE_VDEC_PICTURE);
                assert(pic.w==pack.width && pic.h==pack.height && pic.y && pic.u && pic.v);
                if (pack.clip[k].frames > 12) {
                    assert(pic.y[0] <= 25 && pic.y[pic.w - 1] <= 25);
                }
                count++;
            }
            assert(count==pack.clip[k].frames);total+=count;muse_vdec_close(d);
        }
    }
    free(p);printf("PASS tinyh264 decoded %u potato frames including loop resets\n",total);
}
'''


class AvatarPotatoPack(unittest.TestCase):
    def compile(self, tmp, source, decoder=False):
        src = Path(tmp) / 'harness.c'
        src.write_text(source)
        exe = Path(tmp) / 'harness'
        command = [*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-O1', '-g', *sanitizer_flags(),
                   '-I', str(MUSE), '-I', str(ROOT / 'components/muse_vstream/include'),
                   '-I', str(ROOT.parent / 'xplat/tinyh264/src')]
        if decoder:
            (Path(tmp) / 'sdkconfig.h').write_text('#define CONFIG_MUSE_VIDEO_VP8 0\n')
            command += ['-I', tmp, '-w', '-fno-sanitize=shift-base',
                        str(MUSE / 'muse_vdec.c'), str(MUSE / 'muse_vdec_same.c')]
            command += [str(p) for p in sorted((ROOT.parent / 'xplat/tinyh264/src').glob('*.c'))]
        else:
            command += ['-Wall', '-Wextra', '-Werror']
        subprocess.run(command + [str(src), str(MUSE / 'muse_avatar_pack.c'), '-o', str(exe)],
                       check=True, capture_output=True)
        return exe

    def run_harness(self, exe, path, source='muse-potato-builtin-v1'):
        result = subprocess.run([str(exe), str(path), source], capture_output=True, text=True, timeout=180,
                                env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:halt_on_error=1'})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_committed_pack_parses_and_decodes(self):
        data = PACK.read_bytes()
        self.assertLess(len(data), 300000)
        self.assertEqual(data[:8], b'MAVPK01\0')
        self.assertEqual(data[28:60], SOURCE)
        self.assertEqual(struct.unpack_from('<I', data, 8)[0], len(data))
        self.assertEqual(struct.unpack_from('<HHHH', data, 12), (192, 192, 12, 5))
        self.assertEqual(struct.unpack_from('<I', data, 20)[0], 0x1f)
        with tempfile.TemporaryDirectory() as tmp:
            self.run_harness(self.compile(tmp, HARNESS), PACK)
            self.run_harness(self.compile(tmp, DECODE, decoder=True), PACK)

    def test_native_sources_only(self):
        for names, _ in gen.STATES.values():
            self.assertTrue(all(name.endswith('-black.mp4') for name in names))

    def test_converter_round_trip(self):
        if not shutil.which('ffmpeg'):
            self.skipTest('ffmpeg required for the converter round trip')
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            states = {'idle-connecting-black.mp4': '480x480', 'waking-black.mp4': '480x480',
                      'working-7x12-black.mp4': '672x1152',   # portrait: the converter center-crops square
                      'making-something-black.mp4': '480x480', 'working-waiting-black.mp4': '480x480'}
            for name, size in states.items():
                subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-f', 'lavfi',
                                '-i', 'testsrc2=size=%s:rate=24' % size, '-t', '1', '-an',
                                '-c:v', 'libx264', '-profile:v', 'high', '-pix_fmt', 'yuv420p',
                                str(directory / name)], check=True, capture_output=True)
            output = directory / 'round.mav'
            subprocess.run([sys.executable, str(TOOL), '--input-dir', str(directory),
                            '--output', str(output), '--edge', '192', '--fps', '12', '--crf', '28',
                            '--workdir', str(directory)], check=True, capture_output=True)
            data = output.read_bytes()
            self.assertEqual(data[:8], b'MAVPK01\0')
            self.assertEqual(data[28:60], SOURCE)
            self.assertEqual(struct.unpack_from('<HHHH', data, 12), (192, 192, 12, 5))
            self.assertEqual(struct.unpack_from('<I', data, 20)[0], 0x1f)
            self.run_harness(self.compile(tmp, DECODE, decoder=True), output)

    def test_pack_builder_bounds(self):
        unit = b'\x00\x00\x00\x01\x09\x10\x00\x00\x01\x65abc'
        with self.assertRaises(ValueError):   # idle must loop
            gen.make_pack(SOURCE, {0: ([unit], False)}, 192, 12)
        with self.assertRaises(ValueError):   # no idle
            gen.make_pack(SOURCE, {2: ([unit], True)}, 192, 12)
        with self.assertRaises(ValueError):   # bad identity length
            gen.make_pack(bytes(31), {0: ([unit], True)}, 192, 12)
        with self.assertRaises(ValueError):   # edge not macroblock aligned
            gen.make_pack(SOURCE, {0: ([unit], True)}, 200, 12)
        with self.assertRaises(ValueError):   # frame too large
            gen.make_pack(SOURCE, {0: ([b'\x00\x00\x00\x01\x09' + b'a' * 32768], True)}, 192, 12)
        with self.assertRaises(ValueError):   # not Annex-B
            gen.split_units(b'not h264')


if __name__ == '__main__':
    unittest.main()