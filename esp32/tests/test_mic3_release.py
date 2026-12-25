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
"""Check production board defaults and inspect a built ESP-IDF release."""
import argparse
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]


class Release(unittest.TestCase):
    def test_default(self):
        for board in ('waveshare-s3-216', 'aidol-p4'):
            profile = ROOT / 'devices' / ('sdkconfig.muse-' + board)
            if profile.exists():
                self.assertIn('CONFIG_MUSE_216_AEC_FRONTEND=y', profile.read_text().splitlines())

    def test_direct(self):
        src = (ROOT / 'components/muse/boards/s3_216_afe.c').read_text()
        self.assertIn('aec_process(', src)
        self.assertNotIn('afe_config_init(', src)


def verify(build):
    cfg = (build / 'sdkconfig').read_text().splitlines()
    for key in ('MUSE_216_AEC_FRONTEND', 'MUSE_REALTIME_VOICE', 'MUSE_TTS_EDGE', 'MUSE_UI_LANG_ZH'):
        if f'CONFIG_{key}=y' not in cfg:
            raise SystemExit(f'{key} missing in release')
    if 'CONFIG_MUSE_LOCAL_TEST=y' in cfg:
        raise SystemExit('Expected release build')
    linked = (build / 'muse-gadget.map').read_text().split('Linker script and memory map')[-1]
    for name in ('s3_216_afe_init', 'aec_process', 's3_216_afe_mic_read'):
        if not re.search(r'0x[0-9a-f]+\s+' + name + r'\b', linked):
            raise SystemExit(f'{name} missing from linked image')
    if re.search(r'0x[0-9a-f]+\s+0x[1-9a-f][0-9a-f]*\s+.*lib(?:espressif__esp-dl|wakenet|nsnet|vadnet|esp_audio_front_end)\.a\(', linked):
        raise SystemExit('Unexpected full voice frontend or model runtime')
    print('Verified MIC3 release:', build, (build / 'muse-gadget.bin').stat().st_size)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('build', type=Path, nargs='?')
    args = parser.parse_args()
    if args.build:
        verify(args.build)
    else:
        unittest.main()
