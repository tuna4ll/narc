#!/usr/bin/env python3
import struct
import sys

from PIL import Image, ImageDraw, ImageFont

SIZE = 17
WIDTH = 10
HEIGHT = 22
BASELINE = 17

CODEPOINTS = (
    list(range(0x20, 0x7F))
    + list(range(0xA0, 0x100))
    + [0x11E, 0x11F, 0x130, 0x131, 0x15E, 0x15F]
    + [0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2026, 0x20AC]
    + list(range(0x2190, 0x2194))
    + list(range(0x2500, 0x25A0))
    + [0xFFFD]
)


def render(font, cp):
    image = Image.new("L", (WIDTH, HEIGHT))
    ImageDraw.Draw(image).text((0, BASELINE), chr(cp), font=font, fill=255, anchor="ls")
    return image.tobytes()


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: mkfont.py font.ttf out.font")

    font = ImageFont.truetype(sys.argv[1], SIZE)
    missing = render(font, 0xE000)

    glyphs = []
    for cp in CODEPOINTS:
        glyph = render(font, cp)
        if glyph == missing and cp != 0x20:
            sys.exit(f"mkfont: the font has no U+{cp:04X}")
        glyphs.append(glyph)

    with open(sys.argv[2], "wb") as out:
        out.write(b"NARCFNT1")
        out.write(struct.pack("<3I", WIDTH, HEIGHT, len(CODEPOINTS)))
        out.write(struct.pack(f"<{len(CODEPOINTS)}I", *CODEPOINTS))
        for glyph in glyphs:
            out.write(glyph)


if __name__ == "__main__":
    main()
