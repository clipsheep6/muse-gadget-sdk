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

"""The compact speaker control (muse_ui.c): a status-row icon on every touch
panel instead of the floating circle — tap toggles the mute, a long press
shows the volume; the big-circle layout math is gone, and the row's mute
glyph is the control's own (no double mute icon)."""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"
UI = (MUSE / "muse_ui.c").read_text()


def func(name: str) -> str:
    start = UI.index(f"static void {name}(")
    end = UI.index("\n}\n", start)
    return UI[start:end]


class SpeakerIconTest(unittest.TestCase):
    def test_built_in_the_status_row_compact(self) -> None:
        build = func("build_speaker")
        self.assertIn("lv_obj_t *status", build)
        self.assertIn("make_label(status, FACE_FINE", build)   # a status-row glyph, not a 64 px circle
        self.assertIn("LV_OBJ_FLAG_CLICKABLE", build)
        self.assertIn("lv_obj_set_ext_click_area", build)
        self.assertIn("LV_EVENT_SHORT_CLICKED", build)
        self.assertIn("LV_EVENT_LONG_PRESSED", build)
        # Called from the status row's build, on both product boards' path
        # (touch, no rim keys, audio, not the v1.0 home).
        call = UI.index("build_speaker(status);")
        row = UI.rindex("s_status_row = status;", 0, call)
        self.assertLess(row, call)
        guard = UI[max(0, call - 200):call]
        self.assertIn("muse_board->touch", guard)
        self.assertIn("!muse_board->rim_controls", guard)
        self.assertIn("!s_home", guard)

    def test_tap_toggles_long_press_shows_volume(self) -> None:
        ev = func("on_speaker_event")
        tap = ev[ev.index("LV_EVENT_SHORT_CLICKED"):ev.index("LV_EVENT_LONG_PRESSED")]
        self.assertIn("muse_settings_set_speaker_on(!on)", tap)
        hold = ev[ev.index("LV_EVENT_LONG_PRESSED"):]
        self.assertIn("muse_ui_show_volume_hint", hold)
        self.assertNotIn("muse_settings_set_speaker_on", hold)

    def test_mute_glyph_and_no_double_mute_icon(self) -> None:
        show = func("show_speaker")
        self.assertIn("LV_SYMBOL_MUTE", show)
        self.assertIn("COLOR_DANGER", show)   # off stands out
        # The top row's mute slot defers to the control where there is one.
        self.assertIn('muted ? (s_speaker ? "" : LV_SYMBOL_MUTE)', UI)

    def test_big_circle_layout_math_is_gone(self) -> None:
        for token in ("SPEAKER_PX", "SPEAKER_GROW_PX", "SPEAKER_HOLD_MS",
                      "s_spk_x", "s_spk_y", "orient_speaker", "speaker_clear",
                      "read_top_under", "speaker_grow", "set_speaker_size"):
            self.assertNotIn(token, UI, token)
        # No reply layout hides the status-row control anymore.
        self.assertNotIn("lv_obj_set_flag(s_speaker, LV_OBJ_FLAG_HIDDEN, l != NULL)", UI)

    def test_state_sync_keeps_settings_and_phone_in_step(self) -> None:
        # The frame tick still re-reads the one settings store (settings, the
        # phone and serial all write it) and shows/hides by pairing.
        self.assertIn("bool speaker = muse_settings_speaker_on();", UI)
        self.assertIn("if (s_speaker && (int)speaker != s_shown_speaker)", UI)
        self.assertRegex(UI, r"bool spk = talks && muse_board->audio_init;")


if __name__ == "__main__":
    unittest.main()