#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# gen-fonts.sh — the on-screen UI's fonts (src/ui/fonts/), so names in
# Latin, Cyrillic and Chinese are drawn (docs/ui.md, "Fonts"):
#
#   vg_font_<px>.c      10 to 24 px: Montserrat (LVGL's own copy) with
#                       Latin-1, Latin Extended-A, Cyrillic, the usual
#                       punctuation and
#                       LVGL's built-in symbols (FontAwesome), like
#                       lv_font_montserrat_<px> plus those scripts
#   vg_font_cjk_16.c    16 px, 2 bits a pixel, uncompressed (the squashfs'
#                       xz packs it to about 150 KB; LVGL's own compression
#                       would not shrink it further there): Noto Sans SC,
#                       the 3755 common characters of GB2312 level 1, CJK
#                       punctuation and full-width forms; every vg_font_<px>
#                       falls back to it (one size: more cost the flash
#                       too much), for names
#   vg_font_cjk_12.c    the same at the menus' other sizes, only with the
#   vg_font_cjk_14.c    characters of their Chinese (i18n/strings.tsv): the
#   vg_font_cjk_20.c    sizes near each fall back to it, then to 16 px. Run
#                       this script again when a translation brings a new
#                       character (scripts/i18n.py check says so)
#
# Needs lv_font_conv 1.5.3 (npm) and Noto Sans SC Regular (SIL OFL 1.1):
#   https://github.com/notofonts/noto-cjk/raw/main/Sans/SubsetOTF/SC/NotoSansSC-Regular.otf
#
#   scripts/gen-fonts.sh <NotoSansSC-Regular.otf> <.../lv_font_conv/lv_font_conv.js>
#
# Run under node with a large stack: with a thousand glyphs and their
# kerning, lv_font_conv's Math.max(...all pairs) overflows the default one.
set -eu

cjk_font=${1:?usage: $0 <NotoSansSC-Regular.otf> <lv_font_conv.js>}
conv_js=${2:?usage: $0 <NotoSansSC-Regular.otf> <lv_font_conv.js>}
ulimit -s unlimited 2>/dev/null || ulimit -s 1048576
conv() { node --stack-size=60000 "$conv_js" "$@"; }
root=$(cd "$(dirname "$0")/.." && pwd)
lvf=$root/third_party/lvgl/scripts/built_in_font
out=$root/src/ui/fonts
mkdir -p "$out"

# LVGL's built-in symbols (built_in_font_gen.py), so LV_SYMBOL_* still draw
syms=61441,61448,61451,61452,61453,61457,61459,61461,61465,61468,61473,61478,61479,61480,61502,61507,61512,61515,61516,61517,61521,61522,61523,61524,61543,61544,61550,61552,61553,61556,61559,61560,61561,61563,61587,61589,61636,61637,61639,61641,61664,61671,61674,61683,61724,61732,61787,61931,62016,62017,62018,62019,62020,62087,62099,62212,62189,62810,63426,63650
# Latin-1 and Extended-A (the European languages), Cyrillic (Russian,
# Ukrainian, Belarusian, Serbian, Bulgarian...), common punctuation: every
# glyph is at eight sizes, so rarer ranges (Extended-B, Vietnamese) are left out
latin=0x20-0x7E,0xA0-0x17F,0x400-0x45F,0x490-0x491,0x2013-0x2014,0x2018-0x201E,0x2022,0x2026,0x20AC,0x2116

# GB2312 level 1: rows 0xB0-0xD7, the last ending at 0xF9
gb1=$(python3 -c "print(''.join(bytes([a, b]).decode('gb2312') for a in range(0xB0, 0xD8) for b in range(0xA1, 0xFF) if not (a == 0xD7 and b > 0xF9)))")

# The menus' own, some of them not in level 1.
menu=$(python3 "$root/scripts/i18n.py" chars zh)

conv --bpp 2 --size 16 --no-compress --no-prefilter --font "$cjk_font" --symbols "$gb1$menu" -r 0x3000-0x303F,0xFF01-0xFF5E \
    --format lvgl --lv-include lvgl.h --lv-font-name vg_font_cjk_16 -o "$out/vg_font_cjk_16.c"
for px in 12 14 20; do
    conv --bpp 2 --size $px --no-compress --no-prefilter --font "$cjk_font" --symbols "$menu" \
        --format lvgl --lv-include lvgl.h --lv-font-name vg_font_cjk_$px --lv-fallback vg_font_cjk_16 -o "$out/vg_font_cjk_$px.c"
done

for px in 10 12 14 16 18 20 22 24; do
    case $px in 10|12) cjk=12 ;; 14) cjk=14 ;; 16) cjk=16 ;; *) cjk=20 ;; esac
    conv --bpp 4 --size $px --no-compress --no-prefilter --font "$lvf/Montserrat-Medium.ttf" -r "$latin" \
        --font "$lvf/FontAwesome5-Solid+Brands+Regular.woff" -r "$syms" \
        --format lvgl --lv-include lvgl.h --lv-font-name vg_font_$px --lv-fallback vg_font_cjk_$cjk \
        --force-fast-kern-format -o "$out/vg_font_$px.c"
done

# lv_font_conv writes its command line into each file: no local paths there
cjk_dir=$(cd "$(dirname "$cjk_font")" && pwd)
sed -i -e "s|$root/||g" -e "s|$cjk_dir/||g" "$out"/vg_font_*.c

# Without the Chinese fonts (VIGIL_UI_CJK=OFF, a small flash): no fallback
sed -i -E 's|^    \.fallback = &(vg_font_cjk_[0-9]+),$|#if VG_FONT_CJK\n    .fallback = \&\1,\n#else\n    .fallback = NULL,\n#endif|' "$out"/vg_font_[0-9]*.c

# The line as LVGL's own Montserrat has it, which the UI is laid out for:
# lv_font_conv sizes it to the tallest glyph (accented capitals, Cyrillic
# descenders), which would make every label taller. An accent above a
# capital may then reach a pixel or two over the line.
for px in 10 12 14 16 18 20 22 24; do
    orig=$root/third_party/lvgl/src/font/lv_font_montserrat_$px.c
    lh=$(sed -n 's/^ *\.line_height = \([0-9]*\),.*/\1/p' "$orig")
    bl=$(sed -n 's/^ *\.base_line = \([0-9]*\),.*/\1/p' "$orig")
    sed -i -e "s/^\( *\.line_height = \)[0-9]*,/\1$lh,/" -e "s/^\( *\.base_line = \)[0-9]*,/\1$bl,/" "$out/vg_font_$px.c"
done
