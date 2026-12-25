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

"""Known-answer tests for the real Edge DRM v2 token (components/muse/
muse_tts_drm.c), which the Edge worker test stubs out. The expected tokens are
generated from the upstream reference, edge-tts 7.4.2 edge_tts/drm.py
generate_sec_ms_gec_v2(unix_s) (the hardened SHA-256 + CS64 the C ports), so the
port is checked against the algorithm it claims to implement, not a stub. Also
verifies the OOM path returns false explicitly rather than emitting an all-zero
token (a guaranteed 403 that burns the retry/fallback budget)."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'

HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "muse_tts_drm.h"

/* malloc interposition for the OOM case (linked with --wrap=malloc). */
int g_fail_malloc;
void *__real_malloc(size_t n);
void *__wrap_malloc(size_t n) { return g_fail_malloc ? NULL : __real_malloc(n); }

/* Expected tokens from edge-tts 7.4.2 edge_tts/drm.py generate_sec_ms_gec_v2. */
static const struct { uint64_t unix_s; const char *token; } VECTORS[] = {
    {0,          "52BC7A17B50DFEC9-28C4394775C8751CD2F6859C030C06DB1489ACAB3B3A7651831FC26895177ED6"},
    {1700000000, "2CD23A2CA0B2595A-F3C846C370E05F9CC83ACC5F995C5F5D87A4D0F14CE8936A0F902E64099E38A2"},
    {1700000123, "0919602B5750900A-EC9DD394F23CB5635CF62A0E8E24136DCD32B26D10C543B10082E482D7516397"},
    {1767225600, "723A6EBC411B23BB-214991EA6B1E401F3D777A699DDDEE75E29740EA7A5DCD1007366FA1090DD267"},
    {2000000000, "2D62557F1142BC5D-FD9C30C68FF194A5EE6B45FEFC5E2BA1D1239F88A90569AB55CFFFAA7799F40E"},
};

int main(int argc, char **argv) {
    assert(argc == 2);
    char tok[82];
    switch (atoi(argv[1])) {
    case 0:   /* known-answer vectors: exact match, 81 chars, returns true */
        for (size_t i = 0; i < sizeof VECTORS / sizeof VECTORS[0]; i++) {
            assert(muse_tts_drm_token(VECTORS[i].unix_s, tok));
            if (strcmp(tok, VECTORS[i].token)) {
                fprintf(stderr, "unix %llu:\n got %s\nwant %s\n",
                        (unsigned long long)VECTORS[i].unix_s, tok, VECTORS[i].token);
                assert(0);
            }
            assert(strlen(tok) == 81);
        }
        break;
    case 1:   /* OOM: explicit false, never an all-zero token */
        g_fail_malloc = 1;
        assert(!muse_tts_drm_token(1700000000, tok));
        break;
    default:
        return 2;
    }
    return 0;
}
"""


class MuseTtsDrm(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        (out / 'harness.c').write_text(HARNESS)
        cc = shlex.split(os.environ.get('CC', 'cc'))
        command = [*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O1',
                   '-I', str(MUSE), '-Wl,--wrap=malloc',
                   str(out / 'harness.c'), str(MUSE / 'muse_tts_drm.c'),
                   '-o', str(out / 'drm')]
        result = subprocess.run(command, capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'drm'

    def run_case(self, case):
        result = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_known_answer_vectors_match_the_reference(self):
        self.run_case(0)

    def test_oom_returns_false_not_a_zero_token(self):
        self.run_case(1)


if __name__ == '__main__':
    unittest.main()