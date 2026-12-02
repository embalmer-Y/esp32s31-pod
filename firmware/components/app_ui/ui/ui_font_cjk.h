/*
 * ui_font_cjk.h —— 自生成 CJK 字体(Noto Sans CJK SC, 4 位/像素)
 * 生成: python3 tools/gen_lv_font.py --size 18 --name ui_font_cjk18 --charset full --bpp 4 --bin
 * 全机只有 18px 这一张字号(用户 2026-11-30 定: 不做 24px; 见 DESIGN.md §3.1)。
 * 字体: Noto Sans CJK(SIL Open Font License 1.1), 声明见 docs/vendor-licenses.md。
 * 覆盖与体积: 见 DESIGN.md §3.1 与 docs/字库调研.md。
 */
#pragma once

#include "lvgl.h"

extern const lv_font_t ui_font_cjk18;
