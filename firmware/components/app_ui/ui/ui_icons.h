/*
 * ui_icons.h —— 还在手画的两个像素图形(纯 C, 宿主可测): "正在播放"的音柱、主页的大号日期数字
 *
 * 2026-12-01 起界面上的图标一律用现成的(线宽用 Lucide、实心用 Phosphor, 见 ui_img_icons.h / tools/gen_icons.py), 不再手画 ——
 * 用户原话: "我们整体的UI图标样式可以直接在网上下载现成的"。这里只剩两样不算"图标"的:
 *   - 音柱: 单曲页的播放动画是同一组柱子在动, 列表行里的"正在播放"标记用同一个形状;
 *   - 大号日期数字: 是字形不是图标, 要和 18px 正文拉开层次才自己画的。
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UI_ICON_BARS = 0,       /* 三根高矮不一的竖条(正在播放) */
} ui_icon_t;

/* 把图标画进 buf(RGB565, size×size, 行优先)。图标用前景色 fg, 其余是背景色 bg。
 * 边缘做 2×2 超采样, 小尺寸下不毛糙 */
void ui_icon_draw(uint16_t *buf, int size, ui_icon_t icon, uint16_t fg, uint16_t bg);

/* 把大号圆头粗线数字(0..99, 用于主页"每日推荐"大号日期)画进 buf(RGB565, w×h, 行优先)。
 * 背景支持纵向线性渐变(bg_top -> bg_bot; 同色即纯色), 边缘 2×2 超采样抗锯齿 */
void ui_digits_draw_grad(uint16_t *buf, int w, int h, int value,
                         uint16_t fg, uint16_t bg_top, uint16_t bg_bot);

/* 纯色背景便捷版 */
void ui_digits_draw(uint16_t *buf, int w, int h, int value, uint16_t fg, uint16_t bg);

#ifdef __cplusplus
}
#endif
