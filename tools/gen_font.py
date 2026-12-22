#!/usr/bin/env python3
import sys
from PIL import Image, ImageDraw, ImageFont

SIZE = 14
HEIGHT = 20
RANGES = [(0x20, 0x7E), (0xA0, 0xFF), (0x400, 0x45F), (0x490, 0x491), (0x2013, 0x2014), (0x2018, 0x201D), (0x2026, 0x2026)]

font = ImageFont.truetype(sys.argv[1], SIZE)
ascent = font.getmetrics()[0]
glyphs, data = [], []
for first, last in RANGES:
    for code in range(first, last + 1):
        width = max(1, round(font.getlength(chr(code))))
        image = Image.new("L", (width, HEIGHT), 0)
        ImageDraw.Draw(image).text((0, 2 + ascent), chr(code), fill=255, font=font, anchor="ls")
        glyphs.append((code, width, len(data)))
        data.extend(image.tobytes())
print("#pragma once\n\n#include <stdint.h>\n\n#define FONT_HEIGHT %d\n" % HEIGHT)
print("struct glyph {\n    uint32_t code;\n    uint32_t width;\n    uint32_t offset;\n};\n")
print("static const struct glyph font_glyphs[] = {")
for i in range(0, len(glyphs), 6):
    print("    " + " ".join("{%d, %d, %d}," % g for g in glyphs[i:i + 6]))
print("};\n\nstatic const uint8_t font_pixels[] = {")
for i in range(0, len(data), 24):
    print("    " + " ".join("%d," % v for v in data[i:i + 24]))
print("};")
