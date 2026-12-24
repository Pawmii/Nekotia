#!/usr/bin/env python3
"""Bakes a TrueType font into the .nkf files SmoothFont reads (sdk/Nekotia.Gui/SmoothFont.cs).

    scripts/bake-font.py Rubik.ttf initrd/usr/share/fonts/rubik 12 14 22      (needs Pillow)
    scripts/bake-font.py --chars=0123456789: Rubik.ttf digits 84                       only these characters

Only needed to change the font or its sizes: the baked files are in the repository.

.nkf, little endian: "NKF1", u16 line height, u16 ascent, u16 cap height, u16 glyph count, then per glyph
(sorted by codepoint) u32 codepoint, u32 offset of its bitmap from the start of the file, i16 left, i16 top (from the
baseline, up), u16 width, u16 height, u16 advance (1/64 pixel), u16 0; then the bitmaps, one byte of coverage per pixel.
"""
import struct
import sys

from PIL import Image, ImageDraw, ImageFont

WEIGHT = 440   # a little over Regular: thin light-on-dark text looks washed out without subpixel rendering
CHARS = sorted(set(range(0x20, 0x7F)) | set(range(0xA0, 0x100)) | set(range(0x400, 0x460)) | {0x490, 0x491}
               | {ord(c) for c in "–—‘’“”„•…€№"})


def bake(ttf, size, path, chars=CHARS):
    font = ImageFont.truetype(ttf, size)
    if hasattr(font, "get_variation_axes"):
        try:
            font.set_variation_by_axes([WEIGHT])
        except OSError:
            pass   # not a variable font
    ascent, descent = font.getmetrics()
    cap = -font.getbbox("H", anchor="ls")[1]
    records, bitmaps = [], b""
    base = 12 + 20 * len(chars)
    for cp in chars:
        ch = chr(cp)
        x0, y0, x1, y1 = font.getbbox(ch, anchor="ls")
        w, h = max(0, x1 - x0), max(0, y1 - y0)
        if w and h:
            image = Image.new("L", (w, h))
            ImageDraw.Draw(image).text((-x0, -y0), ch, font=font, fill=255, anchor="ls")
            data = image.tobytes()
        else:
            w = h = 0
            data = b""
        advance = font.getlength(ch)
        if ch == " ":
            advance = max(advance, size * 0.3)   # hinting rounds it down until words run together
        records.append(struct.pack("<IIhhHHHH", cp, base + len(bitmaps), x0, -y0, w, h,
                                   round(advance * 64), 0))
        bitmaps += data
    with open(path, "wb") as f:
        f.write(b"NKF1" + struct.pack("<HHHH", ascent + descent, ascent, cap, len(chars)))
        f.write(b"".join(records) + bitmaps)
    print(f"{path}: {len(chars)} glyphs, line {ascent + descent}, cap {cap}")


if __name__ == "__main__":
    args, wanted = sys.argv[1:], CHARS
    if args and args[0].startswith("--chars="):
        wanted = sorted({ord(c) for c in args.pop(0)[len("--chars="):]})
    if len(args) < 3 or not wanted:
        sys.exit(__doc__)
    for px in args[2:]:
        bake(args[0], int(px), f"{args[1]}-{px}.nkf", wanted)
