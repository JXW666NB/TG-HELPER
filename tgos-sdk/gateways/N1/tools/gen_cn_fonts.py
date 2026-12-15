# -*- coding: utf-8 -*-
"""Generate the N1 OLED Chinese bitmap fonts (GB2312, 12x12 + 16x16).

The firmware keeps two RLE-free 1-bit tables in main/tg_font_cn12.h and
main/tg_font_cn16.h: 7445 GB2312 glyphs (6763 hanzi + 682 symbols), sorted by
Unicode code point, 2 bytes per row, leftmost pixel = bit 15.

Default source font is Windows SimHei (bold sans, good contrast at 12/16 px on
the 128x64 monochrome OLED). For a redistributable font, point FONT_PATH at an
OFL font such as Noto Sans SC / Source Han Sans and re-run; the lookup tables
and UI code stay unchanged.

Usage:  python tools/gen_cn_fonts.py [FONT_PATH]
"""
import io
import os
import sys
import time

from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
OUT_DIR = os.path.normpath(os.path.join(HERE, "..", "main"))
FONT_PATH = sys.argv[1] if len(sys.argv) > 1 else r"C:\Windows\Fonts\simhei.ttf"
THRESHOLD = 120


def collect_gb2312():
    chars = {}
    for hi in range(0xA1, 0xF8):
        for lo in range(0xA1, 0xFF):
            try:
                ch = bytes([hi, lo]).decode("gb2312")
            except Exception:
                continue
            if len(ch) == 1:
                chars.setdefault(ord(ch), ch)
    return chars


def build(chars, cps, size):
    font = ImageFont.truetype(FONT_PATH, size)
    table = []
    for cp in cps:
        ch = chars[cp]
        img = Image.new("L", (size + 4, size + 4), 0)
        d = ImageDraw.Draw(img)
        try:
            bbox = font.getbbox(ch)
            w = bbox[2] - bbox[0]
            h = bbox[3] - bbox[1]
            if w <= 0 or h <= 0:
                x = y = 2
            else:
                x = (size - w) // 2 - bbox[0]
                y = (size - h) // 2 - bbox[1]
        except Exception:
            x = y = 2
        d.text((x + 2, y + 2), ch, font=font, fill=255)
        rows = []
        for r in range(size):
            row = 0
            for c in range(size):
                if img.getpixel((c + 2, r + 2)) >= THRESHOLD:
                    row |= 1 << (size - 1 - c)
            rows.append(row)
        table.append(rows)
    return table


def write_header(size, cps, table, path):
    n = len(cps)
    rb = size * 2
    with io.open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("/* %dx%d Chinese bitmap font (GB2312, %d glyphs), rasterized from %s with\n"
                " * balanced centering and 1-bit thresholding. Row-major: 2 bytes per row, leftmost pixel = bit 15.\n"
                " * Generated file - regenerate with tools/gen_cn_fonts.py if the glyph set ever changes. */\n"
                % (size, size, n, os.path.basename(FONT_PATH)))
        f.write("#pragma once\n#include <stdint.h>\n\n")
        f.write("#define TG_CN%d_COUNT %d\n#define TG_CN%d_ROW_BYTES 2\n\n" % (size, n, size))
        f.write("static const uint16_t k_cn%d_cp[TG_CN%d_COUNT] = {\n" % (size, size))
        for i in range(0, n, 12):
            f.write("    " + ", ".join("0x%04X" % c for c in cps[i:i + 12]) + ",\n")
        f.write("};\n\n")
        f.write("static const uint8_t k_cn%d_bits[TG_CN%d_COUNT][%d] = {\n" % (size, size, rb))
        for rows in table:
            vals = []
            for row in rows:
                vals.append("0x%02X" % ((row >> 8) & 0xFF))
                vals.append("0x%02X" % (row & 0xFF))
            f.write("{ " + ", ".join(vals) + " },\n")
        f.write("};\n")


def main():
    t0 = time.time()
    chars = collect_gb2312()
    cps = sorted(chars)
    print("GB2312 glyphs:", len(cps))
    for size, name in ((12, "tg_font_cn12.h"), (16, "tg_font_cn16.h")):
        table = build(chars, cps, size)
        path = os.path.join(OUT_DIR, name)
        write_header(size, cps, table, path)
        print("wrote", path, os.path.getsize(path), "bytes")
    print("done %.1fs" % (time.time() - t0))


if __name__ == "__main__":
    main()
