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

"""TTS policy under ASan/UBSan: Auto/B/A resolution by the cached account
capability, the realtime-call gate's outcome wiring (404 / live / other),
the notice gate, the provider registry, the keyed providers' NVS key store
and the automatic fallback switch (d83). Builds the real policy and key
store sources against host fakes, with and without CONFIG_MUSE_REALTIME_VOICE."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]


class MuseTtsPolicy(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        muse = ROOT / 'components/muse'
        flags = [*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-g', '-O1',
                 '-Wall', '-Wextra', '-Werror', *sanitizer_flags(),
                 '-include', str(ROOT / 'tests/host_compat.h'),
                 '-I', str(ROOT / 'tests/tts_policy_fakes'), '-I', str(muse)]
        cls.binaries = {}
        for realtime in (1, 0):
            binary = Path(cls.tmp.name) / f'policy{realtime}'
            command = [*flags, f'-DMUSE_TEST_REALTIME={realtime}',
                       str(ROOT / 'tests/muse_tts_policy_harness.c'),
                       str(muse / 'muse_tts_policy.c'), str(muse / 'muse_tts_key.c'),
                       '-o', str(binary)]
            result = subprocess.run(command, capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
            cls.binaries[realtime] = binary

    def run_case(self, realtime, case):
        result = subprocess.run([str(self.binaries[realtime]), str(case)], capture_output=True, text=True,
                                env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:halt_on_error=1',
                                     'UBSAN_OPTIONS': 'halt_on_error=1'}, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_defaults_auto_probes_and_edge_is_registered(self):
        self.run_case(1, 0)

    def test_404_caches_rejection_once_and_auto_falls_back(self):
        self.run_case(1, 1)

    def test_live_call_caches_allowed_once(self):
        self.run_case(1, 2)

    def test_non_404_failures_are_not_capability_verdicts(self):
        self.run_case(1, 3)

    def test_manual_override_force_b_skips_probe_force_a_attempts(self):
        self.run_case(1, 4)

    def test_reselecting_auto_rearms_a_stale_rejection(self):
        self.run_case(1, 5)

    def test_registry_dispatches_ops_and_voice(self):
        self.run_case(1, 6)

    def test_notice_gate_blocks_until_acknowledged(self):
        self.run_case(1, 7)

    def test_fallback_inherits_authorization(self):
        self.run_case(1, 8)

    def test_preferences_persist(self):
        self.run_case(1, 9)

    def test_voice_catalogs_per_provider_and_switch_resets(self):
        self.run_case(1, 11)
        self.run_case(0, 11)

    def test_provider_without_catalog_keeps_any_voice(self):
        self.run_case(1, 12)

    def test_key_store_per_provider_nvs_keys_and_clearing(self):
        self.run_case(1, 13)
        self.run_case(0, 13)

    def test_start_failures_auto_switch_to_fallback_inheriting_authorization(self):
        self.run_case(1, 14)

    def test_failed_counts_once_done_resets_and_cancel_is_not_a_failure(self):
        self.run_case(1, 15)

    def test_no_fallback_configured_never_switches(self):
        self.run_case(1, 16)

    def test_keyed_provider_silent_until_key_set_and_missing_key_falls_back(self):
        self.run_case(1, 17)

    def test_autofb_toggle_gates_the_switch_default_on(self):
        self.run_case(1, 18)

    def test_without_realtime_calls_auto_is_always_b(self):
        self.run_case(0, 0)
        self.run_case(0, 4)
        self.run_case(0, 10)


if __name__ == '__main__':
    unittest.main()