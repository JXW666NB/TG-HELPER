#!/usr/bin/env python3
"""把 PNG 转成 TGOS 应用图标（icon.tgi：32x32 RGB565 + 1 位透明掩码）。

用法：
    python icontool.py 源图.png 输出目录
    输出 <输出目录>/icon.tgi —— 放进 /sd/apps/<应用id>/

格式（小端）：
    'TGI1'                4 B 魔数
    u8 w, u8 h                32,32
    u16 px[w*h]               RGB565
    u8  mask[(w*h+7)/8]       高位在前，1 = 不透明

透明很重要：早期版本只有 RGB565，贴到壁纸上就是一个黑方块。
依赖 Pillow。
"""
import sys
import os
import struct

try:
    from PIL import Image
except ImportError:
    sys.exit("需要 Pillow：pip install pillow")

SIZE = 32


def rgb565(r, g, b):
    return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)


def convert(src, out_dir):
    img = Image.open(src).convert("RGBA")
    # 等比缩放并居中，透明区域保持透明
    side = min(img.size)
    left = (img.width - side) // 2
    top = (img.height - side) // 2
    img = img.crop((left, top, left + side, top + side)).resize((SIZE, SIZE), Image.LANCZOS)

    px = bytearray()
    mask = bytearray((SIZE * SIZE + 7) // 8)
    for y in range(SIZE):
        for x in range(SIZE):
            r, g, b, a = img.getpixel((x, y))
            idx = y * SIZE + x
            # 半透明按 50% 阈值处理：1 位掩码没有渐变，阈值取得低一点可以保住边缘
            if a >= 96:
                v = rgb565(r, g, b)
                mask[idx >> 3] |= 0x80 >> (idx & 7)
            else:
                v = 0
            px += struct.pack("<H", v)

    blob = b"TGI1" + bytes((SIZE, SIZE)) + bytes(px) + bytes(mask)
    os.makedirs(out_dir, exist_ok=True)
    path = os.path.join(out_dir, "icon.tgi")
    with open(path, "wb") as fh:
        fh.write(blob)
    return path, len(blob)


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    path, size = convert(sys.argv[1], sys.argv[2])
    print(f"写入 {path}（{size} 字节，{SIZE}x{SIZE} RGB565 + 透明掩码）")
