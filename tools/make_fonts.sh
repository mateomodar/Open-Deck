#!/bin/sh
# Pre-renders the text fonts (Inter) as LVGL bitmap fonts with strong FreeType hinting:
# letter strokes snap to whole pixels, so text is crisper than the TTF rendered on the
# device. Two sets: the 7 sizes and the 7B sizes (x 1.25, same rounding as PX() in board.h).
# Output: src/fonts_px/*.c (committed, so a normal build needs no Node.js).
#
#   sh tools/make_fonts.sh        (needs Node.js; downloads lv_font_conv 1.5.3 once via npx)
set -e
cd "$(dirname "$0")/.."
OUT=src/fonts_px
rm -rf "$OUT"
mkdir -p "$OUT"
CONV="npx --yes lv_font_conv@1.5.3"
# every character of the Inter Latin subset (without zero-width and combining characters)
RANGE=0x20-0x7e,0xa0-0xac,0xae-0xff,0x131,0x152-0x153,0x2bb-0x2bc,0x2c6,0x2da,0x2dc,0x2002,0x2009,0x2013-0x2014,0x2018-0x201a,0x201c-0x201e,0x2022,0x2026,0x2032-0x2033,0x2039-0x203a,0x2044,0x20ac,0x2122,0x2191,0x2193,0x2212

px() { echo $(( ($1 * 320 + 128) / 256 )); }   # PX() of the 7B

gen() {   # weight file size [symbols]
  name="inter_$1_$3"
  [ -f "$OUT/$name.c" ] && return
  if [ -n "$4" ]; then sel="--symbols $4"; else sel="-r $RANGE"; fi
  $CONV --font "tools/fonts/inter-$2.ttf" $sel --autohint-strong --no-kerning \
        --size "$3" --bpp 4 --no-compress --format lvgl --lv-include lvgl.h \
        --lv-font-name "$name" -o "$OUT/$name.c" > /dev/null
  echo "$name"
}

for s in 11 12 14 16;                do gen m medium   $s; gen m medium   $(px $s); done
for s in 12 14 16 18;                do gen s semibold $s; gen s semibold $(px $s); done
for s in 14 16 18 20 24 28 36;       do gen b bold     $s; gen b bold     $(px $s); done
for s in 120;                        do gen b bold     $s "0123456789:"; gen b bold $(px $s) "0123456789:"; done
