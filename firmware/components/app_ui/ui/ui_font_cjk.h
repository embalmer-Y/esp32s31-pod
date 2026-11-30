/*
 * ui_font_cjk.h —— 自生成 CJK 字体(Noto Sans CJK SC, 4 位/像素)
 * 生成: python3 tools/gen_lv_font.py --size 18 --name ui_font_cjk18 --charset full --bpp 4 --bin
 * 只带 18px 一张(DESIGN.md §3.1: 24px 到时用同一工具生成常用字子集)。
 * 字体: Noto Sans CJK(SIL Open Font License 1.1), 声明见 docs/vendor-licenses.md。
 * 覆盖与体积: 见 DESIGN.md §3.1 与 docs/字库调研.md。
 */
#pragma once

#include "lvgl.h"

extern const lv_font_t ui_font_cjk18;
