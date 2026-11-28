#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gen_lv_font.py —— 用系统 TTF/TTC 生成 LVGL9 fmt_txt 字体 C 文件(A8 反走样)

搬自 esp-cube tools/gen_lv_font.py。背景: LVGL 内置 lv_font_source_han_sans_sc_16_cjk 是
面向日语的子集, 缺"语/设/蓝/唤"等常用简体字, 不可用于本产品 UI。
本脚本用 Pillow 渲染全 GB2312(6763 字)+ASCII+常用符号, 输出 lv_font_t。

用法(用【系统】python3 跑: 本机 /usr/bin/python3 自带 Pillow 12.1.1; IDF 的 Python 环境里
没有 Pillow, 也不要往里装):
    python3 tools/gen_lv_font.py [--size 18] [--name ui_font_cjk18]
    python3 tools/gen_lv_font.py --size 24 --name ui_font_cjk24 --no-gb2312-l2   # 24px 常用字子集(DESIGN.md §3.1)

字符范围(2026-11-28 起): 默认在"ASCII + 全 GB2312 汉字区 + 常用符号"之外, 再收 GB2312 的
  第 1 区(★☆▲△→ 等符号)、第 2 区(带圈数字等)、第 4/5 区(平假名 / 片假名)、第 6 区(希腊字母)、
  第 7 区(西里尔字母), 外加 ♪♫♥♡▶ 等符号和半角假名 —— 歌单里的歌名、歌手常有日文假名和俄文
  (2026-11-28 板上实测: 用户歌单里有日文、俄文的歌名和歌手), 原先的字库没有这些字。
  只要原来的范围加 --no-extra-rows。

注意:
  - 输出字体要求开 LV_FONT_FMT_TXT_LARGE(18px 全量位图 >1MB, 20bit bitmap_index 装不下);
    sdkconfig.defaults 已配置。
  - 字体出处与许可: Noto Sans CJK(SIL Open Font License 1.1)。本脚本会在生成的 .c 文件头
    写上出处声明(DESIGN.md §7.8); 许可全文与说明见 docs/vendor-licenses.md。
    换别的字体前先核实它的许可允许嵌入再分发。
  - 现有的 ui_font_cjk18.c 是 esp-cube 时期用同一脚本、同一字体生成的, 位图数据未重新生成
    (只在文件头补了出处声明); 重新生成后请 diff 确认只有时间戳/头注释变化再提交。
"""
import argparse
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

# 候选字体: 优先 Noto Sans CJK SC(观感好), 退化到 Droid 后备字体
FONT_CANDIDATES = [
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf",
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc",
]

# 字库额外收录的符号(界面文案会用到、但不在 ASCII/GB2312 汉字区里的)
EXTRA_SYMBOLS = (
    "·—…、。，？！：；“”‘’（）《》【】—～￥％℃→↑↓←"
    "播放暂停音量亮度设置网络连接配网登录二维码扫码过期刷新"
    "退出重新关于版本缓存正在加载失败重试成功等待已未"
    "退出登录我喜欢的音乐首歌手时长不可播稍后再试账号昵称"
    "载入骨架屏点亮红心吧整循环片段试听首全部进行"
    # 歌名 / 界面图标要用、GB2312 汉字区里没有的。只收在 Noto Sans CJK 里真有字形的
    # (2026-11-28 用 Pillow 逐个核对过: ⏸⏭▮▯❤ 等在这个字体里是空框, 不能收)
    "ー・♪♫♬♩♥♡▶◀‖〜°"
    # 半角假名(日文歌名里常见: ｗ ｡ ｢ 等)
    + "".join(chr(c) for c in range(0xFF61, 0xFFA0))
)


def gb2312_rows(rows):
    """GB2312 的若干个符号 / 外文区(区位码的区号): 1 符号, 2 数码, 4 平假名, 5 片假名, 6 希腊, 7 西里尔
    → unicode 集合"""
    chars = set()
    for r in rows:
        for lo in range(0xA1, 0xFF):
            try:
                chars.add(bytes([0xA0 + r, lo]).decode("gb2312"))
            except UnicodeDecodeError:
                pass
    return chars


def gb2312_charset():
    """全 GB2312 汉字区(区位 16..87) → unicode 集合"""
    chars = set()
    for hi in range(0xB0, 0xF8):
        for lo in range(0xA1, 0xFF):
            try:
                chars.add(bytes([hi, lo]).decode("gb2312"))
            except UnicodeDecodeError:
                pass
    return chars


def pick_font(px):
    for path in FONT_CANDIDATES:
        if not Path(path).exists():
            continue
        try:
            if path.endswith(".ttc"):
                # 遍历 face 找 SC(简体), 避免日文优先的默认 face
                for idx in range(8):
                    try:
                        f = ImageFont.truetype(path, px, index=idx)
                    except OSError:
                        break
                    full = " ".join(f.getname())
                    if "SC" in full or "Simplified" in full:
                        return f, f"{path}#{idx} {full}"
            f = ImageFont.truetype(path, px)
            return f, path
        except OSError:
            continue
    sys.exit("未找到可用 CJK 字体(fc-list :lang=zh 确认)")


def render_glyph(font, asc, ch):
    """单字形渲染 → (A8 bytes, adv_w*16, box_w, box_h, ofs_x, ofs_y_from_line_top)"""
    pad = 6
    adv = int(round(font.getlength(ch) * 16))
    canvas_w = int(font.getlength(ch)) + pad * 2 + 2
    canvas_h = font.size + pad * 2  # getmetrics 上限之内
    img = Image.new("L", (max(canvas_w, 4), max(canvas_h, 4)), 0)
    ImageDraw.Draw(img).text((pad, pad + asc), ch, font=font, fill=255, anchor="ls")
    bbox = img.getbbox()
    if bbox is None:
        return b"", adv, 0, 0, 0, 0
    x0, y0, x1, y1 = bbox
    crop = img.crop(bbox)
    ofs_x = x0 - pad
    ofs_y = y0 - pad  # 图内 y=0 即行顶(baseline 放在 asc), 直接就是距行顶偏移
    return crop.tobytes(), adv, x1 - x0, y1 - y0, ofs_x, ofs_y


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--size", type=int, default=18)
    ap.add_argument("--name", default="ui_font_cjk18")
    ap.add_argument("--out-dir", default="firmware/components/app_ui/ui")
    ap.add_argument("--no-gb2312-l2", action="store_true",
                    help="只留一级汉字(3755), 产物减半")
    ap.add_argument("--no-extra-rows", action="store_true",
                    help="不收 GB2312 的符号 / 假名 / 希腊 / 西里尔区(2026-11-28 之前的范围)")
    args = ap.parse_args()

    px = args.size
    font, src_path = pick_font(px)
    asc, desc = font.getmetrics()
    print(f"字体: {src_path}  size={px}  asc={asc} desc={desc}")

    chars = set(chr(c) for c in range(0x20, 0x7F))  # ASCII
    chars |= gb2312_charset()
    if args.no_gb2312_l2:
        # 区位 16..55 = 一级汉字
        chars = {c for c in chars if ord(c) < 0x10000 and (
            ord(c) < 0x4E00 or _in_level1(c))}
    chars |= set(EXTRA_SYMBOLS)
    if not args.no_extra_rows:
        chars |= gb2312_rows((1, 2, 4, 5, 6, 7))
    chars.discard("\x7F")
    cps = sorted(ord(c) for c in chars if ord(c) < 0x10000)  # unicode_list 为 uint16
    print(f"字符数: {len(cps)}")

    bitmaps = [b""]
    dscs = [(0, 0, 0, 0, 0, 0)]  # glyph 0 = 未定义占位
    total_bytes = 0
    for cp in cps:
        bm, adv, bw, bh, ox, oy = render_glyph(font, asc, chr(cp))
        bitmaps.append(bm)
        dscs.append((total_bytes, adv, bw, bh, ox, oy))
        total_bytes += len(bm)
    print(f"位图总量: {total_bytes/1024:.0f} KB (A8)")

    out_c = Path(args.out_dir) / f"{args.name}.c"
    out_h = Path(args.out_dir) / "ui_font_cjk.h"
    with open(out_c, "w", encoding="utf-8") as f:
        w = f.write
        w(f"/*\n * {args.name}.c —— 自生成 CJK 字体(勿手改; 再生成: tools/gen_lv_font.py)\n"
          f" * 源: {src_path} @ {px}px, A8, {len(cps)} 字符, "
          f"位图 {total_bytes/1024:.0f}KB\n"
          f" * 字体出处与许可: 由 Noto Sans CJK(SIL Open Font License 1.1)渲染生成的位图字库,\n"
          f" *   声明见 docs/vendor-licenses.md(DESIGN.md §7.8)\n"
          f" * 覆盖: ASCII + 全 GB2312 汉字区 + 常用符号" +
          ("" if args.no_extra_rows else " + GB2312 符号 / 数码 / 假名 / 希腊 / 西里尔区") + "\n"
          f" * 依赖: LV_FONT_FMT_TXT_LARGE=1 (位图超 1MB)\n */\n\n")
        w('#include "lvgl.h"\n\n')
        w(f"const uint8_t {args.name}_bitmap[] = {{\n")
        w("    /* glyph 0 未定义(零字节) */\n")
        for i, bm in enumerate(bitmaps[1:], 1):
            if bm:
                w(f"    /* U+{cps[i-1]:04X} {chr(cps[i-1])!r} */ " +
                  ",".join(f"0x{b:02X}" for b in bm) + ",\n")
            else:
                w(f"    /* U+{cps[i-1]:04X} {chr(cps[i-1])!r} */\n")
        w("};\n\n")
        w(f"const lv_font_fmt_txt_glyph_dsc_t {args.name}_glyph_dsc[] = {{\n")
        w("    {.bitmap_index = 0, .adv_w = 0, .box_w = 0, .box_h = 0, .ofs_x = 0, .ofs_y = 0},\n")
        for (bi, adv, bw, bh, ox, oy) in dscs[1:]:
            w(f"    {{.bitmap_index = {bi}, .adv_w = {adv}, .box_w = {bw}, "
              f".box_h = {bh}, .ofs_x = {ox}, .ofs_y = {oy}}},\n")
        w("};\n\n")
        # LVGL SPARSE_TINY: 二分查找键为 rcp = letter - range_start,
        # unicode_list 必须存【相对码点】(见 lv_font_fmt_txt.c:342/356)
        w(f"const uint16_t {args.name}_unicode_list[] = {{\n")
        for i in range(0, len(cps), 12):
            w("    " + ",".join(f"0x{cp - cps[0]:04X}" for cp in cps[i:i+12]) + ",\n")
        w("};\n\n")
        w(f"const lv_font_fmt_txt_cmap_t {args.name}_cmaps[] = {{\n"
          f"    {{.range_start = {cps[0]}, .range_length = {cps[-1]-cps[0]+1}, "
          f".glyph_id_start = 1,\n"
          f"     .unicode_list = {args.name}_unicode_list, .glyph_id_ofs_list = NULL, "
          f".list_length = {len(cps)},\n"
          f"     .type = LV_FONT_FMT_TXT_CMAP_SPARSE_TINY}},\n"
          f"}};\n\n")
        w(f"const lv_font_fmt_txt_dsc_t {args.name}_dsc = {{\n"
          f"    .glyph_bitmap = {args.name}_bitmap,\n"
          f"    .glyph_dsc = {args.name}_glyph_dsc,\n"
          f"    .cmaps = {args.name}_cmaps,\n"
          f"    .kern_dsc = NULL, .kern_scale = 0,\n"
          f"    .cmap_num = 1, .bpp = 8, .kern_classes = 0, .bitmap_format = 0,\n"
          f"    .stride = 0, .are_glyphs_dynamic_loaded = false,\n"
          f"}};\n\n")
        w(f"const lv_font_t {args.name} = {{\n"
          f"    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,\n"
          f"    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,\n"
          f"    .line_height = {asc + desc}, .base_line = {desc},\n")
        cap_h = render_glyph(font, asc, "H")[3]
        x_h = render_glyph(font, asc, "x")[3]
        w(f"#if LV_VERSION_CHECK(9, 6, 0) || LVGL_VERSION_MAJOR >= 10\n"
          f"    .cap_height = {cap_h}, .x_height = {x_h},\n#endif\n")
        w("    .subpx = LV_FONT_SUBPX_NONE,\n"
          "    .underline_position = -1, .underline_thickness = 1,\n"
          "#if LV_VERSION_CHECK(9, 3, 0)\n"
          "    .static_bitmap = 1,\n#endif\n"
          f"    .dsc = &{args.name}_dsc, .fallback = NULL, .user_data = NULL,\n"
          f"}};\n")
    with open(out_h, "w", encoding="utf-8") as f:
        f.write("/*\n * ui_font_cjk.h —— 自生成 CJK 字体(全 GB2312 + ASCII, A8)\n"
                " * 生成: python3 tools/gen_lv_font.py\n"
                " * 只带 18px 一张(DESIGN.md §3.1: 24px 到时用同一工具生成常用字子集)。\n"
                " * 字体: Noto Sans CJK(SIL Open Font License 1.1), 声明见 docs/vendor-licenses.md。\n */\n"
                "#pragma once\n\n"
                "#include \"lvgl.h\"\n\n"
                "extern const lv_font_t ui_font_cjk18;\n")
    print(f"输出: {out_c} ({out_c.stat().st_size/1e6:.1f} MB), {out_h}")


def _in_level1(c):
    """区位 16..55(一级常用汉字)判定: 用回 GB2312 编码试探"""
    try:
        b = c.encode("gb2312")
    except UnicodeEncodeError:
        return False
    return 0xB0 <= b[0] <= 0xD7


if __name__ == "__main__":
    main()
