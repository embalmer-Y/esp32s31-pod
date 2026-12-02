#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gen_icons.py —— 从现成图标字体生成 LVGL 的图标位图(A8: 每像素只有透明度, 颜色由界面指定)

背景(用户 2026-12-01: "我们整体的UI图标样式可以直接在网上下载现成的"): 界面上的图标不再手画, 统一用现成图标库里的。
两个家族分工(用户同日看了对比图之后定: "镂空简约图标我觉得就挺好的"):
  - 线宽(镂空)图标 —— Lucide(ISC 许可): 底栏的上一首 / 播放 / 暂停 / 下一首、主页卡片上的箭头;
  - 实心图标 —— Phosphor Icons(MIT 许可): 主页徽章里的红心、柱状图, 日期无效时的日历(Lucide 没有实心版)。
字体只留用到的字形, 做成子集放在 tools/icons/lucide/ 与 tools/icons/phosphor/(各带 LICENSE)。

用法(用【系统】python3 跑: 本机 /usr/bin/python3 自带 Pillow 12.1.1; IDF 的 Python 环境里没有 Pillow):
    python3 tools/gen_icons.py            # 重新生成 firmware/components/app_ui/ui/ui_img_icons.c / .h
    python3 tools/gen_icons.py --preview <目录>   # 另外把每个图标存成 PNG(白色图标、透明底), 看效果用

怎么加图标:
    1. 找名字和码点: Lucide 在 npm 包 lucide-static 的 font/codepoints.json(图标预览 https://lucide.dev/ );
       Phosphor 在 npm 包 @phosphor-icons/web 的 src/<weight>/style.css(.ph-fill.ph-<名字>:before { content: "\\e3d0" },
       预览 https://phosphoricons.com/ )。两套都可以从 https://registry.npmjs.org/<包名>/latest 里记的 tarball 地址取。
    2. 用 fontTools 把这个码点并进子集字体(fontTools 环境: ~/scratch/fontvenv, 见 docs/字库调研.md):
         pyftsubset <上游 ttf> --unicodes="E3D0,..." --output-file=tools/icons/<家族>/<子集>.ttf \\
             --name-IDs='*' --name-languages='*' --layout-features='' --no-hinting --notdef-outline
       (--unicodes 要写上子集里原有的全部码点 + 新码点; 子集是重新生成的, 不是追加的)
       Lucide 的坑: 它的 GSUB 表 fontTools 解析不了(ligSets 断言失败)。先用 TTFont 打开、把 reader.tables 里的
       GSUB / GPOS / GDEF 删掉另存一份(这样不会触发反编译), 再对那份做子集化 —— 图标字体用不到排版特性。
    3. 在下面 ICONS 表里加一行, 重跑本脚本。生成的 .c / .h 要提交。

输出格式: LVGL 9 的 lv_image_dsc_t, 颜色格式 LV_COLOR_FORMAT_A8(每像素 1 字节透明度)。LVGL 画 A8 图像时
把透明度当蒙版、颜色取对象的 style image_recolor, 所以同一个位图可以用任何颜色画(ui_util_img_create)。
每个图标是一整个 em 框(图标在框里的位置就是设计者定的, 比如播放三角为了视觉平衡略偏右), 界面上按 em 框居中,
不要按可见轮廓居中。渲染用 4 倍超采样再缩小, 边缘是抗锯齿的。
"""
import argparse
import hashlib
import os
import sys

from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ICON_ROOT = os.path.join(ROOT, "tools", "icons")
OUT_C = os.path.join(ROOT, "firmware", "components", "app_ui", "ui", "ui_img_icons.c")
OUT_H = os.path.join(ROOT, "firmware", "components", "app_ui", "ui", "ui_img_icons.h")

LUCIDE = "Lucide.subset.ttf"
FILL = "Phosphor-Fill.subset.ttf"
FONT_DIRS = {
    LUCIDE: os.path.join(ICON_ROOT, "lucide"),
    FILL: os.path.join(ICON_ROOT, "phosphor"),
}

# C 符号, 字体文件, 图标名, 码点, em 像素(必须是 4 的倍数), 用在哪
ICONS = [
    ("ui_img_skip_back",     LUCIDE, "skip-back",     0xE15F, 48, "底栏: 上一首"),
    ("ui_img_skip_forward",  LUCIDE, "skip-forward",  0xE160, 48, "底栏: 下一首"),
    ("ui_img_play",          LUCIDE, "play",          0xE13C, 40, "底栏: 播放(红色圆里)"),
    ("ui_img_pause",         LUCIDE, "pause",         0xE12E, 40, "底栏: 暂停(红色圆里)"),
    ("ui_img_chevron_right", LUCIDE, "chevron-right", 0xE06F, 28, "主页三张卡右上角的箭头"),
    ("ui_img_heart",         FILL,   "heart",         0xE2A8, 40, "主页: 我喜欢的音乐"),
    ("ui_img_chart",         FILL,   "chart-bar",     0xE150, 40, "主页: 热门歌曲"),
    ("ui_img_calendar",      FILL,   "calendar-blank", 0xE10A, 48, "主页: 日期无效时的替代图标"),
]

SS = 4                 # 超采样倍数
MISSING_CP = 0x0378    # 字体里肯定没有的码点: 用来认出"字形缺失时画出来的空框"


def render(font_path, cp, em):
    """把码点 cp 渲染成 em×em 的透明度图(基线在 em 框底边)。返回 PIL 'L' 图像。"""
    font = ImageFont.truetype(font_path, em * SS)
    big = Image.new("L", (em * SS, em * SS), 0)
    ImageDraw.Draw(big).text((0, em * SS), chr(cp), font=font, fill=255, anchor="ls")
    return big.resize((em, em), Image.LANCZOS)


def c_bytes(data, per_line=16):
    lines = []
    for i in range(0, len(data), per_line):
        lines.append("    " + ",".join(f"0x{b:02x}" for b in data[i:i + per_line]) + ",")
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--preview", metavar="目录", help="另外把每个图标存成 PNG(白色图标、透明底)")
    args = ap.parse_args()

    rendered = []
    for sym, fname, name, cp, em, usage in ICONS:
        if em % 4 != 0:
            sys.exit(f"{sym}: em 必须是 4 的倍数")
        font_path = os.path.join(FONT_DIRS[fname], fname)
        img = render(font_path, cp, em)
        if img.tobytes() == render(font_path, MISSING_CP, em).tobytes():
            sys.exit(f"{sym}: 子集字体 {fname} 里没有 {name}(U+{cp:04X}), 先把它并进子集字体")
        if max(img.tobytes()) == 0:
            sys.exit(f"{sym}: 渲染出来是空白的")
        rendered.append((sym, fname, name, cp, em, usage, img.tobytes()))
        if args.preview:
            os.makedirs(args.preview, exist_ok=True)
            png = Image.new("LA", (em, em), (255, 0))
            png.putalpha(img)
            png.save(os.path.join(args.preview, f"{name}.png"))

    def sha(fname):
        with open(os.path.join(FONT_DIRS[fname], fname), "rb") as f:
            return hashlib.sha256(f.read()).hexdigest()[:16]

    c = []
    c.append("/*")
    c.append(" * ui_img_icons.c —— 自生成的图标位图(勿手改; 再生成: tools/gen_icons.py)")
    c.append(" * 源: 线宽图标 Lucide 1.84.0(ISC License, Copyright (c) 2026 Lucide Icons and Contributors);")
    c.append(" *     实心图标 Phosphor Icons 2.1.2(MIT License, Copyright (c) 2020-2021 Phosphor Icons)")
    c.append(f" *   (子集字体在 tools/icons/lucide/ 与 tools/icons/phosphor/; {LUCIDE} sha256[:16]={sha(LUCIDE)}, {FILL} sha256[:16]={sha(FILL)})")
    c.append(" * 格式: LVGL 9 的 lv_image_dsc_t, LV_COLOR_FORMAT_A8(每像素 1 字节透明度)。颜色由界面用 style image_recolor 指定。")
    c.append(" * 每个图标是一整个 em 框, 按 em 框居中放置(不要按可见轮廓居中: 播放三角在框里略偏右是设计者的视觉平衡)。")
    c.append(" */")
    c.append('#include "ui_img_icons.h"')
    c.append("")
    c.append("/* A8 图像的像素是逐字节读的, 对齐没有硬性要求; 对齐到 4 只是稳妥 */")
    c.append("#define UI_IMG_ALIGN __attribute__((aligned(4)))")
    for sym, fname, name, cp, em, usage, data in rendered:
        c.append("")
        c.append(f"/* {name} (U+{cp:04X}), em {em}px, {usage} */")
        c.append(f"static const uint8_t {sym}_map[] UI_IMG_ALIGN = {{")
        c.append(c_bytes(data))
        c.append("};")
        c.append("")
        c.append(f"const lv_image_dsc_t {sym} = {{")
        c.append("    .header.cf = LV_COLOR_FORMAT_A8,")
        c.append(f"    .header.w = {em},")
        c.append(f"    .header.h = {em},")
        c.append(f"    .header.stride = {em},")
        c.append(f"    .data_size = {em * em},")
        c.append(f"    .data = {sym}_map,")
        c.append("};")

    h = []
    h.append("/*")
    h.append(" * ui_img_icons.h —— 界面用的现成图标(自生成, 勿手改; 再生成: tools/gen_icons.py)")
    h.append(" *")
    h.append(" * 图标统一取自现成图标库(声明见 docs/vendor-licenses.md): 线宽(镂空)的用 Lucide 1.84.0(ISC), 实心的用 Phosphor Icons 2.1.2(MIT)。")
    h.append(" * 要新图标不要手画: 按 tools/gen_icons.py 头部的说明, 把字形并进 tools/icons/ 下的子集字体再重新生成。")
    h.append(" *")
    h.append(" * 每个图标是一张 A8 图(只有透明度), 用 ui_util_img_create() 创建、用颜色参数着色;")
    h.append(" * 位图是整个 em 框, 要按 em 框居中放置。")
    h.append(" */")
    h.append("#pragma once")
    h.append("")
    h.append("#include \"lvgl.h\"")
    h.append("")
    h.append("#ifdef __cplusplus")
    h.append("extern \"C\" {")
    h.append("#endif")
    for sym, fname, name, cp, em, usage, data in rendered:
        w = "线宽版" if fname == LUCIDE else "实心"
        h.append("")
        h.append(f"/* {usage}: {name}, {w}, em {em}×{em} */")
        h.append(f"extern const lv_image_dsc_t {sym};")
    h.append("")
    h.append("#ifdef __cplusplus")
    h.append("}")
    h.append("#endif")

    with open(OUT_C, "w", encoding="utf-8") as f:
        f.write("\n".join(c) + "\n")
    with open(OUT_H, "w", encoding="utf-8") as f:
        f.write("\n".join(h) + "\n")
    total = sum(len(r[6]) for r in rendered)
    print(f"gen_icons: {len(rendered)} 个图标, 位图共 {total} 字节 -> {os.path.relpath(OUT_C, ROOT)} / {os.path.relpath(OUT_H, ROOT)}")


if __name__ == "__main__":
    main()
