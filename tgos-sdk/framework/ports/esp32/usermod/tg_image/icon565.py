#!/usr/bin/env python3
"""把任意 PNG 转成 TGOS 应用图标（16x16 RGB565，小端，512 字节）。

用法：
    python icon565.py 源图.png 输出目录
    输出：<输出目录>/icon.565   —— 放进应用的文件夹，即 /sd/Apps/<应用id>/icon.565

设备端不做 PNG 解码：MCU 上跑解码器既占空间又容易在低内存时失败。转换放在安装侧，
设备只负责把 512 字节贴到屏幕上。

依赖 Pillow（pip install pillow）。
"""
import sys
import os

try:
    from PIL import Image
except ImportError:
    sys.exit("需要 Pillow：pip install pillow")

ICON = 16


def to_rgb565(r, g, b):
    return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)


def convert(src, out_dir):
    img = Image.open(src)
    # 透明背景压到黑，避免半透明像素出来一圈怪色
    if img.mode in ("RGBA", "LA", "P"):
        img = img.convert("RGBA")
        bg = Image.new("RGBA", img.size, (0, 0, 0, 255))
        img = Image.alpha_composite(bg, img)
    img = img.convert("RGB")
    # 等比缩放到 16x16 并居中，不拉伸变形
    side = min(img.size)
    left = (img.width - side) // 2
    top = (img.height - side) // 2
    img = img.crop((left, top, left + side, top + side)).resize((ICON, ICON), Image.LANCZOS)

    out = bytearray()
    for y in range(ICON):
        for x in range(ICON):
            r, g, b = img.getpixel((x, y))
            v = to_rgb565(r, g, b)
            out += bytes((v & 0xFF, v >> 8))          # little endian, matches uint16_t on the ESP32
    os.makedirs(out_dir, exist_ok=True)
    path = os.path.join(out_dir, "icon.565")
    with open(path, "wb") as fh:
        fh.write(out)
    return path, len(out)


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    path, size = convert(sys.argv[1], sys.argv[2])
    print(f"写入 {path}（{size} 字节，{ICON}x{ICON} RGB565）")
