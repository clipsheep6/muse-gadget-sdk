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

# Regenerates components/muse/fonts/muse_font_zh_<px>.c (16, 20, 28): Noto
# Sans SC Medium at the three UI sizes (muse_ui_scale.h), 4 bpp, holding only
# the characters the zh tables in muse_lang.c use (the fixed UI's Chinese;
# arbitrary reply text uses MUSE_CJK_FONT's 16 px CJK font). All sizes cover the fixed UI. Needs curl, shasum, python3 and
# npx. Pass a local NotoSansSC-Medium.otf to work offline:
#   tools/muse/gen_zh_ui_fonts.sh [noto.otf]
set -eu

HERE="$(cd "$(dirname "$0")/../.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

# Noto Sans SC Medium 2.004, from a fixed noto-cjk commit; anything else that
# comes back stops the script before it writes the fonts.
COMMIT=f8d157532fbfaeda587e826d4cd5b21a49186f7c
SHA256=7633f5a016d4dd95e685a69633d818aabc4644c4b08e26bd35b1b30c45ed5dda
if [ $# -ge 1 ]; then
    cp "$1" "$TMP/noto.otf"
else
    curl -fsSL -o "$TMP/noto.otf" \
        "https://github.com/notofonts/noto-cjk/raw/$COMMIT/Sans/SubsetOTF/SC/NotoSansSC-Medium.otf"
fi
echo "$SHA256  $TMP/noto.otf" | shasum -a 256 -c - >/dev/null || {
    echo "NotoSansSC-Medium.otf: SHA-256 is not $SHA256; not writing the fonts" >&2
    exit 1
}

# Every non-ASCII character the zh tables use (hanzi, CJK punctuation, the
# ellipsis), from muse_lang.c itself so the subsets can't drift from the text.
CHARS=$(python3 - "$HERE/components/muse/muse_lang.c" <<'EOF'
import re, sys
src = open(sys.argv[1], encoding="utf-8").read()
body = src[src.index("#if CONFIG_MUSE_UI_LANG_ZH"):src.index("#endif /* zh tables */")]
entries = re.findall(r'\{ "((?:[^"\\]|\\.)*)",\s*"((?:[^"\\]|\\.)*)" \}', body)
cps = {ord(c) for _, text in entries for c in text if ord(c) > 0x7F}
cps.update(map(ord, "打开手机上的设置设备添加请在继续中文"))
print(",".join(hex(c) for c in sorted(cps)))
EOF
)
for PX in 16 20 28; do
    OUT="$HERE/components/muse/fonts/muse_font_zh_$PX.c"
    RANGE=$CHARS
    npx -y lv_font_conv@1.5.3 --font "$TMP/noto.otf" --size "$PX" --bpp 4 \
        --format lvgl --lv-font-name "muse_font_zh_$PX" --no-compress \
        -r "$RANGE" -o "$TMP/font.c"
    # Noto's notice, above lv_font_conv's own header.
    { cat <<'EOF'
/*
 * Noto Sans SC Medium 2.004 from Noto Sans CJK
 * (https://github.com/notofonts/noto-cjk), the fixed UI's Chinese characters
 * (the zh tables in muse_lang.c) converted for LVGL by
 * tools/muse/gen_zh_ui_fonts.sh.
 * © 2014-2021 Adobe (http://www.adobe.com/).
 * Licensed under the SIL Open Font License 1.1; see LICENSE-noto-cjk.txt.
 */

EOF
      sed -e 's|#include "lvgl/lvgl.h"|#include "lvgl.h"|' -e "s|$TMP/||g" "$TMP/font.c"; } > "$OUT"
    echo "wrote $OUT"
done