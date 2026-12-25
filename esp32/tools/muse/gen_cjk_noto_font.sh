#!/bin/sh
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# Regenerates components/muse/fonts/muse_font_cjk_noto_16.c: Noto Sans SC
# Medium at 16 px, 4 bpp, for CJK punctuation, kana, the fullwidth forms and
# the 3500 level-1 hanzi of the 《通用规范汉字表》 (2013) unioned with every
# character the fixed zh UI uses (the zh tables in muse_lang.c), so no fixed
# UI string can show a box. Coverage tradeoff: the level-1 list covers about
# 99.5% of modern Chinese text; rarer hanzi (the ~3263 GB2312 characters the
# old full font also held) draw LVGL's placeholder box
# (LV_USE_FONT_PLACEHOLDER). ASCII/Latin stay in Montserrat.
#
# The list is vendored at components/muse/fonts/hanzi_level1_3500.txt: the
# first 3500 characters (level 1, official stroke order) of the table-ordered
# 8105 from
#   iDvel/The-Table-of-General-Standard-Chinese-Characters
#   commit 76c8512624d566ce0c6180948c9a02a4d9b1e0cf
#   file "1-8105纯汉字（按顺序排列）.txt"
#   sha256 d307c7ceddbbdffe3fc97c81d330ae46816f84eff1de7c9d435f6afe2d74f6f0
# (derived from the Wiktionary appendix of the table). Cross-checked against
# mozillazg/pinyin-data kMandarin_8105.txt at commit
# 5294a278fbb187bd8fe966b7e83151e0416f22b3, sha256
# 3538219db8ef4809e8de51c82655aedabacbc54f92acbe6a0e6925156f845f76:
# all 3500 are among its 8105. Vendored file sha256:
# 79a6c710013cc86617d5db65871f59b2d67dee72415d380a2cc7145a51450fe4.
#
# Needs curl, shasum, python3 and npx. Pass a local NotoSansSC-Medium.otf to
# work offline:
#   tools/muse/gen_cjk_noto_font.sh [noto.otf]
set -eu

HERE="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$HERE/components/muse/fonts/muse_font_cjk_noto_16.c"
LIST="$HERE/components/muse/fonts/hanzi_level1_3500.txt"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

# Noto Sans SC Medium 2.004, from a fixed noto-cjk commit; anything else that
# comes back stops the script before it writes the font.
COMMIT=f8d157532fbfaeda587e826d4cd5b21a49186f7c
SHA256=7633f5a016d4dd95e685a69633d818aabc4644c4b08e26bd35b1b30c45ed5dda
if [ $# -ge 1 ]; then
    cp "$1" "$TMP/noto.otf"
else
    curl -fsSL -o "$TMP/noto.otf" \
        "https://github.com/notofonts/noto-cjk/raw/$COMMIT/Sans/SubsetOTF/SC/NotoSansSC-Medium.otf"
fi
echo "$SHA256  $TMP/noto.otf" | shasum -a 256 -c - >/dev/null || {
    echo "NotoSansSC-Medium.otf: SHA-256 is not $SHA256; not writing $OUT" >&2
    exit 1
}

# Level-1 3500 plus every non-ASCII character the zh tables use (the same
# extraction as gen_zh_ui_fonts.sh, so the subsets can't drift from the text).
HANZI=$(python3 - "$LIST" "$HERE/components/muse/muse_lang.c" <<'EOF'
import re, sys
chars = [l.strip() for l in open(sys.argv[1], encoding="utf-8") if l.strip()]
assert len(chars) == 3500 and len(set(chars)) == 3500, "level-1 list must be 3500 unique hanzi"
cps = {ord(c) for c in chars}
src = open(sys.argv[2], encoding="utf-8").read()
body = src[src.index("#if CONFIG_MUSE_UI_LANG_ZH"):src.index("#endif /* zh tables */")]
entries = re.findall(r'\{ "((?:[^"\\]|\\.)*)",\s*"((?:[^"\\]|\\.)*)" \}', body)
ui = {ord(c) for _, text in entries for c in text if ord(c) > 0x7F}
ui.update(map(ord, "打开手机上的设置设备添加请在继续中文"))
cps |= ui
print(",".join(hex(c) for c in sorted(cps)))
print(f"level-1 3500 + {len(ui - {ord(c) for c in chars})} UI-only chars", file=sys.stderr)
EOF
)
npx -y lv_font_conv@1.5.3 --font "$TMP/noto.otf" --size 16 --bpp 4 \
    --format lvgl --lv-font-name muse_font_cjk_noto_16 --no-compress \
    -r 0x3000-0x30FF -r 0xFF00-0xFFEF -r "$HANZI" -o "$TMP/font.c"
# Noto's notice, above lv_font_conv's own header.
{ cat <<'EOF'
/*
 * Noto Sans SC Medium 2.004 from Noto Sans CJK
 * (https://github.com/notofonts/noto-cjk), an unaltered subset converted for
 * LVGL by tools/muse/gen_cjk_noto_font.sh: the 3500 level-1 hanzi of the
 * 《通用规范汉字表》 (2013) plus the fixed zh UI's characters, CJK
 * punctuation, kana and fullwidth forms; rarer hanzi draw LVGL's placeholder
 * box.
 * © 2014-2021 Adobe (http://www.adobe.com/).
 * Licensed under the SIL Open Font License 1.1; see LICENSE-noto-cjk.txt.
 */

EOF
  sed -e 's|#include "lvgl/lvgl.h"|#include "lvgl.h"|' -e "s|$TMP/||g" "$TMP/font.c"; } > "$OUT"
echo "wrote $OUT"