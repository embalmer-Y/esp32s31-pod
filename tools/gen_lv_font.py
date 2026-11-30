#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gen_lv_font.py —— 用系统 TTF/TTC 生成 LVGL9 fmt_txt 字体(可 1/2/4/8 位/像素)

搬自 esp-cube tools/gen_lv_font.py。背景: LVGL 内置 lv_font_source_han_sans_sc_16_cjk 是
面向日语的子集, 缺"语/设/蓝/唤"等常用简体字, 不可用于本产品 UI。
本脚本用 Pillow 渲染字符集, 输出 lv_font_t。

用法(用【系统】python3 跑: 本机 /usr/bin/python3 自带 Pillow 12.1.1; IDF 的 Python 环境里
没有 Pillow, 也不要往里装):
    python3 tools/gen_lv_font.py [--size 18] [--name ui_font_cjk18]
    python3 tools/gen_lv_font.py --size 18 --bpp 4 --charset full --bin   # 现在用的这一套
    python3 tools/gen_lv_font.py --size 24 --name ui_font_cjk24 --no-gb2312-l2   # 24px 常用字子集(DESIGN.md §3.1)

字符集(2026-11-28 起): 默认在"ASCII + 全 GB2312 汉字区 + 常用符号"之外, 再收 GB2312 的
  第 1 区(★☆▲△→ 等符号)、第 2 区(带圈数字等)、第 4/5 区(平假名 / 片假名)、第 6 区(希腊字母)、
  第 7 区(西里尔字母), 外加 ♪♫♥♡▶ 等符号和半角假名 —— 歌单里的歌名、歌手常有日文假名和俄文
  (2026-11-28 板上实测: 用户歌单里有日文、俄文的歌名和歌手), 原先的字库没有这些字。
  只要原来的范围加 --no-extra-rows。
字符集(2026-11-30 起, --charset full): 再加
  谚文(全部 11,172 个音节 + 谚文字母)、拉丁扩展(欧洲各语种字母与声调符号)、一般标点 / 货币 /
  箭头 / 数学 / 几何符号、CJK 扩展 A(6,592 个生僻汉字 —— 中文歌名里常见)。
  选型依据与实测数据见 docs/字库调研.md。

位深(--bpp): LVGL 的 fmt_txt PLAIN 格式支持 1/2/4/8 位/像素, 打包方式是"每像素 bpp 位、高位在前、
  **行间不补齐**"(奇数宽的一行会跨字节)。4 位 = 16 级灰度, 18px 下与 8 位几乎看不出差别, 体积减半。

位图放哪(--bin): 默认把位图写成十六进制数组进 .c; 加 --bin 则写成独立的 .bin 文件, 由同名的 .S
  用 .incbin 嵌进镜像 —— 4.4MB 的数据写成十六进制文本会变成约 24MB 的源文件, 编译慢、git 里也难看。
  (注意: 别用 IDF 的 target_add_binary_data —— 它把文件转成逐字节的 .byte 汇编, 4.4MB 会让 CMake 慢到不可用。)

注意:
  - 输出字体要求开 LV_FONT_FMT_TXT_LARGE(位图超 1MB, 20bit bitmap_index 装不下); sdkconfig.defaults 已配置。
  - 字体出处与许可: Noto Sans CJK(SIL Open Font License 1.1)。本脚本会在生成的 .c 文件头
    写上出处声明(DESIGN.md §7.8); 许可全文与说明见 docs/vendor-licenses.md。
    换别的字体前先核实它的许可允许嵌入再分发。
  - 重新生成后要 diff 确认: 位图数据本身会变(那是预期的), 描述表 / 码点表只应随字符集变。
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


def block(a, b):
    """码点区间 → unicode 集合(闭区间)"""
    return {chr(c) for c in range(a, b + 1)}


def base_charset(no_extra_rows):
    """2026-11-28 之前的范围: ASCII + 全 GB2312 汉字区 + 符号 + (可选)符号/数码/假名/希腊/西里尔区"""
    chars = set(chr(c) for c in range(0x20, 0x7F))  # ASCII
    chars |= gb2312_charset()
    chars |= set(EXTRA_SYMBOLS)
    if not no_extra_rows:
        chars |= gb2312_rows((1, 2, 4, 5, 6, 7))
    chars.discard("\x7F")
    return chars


def full_charset(no_extra_rows):
    """2026-11-30 的扩展范围(base + 谚文 + 拉丁扩展 + 一般标点/货币/箭头/数学/几何 + 汉字全集)

    汉字这一块是**整个 CJK 统一表意文字**(U+4E00~U+9FFF, 20,902 个), 不是只有 GB2312 那 6,763 个 ——
    GB2312 只有简体, 繁体字(熱、門、愛、國…)和歌名里的生僻字都不在里面(2026-11-30 离线核对时发现:
    按 GB2312 收, "熱門"两个字压根不在字库里)。再加 CJK 扩展 A(6,592 个更生僻的)。"""
    chars = base_charset(no_extra_rows)
    chars |= block(0xAC00, 0xD7A3)     # 谚文音节(全部 11,172 个)
    chars |= block(0x3130, 0x318F)     # 谚文兼容字母
    chars |= block(0x1100, 0x11FF)     # 谚文字母
    chars |= block(0xA0, 0x24F)        # 拉丁扩展 + 变音符号
    chars |= block(0x250, 0x2AF)       # 别的修饰字母
    chars |= block(0x300, 0x36F)       # 组合附加符号
    chars |= block(0x1E00, 0x1EFF)     # 拉丁扩展补充
    chars |= block(0x2000, 0x206F)     # 一般标点
    chars |= block(0x20A0, 0x20CF)     # 货币
    chars |= block(0x2190, 0x21FF)     # 箭头
    chars |= block(0x2200, 0x22FF)     # 数学
    chars |= block(0x25A0, 0x25FF)     # 几何图形
    chars |= block(0x4E00, 0x9FFF)     # CJK 统一表意文字(简体 + 繁体 + 常见生僻字, 20,902 个)
    chars |= block(0x3400, 0x4DBF)     # CJK 扩展 A(更生僻的汉字, 6,592 个)
    chars |= block(0xFF01, 0xFF60)     # 全角 ASCII(ＡＢＣ１２３！？ —— 中文歌名里常见)
    chars |= block(0xFFE0, 0xFFE6)     # 全角符号(￥ ￠ ￡ ￢ ￣ ￥)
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


def pack_bitmap(bm, bpp):
    """把 A8 位图打包成 LVGL fmt_txt PLAIN 格式: 每像素 bpp 位、高位在前、**行间不补齐**。

    (LVGL 的读法: bpp=4 时两个像素一字节, 高半字节在前; 奇数宽的一行剩下的半字节归下一行 ——
     所以整张图是一条连续的位流, 不能按行补齐。bpp=1/2 同理, 只是读的时候按 8/bpp 个一组取。)

    取值: LVGL 的 opaN_table[i] = i * (255 / (2^bpp - 1)), 所以反推是 level = round(alpha * (2^bpp-1) / 255);
    取 level 之后 LVGL 再乘回去, 误差最多半级。**注意别把已经量化过的值再右移一次** ——
    那样高位全丢, 字会整个变成透明(2026-11-30 上板踩过: 屏上有排版但一个字都看不见)。"""
    if bpp >= 8:
        return bm
    levels = (1 << bpp) - 1
    acc = 0
    bits = 0
    out = bytearray()
    for v in bm:
        acc = (acc << bpp) | ((v * levels + 127) // 255)
        bits += bpp
        if bits == 8:
            out.append(acc & 0xFF)
            bits = 0
            acc = 0
    if bits:
        out.append(acc & 0xFF)
    return bytes(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--size", type=int, default=18)
    ap.add_argument("--name", default="ui_font_cjk18")
    ap.add_argument("--out-dir", default="firmware/components/app_ui/ui")
    ap.add_argument("--no-gb2312-l2", action="store_true",
                    help="只留一级汉字(3755), 产物减半")
    ap.add_argument("--no-extra-rows", action="store_true",
                    help="不收 GB2312 的符号 / 假名 / 希腊 / 西里尔区(2026-11-28 之前的范围)")
    ap.add_argument("--charset", default="current", choices=("current", "full"),
                    help="current = 2026-11-28 的范围; full = 再加谚文 / 拉丁扩展 / 生僻汉字(2026-11-30)")
    ap.add_argument("--bpp", type=int, default=8, choices=(1, 2, 4, 8),
                    help="位深: 每像素几位(4 = 16 级灰度, 体积约为 8 位的一半)")
    ap.add_argument("--bin", action="store_true",
                    help="位图写成独立的 .bin 文件, 由同名的 .S 用 .incbin 嵌进镜像(源文件小得多)")
    args = ap.parse_args()

    px = args.size
    font, src_path = pick_font(px)
    asc, desc = font.getmetrics()
    print(f"字体: {src_path}  size={px}  asc={asc} desc={desc}")

    chars = full_charset(args.no_extra_rows) if args.charset == "full" else base_charset(args.no_extra_rows)
    if args.no_gb2312_l2:
        # 区位 16..55 = 一级汉字
        chars = {c for c in chars if ord(c) < 0x10000 and (
            ord(c) < 0x4E00 or _in_level1(c))}
    cps = sorted(ord(c) for c in chars if ord(c) < 0x10000)  # unicode_list 为 uint16
    print(f"字符集: {args.charset}   字符数: {len(cps)}   位深: {args.bpp} 位/像素")

    bitmaps = [b""]      # glyph 0 = 未定义占位
    dscs = [(0, 0, 0, 0, 0, 0)]
    total_bytes = 0
    for cp in cps:
        bm, adv, bw, bh, ox, oy = render_glyph(font, asc, chr(cp))
        packed = pack_bitmap(bm, args.bpp) if bm else b""
        bitmaps.append(packed)
        dscs.append((total_bytes, adv, bw, bh, ox, oy))
        total_bytes += len(packed)
    print(f"位图总量: {total_bytes/1024:.0f} KB ({args.bpp} 位/像素)")

    out_dir = Path(args.out_dir)
    out_c = out_dir / f"{args.name}.c"
    out_h = out_dir / "ui_font_cjk.h"

    if args.bin:
        # 位图单独放 .bin, 由同名的 .S 用 .incbin 嵌进镜像
        out_bin = out_dir / f"{args.name}.bin"
        out_bin.write_bytes(b"".join(bitmaps))
        # .S 的内容是固定的, 但每次都重写一遍: .bin 变了的时候 .S 的时间戳也跟着变,
        # 构建系统才知道要重新汇编(否则镜像里会留着旧位图)
        out_s = out_dir / f"{args.name}.S"
        out_s.write_text(
            "/* 位图数据用 .incbin 嵌进镜像(由 tools/gen_lv_font.py --bin 生成, 勿手改)\n"
            " * 位图在 flash 里, 不占 RAM; .incbin 只是把它原样搬进镜像, 不改一个字节。\n"
            f" * .incbin 的相对路径由构建系统的 -I(组件的 ui 目录)解析。 */\n"
            "    .section .rodata\n"
            f"    .global _binary_{args.name}_bin_start\n"
            f"    .global _binary_{args.name}_bin_end\n"
            "    .balign 4\n"
            f"_binary_{args.name}_bin_start:\n"
            f'    .incbin "{args.name}.bin"\n'
            f"_binary_{args.name}_bin_end:\n"
            "    .balign 4\n", encoding="utf-8")
        print(f"输出: {out_bin} ({out_bin.stat().st_size/1e6:.2f} MB), {out_s}, {out_c}")

    with open(out_c, "w", encoding="utf-8") as f:
        w = f.write
        cover = ("ASCII + 全 GB2312 汉字区 + 常用符号" +
                 ("" if args.no_extra_rows else " + GB2312 符号 / 数码 / 假名 / 希腊 / 西里尔区"))
        if args.charset == "full":
            cover += " + 谚文(全部音节) + 拉丁扩展 + 一般标点 / 货币 / 箭头 / 数学 / 几何 + CJK 扩展 A(生僻汉字)"
        w(f"/*\n * {args.name}.c —— 自生成 CJK 字体(勿手改; 再生成: tools/gen_lv_font.py)\n"
          f" * 源: {src_path} @ {px}px, {args.bpp} 位/像素, {len(cps)} 字符, "
          f"位图 {total_bytes/1024:.0f}KB\n"
          f" * 字体出处与许可: 由 Noto Sans CJK(SIL Open Font License 1.1)渲染生成的位图字库,\n"
          f" *   声明见 docs/vendor-licenses.md(DESIGN.md §7.8)\n"
          f" * 覆盖: {cover}\n"
          f" * 依赖: LV_FONT_FMT_TXT_LARGE=1 (位图超 1MB)\n */\n\n")
        w('#include "lvgl.h"\n\n')
        if args.bin:
            w(f"/* 位图在 .S 里(.incbin), 符号由汇编文件定义 */\n"
              f"extern const uint8_t _binary_{args.name}_bin_start[];\n"
              f"extern const uint8_t _binary_{args.name}_bin_end[];\n\n")
        else:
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
        bitmap_ref = (f"_binary_{args.name}_bin_start" if args.bin else f"{args.name}_bitmap")
        w(f"const lv_font_fmt_txt_dsc_t {args.name}_dsc = {{\n"
          f"    .glyph_bitmap = {bitmap_ref},\n"
          f"    .glyph_dsc = {args.name}_glyph_dsc,\n"
          f"    .cmaps = {args.name}_cmaps,\n"
          f"    .kern_dsc = NULL, .kern_scale = 0,\n"
          f"    .cmap_num = 1, .bpp = {args.bpp}, .kern_classes = 0, .bitmap_format = 0,\n"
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
        f.write("/*\n * ui_font_cjk.h —— 自生成 CJK 字体(Noto Sans CJK SC, 4 位/像素)\n"
                " * 生成: python3 tools/gen_lv_font.py --size 18 --name ui_font_cjk18 --charset full --bpp 4 --bin\n"
                " * 只带 18px 一张(DESIGN.md §3.1: 24px 到时用同一工具生成常用字子集)。\n"
                " * 字体: Noto Sans CJK(SIL Open Font License 1.1), 声明见 docs/vendor-licenses.md。\n"
                " * 覆盖与体积: 见 DESIGN.md §3.1 与 docs/字库调研.md。\n */\n"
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
