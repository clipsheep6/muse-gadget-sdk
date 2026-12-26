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

"""The screen's Chinese translations (components/muse/muse_lang.c): each is
looked up by English text that's still in the code, keeps its format
conversions, and draws with characters the fixed-UI subset fonts have. The
only screen languages are English and Chinese (the runtime Language row)."""

from __future__ import annotations

import re
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"
ENTRY = re.compile(r'\{ "((?:[^"\\]|\\.)*)",\s*"((?:[^"\\]|\\.)*)" \}')
CONVERSION = re.compile(r"%[-+ #0]*(?:\d+|\*)?(?:\.(?:\d+|\*))?(?:hh|h|ll|l|j|z|t|L)?[diouxXcsfeEgGpn%]")

# The strings drawn at 28 px (the settings group names and page titles,
# muse_settings_product.c); the 28 px subset holds only their characters.
TITLE_KEYS = {
    "Settings", "Sound & voice", "Display", "Network", "Privacy", "System",
    "Wake", "Voice", "Voice mode", "TTS provider", "Timezone", "Timeout",
    "On wake", "Keep local records", "Pending messages", "Language",
    "About", "Battery & charging",
}


def tables() -> dict[str, list[tuple[str, str]]]:
    source = (MUSE / "muse_lang.c").read_text(encoding="utf-8")
    start = source.index("#if CONFIG_MUSE_UI_LANG_ZH\n")
    end = source.index("#endif /* zh tables */")
    source = source[start:end]
    found = {}
    for name, body in re.findall(r"static const muse_lang_entry_t (\w+)\[\] = \{(.*?)\n\};", source, re.S):
        found[name] = [(en.replace('\\"', '"'), text.replace('\\"', '"')) for en, text in ENTRY.findall(body)]
    return found


def glyphs(name: str) -> set[int]:
    font = (MUSE / "fonts" / name).read_text(encoding="utf-8")
    return {int(cp, 16) for cp in re.findall(r"/\* U\+([0-9A-F]+) ", font)}


class ZhLangTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tables = tables()

    def test_tables_have_entries(self) -> None:
        self.assertEqual(set(self.tables), {"ZH_STATUS", "ZH_MESSAGES", "ZH_MENU"})
        for name, entries in self.tables.items():
            self.assertTrue(entries, f"{name} is empty")
            english = [en for en, _ in entries]
            self.assertEqual(len(english), len(set(english)), f"{name} repeats an entry")

    def test_english_is_still_in_the_code(self) -> None:
        code = "".join(
            p.read_text(encoding="utf-8")
            for p in sorted(MUSE.glob("*.c*"))
            if p.name != "muse_lang.c"
        )
        literals = {s.replace('\\"', '"') for s in re.findall(r'"((?:[^"\\\n]|\\.)*)"', code)}
        # The timezone row renders its offset dynamically ("UTC%+d:%02d", the
        # short TZS choice labels in muse_settings_product.c); the old fixed
        # label's entry stays in the table but no code says it any more.
        legacy = {"UTC+8 (Beijing/HK)"}
        for name, entries in self.tables.items():
            for en, _ in entries:
                if en in legacy:
                    continue
                self.assertTrue(en in literals, f"{name}: nothing in the code says {en!r} any more")

    def test_translations_keep_their_conversions(self) -> None:
        for name, entries in self.tables.items():
            for en, text in entries:
                self.assertEqual(CONVERSION.findall(text), CONVERSION.findall(en), f"{name}: {en!r}")

    def test_every_character_is_in_the_subsets(self) -> None:
        # The 20 px subset holds the whole fixed UI; the 16 px one matches it
        # (the CJK font stands in when built). The 28 px one holds the
        # titles' characters; anything else falls back on the 20 px subset.
        zh20 = glyphs("muse_font_zh_20.c")
        zh16 = glyphs("muse_font_zh_16.c")
        zh28 = glyphs("muse_font_zh_28.c")
        self.assertEqual(zh16, zh20)
        for name, entries in self.tables.items():
            for en, text in entries:
                missing = sorted({c for c in text if ord(c) > 0x7F and ord(c) not in zh20})
                self.assertEqual(missing, [], f"{name}: {text!r}")
                if en in TITLE_KEYS:
                    missing = sorted({c for c in text if ord(c) > 0x7F and ord(c) not in zh28})
                    self.assertEqual(missing, [], f"28 px title {en!r}: {text!r}")

    def test_cjk_noto_font_covers_the_ui_and_the_level1_list(self) -> None:
        # The 16 px CJK fallback holds the 3500 level-1 hanzi plus the fixed
        # UI's characters, so no fixed UI string can show a placeholder box.
        cjk = glyphs("muse_font_cjk_noto_16.c")
        zh20 = glyphs("muse_font_zh_20.c")
        self.assertTrue(zh20 <= cjk, f"UI chars missing from CJK font: {sorted(zh20 - cjk)}")
        listed = {ord(line.strip()) for line in
                  (MUSE / "fonts" / "hanzi_level1_3500.txt").read_text(encoding="utf-8").splitlines()
                  if line.strip()}
        self.assertEqual(len(listed), 3500)
        self.assertTrue(listed <= cjk, f"level-1 chars missing from CJK font: {sorted(listed - cjk)}")

    def test_power_off_feedback_is_localized(self) -> None:
        # d92 item 3: a power-off that can't complete says so on screen in the
        # screen's language (muse_input.c's owned captions), not only in the log.
        messages = dict(self.tables["ZH_MESSAGES"])
        for en in ("Couldn't power off", "Unplug first"):
            self.assertIn(en, messages, f"no Chinese for the power-off message {en!r}")
            zh = messages[en]
            self.assertTrue(zh and zh != en, f"{en!r} has no real translation")
            self.assertTrue(any(ord(c) > 0x7F for c in zh), f"{en!r} translation is not Chinese")

    def test_no_vi_pt_tables_remain(self) -> None:
        source = (MUSE / "muse_lang.c").read_text(encoding="utf-8")
        self.assertNotIn("CONFIG_MUSE_UI_LANG_VI", source)
        self.assertNotIn("CONFIG_MUSE_UI_LANG_PT_BR", source)
        kconfig = (MUSE / "Kconfig").read_text(encoding="utf-8")
        self.assertNotIn("MUSE_UI_LANG_VI", kconfig)
        self.assertNotIn("MUSE_UI_LANG_PT_BR", kconfig)


if __name__ == "__main__":
    unittest.main()