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

"""No desktop speaker/mute control (muse_ui.c): the status-row glyph and its
tap/long-press handlers are gone, and so is the old floating circle's layout
math. Mute is set only in Settings > Sound & voice (the one store,
muse_settings speaker_on + volume); the status row merely shows it through
s_mute_icon, and the privacy mic-off indicator stays."""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"
UI = (MUSE / "muse_ui.c").read_text()
SETTINGS_UI = (MUSE / "muse_settings_ui.c").read_text()


class SpeakerControlRemovedTest(unittest.TestCase):
    def test_no_speaker_control_or_handlers(self) -> None:
        for token in ("build_speaker", "on_speaker_event", "show_speaker",
                      "SPEAKER_TOUCH_PX"):
            self.assertNotIn(token, UI, token)
        # The control's own handles are gone (not the settings store's
        # muse_settings_speaker_on, which shares the "s_speaker" substring).
        for ident in ("s_speaker", "s_speaker_icon", "s_shown_speaker"):
            self.assertIsNone(re.search(r"(?<!\w)" + ident + r"(?!\w)", UI), ident)

    def test_big_circle_layout_math_is_gone(self) -> None:
        for token in ("SPEAKER_PX", "SPEAKER_GROW_PX", "SPEAKER_HOLD_MS",
                      "s_spk_x", "s_spk_y", "orient_speaker", "speaker_clear",
                      "read_top_under", "speaker_grow", "set_speaker_size"):
            self.assertNotIn(token, UI, token)

    def test_status_row_only_shows_the_mute(self) -> None:
        # The row's mute slot reads the one predicate and is hidden when there
        # is nothing to show; it is never a clickable control.
        self.assertIn("muse_vol_muted(muse_settings_speaker_on(), muse_settings_volume())", UI)
        self.assertIn("muted ? LV_SYMBOL_MUTE", UI)
        self.assertIn("lv_obj_set_flag(s_mute_icon, LV_OBJ_FLAG_HIDDEN, !mute[0])", UI)
        # No event handler or clickable flag is attached to the mute slot.
        self.assertNotIn("lv_obj_add_event_cb(s_mute_icon", UI)
        self.assertNotIn("lv_obj_add_flag(s_mute_icon, LV_OBJ_FLAG_CLICKABLE", UI)

    def test_mute_is_set_only_in_settings(self) -> None:
        # The desktop face has no speaker tap/long-press handler; the Sound &
        # voice switch owns the mute (the volume swipe reaching 0 also sets it).
        self.assertNotIn("on_speaker_event", UI)
        self.assertIn("switch_row(list, \"Speaker\", muse_settings_speaker_on(), on_speaker_sw)", SETTINGS_UI)

    def test_privacy_mic_off_indicator_kept(self) -> None:
        # The slashed-mic privacy indicator and its live-mirror sync stay.
        self.assertIn("s_mic_off_icon = box;", UI)
        self.assertIn("muse_settings_product_mic_off_live()", UI)
        self.assertIn("lv_obj_set_flag(s_mic_off_icon, LV_OBJ_FLAG_HIDDEN, !off)", UI)


if __name__ == "__main__":
    unittest.main()