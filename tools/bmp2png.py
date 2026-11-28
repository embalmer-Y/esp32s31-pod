#!/usr/bin/python3
# -*- coding: utf-8 -*-
"""bmp2png.py —— 把 `s31pod_console.py shot` 收到的 BMP 转成 PNG(方便直接看)

用【系统】python3 跑(要 Pillow; IDF 的 Python 环境里没有, 也不要往里装):
    python3 tools/bmp2png.py <文件.bmp> [<文件.png>]
"""
import sys
from PIL import Image


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    src = sys.argv[1]
    dst = sys.argv[2] if len(sys.argv) > 2 else (src[:-4] if src.lower().endswith(".bmp") else src) + ".png"
    im = Image.open(src)
    im.save(dst)
    print(f"{dst}: {im.size[0]}x{im.size[1]} {im.mode}")


if __name__ == "__main__":
    main()
