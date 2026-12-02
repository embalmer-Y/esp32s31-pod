/*
 * ui_dither.h —— 带抖动的竖向渐变(纯像素, 输出 RGB565), 给主页卡片的底色用(不依赖 LVGL, 宿主可测)
 *
 * 为什么要有它(2026-11-30 夜): 这块屏是 16 位色(RGB565: 红、蓝各 32 级, 绿 64 级)。LVGL 的软件渲染器画渐变时
 * 每一行算一次颜色、不做抖动, 直接量化到 16 位 —— 颜色范围小的渐变就只剩几级, 整张卡片看起来是几条平的色带
 * (用户在真机上看到"渐变像是多个色块"; 例: 热门歌曲卡 #2E2E3A → #1B1B24, 红色只变 19, 量化后 2 ~ 3 级)。
 * 这里的做法: 每个像素在 8 位精度上算颜色, 加上 8×8 有序抖动(Bayer)再量化 —— 相邻像素在两个量化级之间交替,
 * 肉眼看起来是连续的。
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 把 0xRRGGBB 量化成 RGB565(与 LVGL 的 lv_color_to_u16 同一种取整), 不抖动 */
uint16_t ui_dither_rgb565(uint32_t hex);

/* 渐变上的一个像素: t255 是它在渐变上的位置(0 ~ 255), (x, y) 是它在整张图里的坐标(决定抖动图案, 要与周围的像素连续)。
 * 用来给贴在渐变上的小图(比如箭头)画底色, 让它的底色与卡片渐变严丝合缝 */
uint16_t ui_dither_pixel(uint32_t c_top, uint32_t c_bot, int t255, int x, int y);

/* 在 dst 里画一块从上 c_top 到下 c_bot 的竖向渐变: 宽 w、高 h 个像素, 每行 stride 个像素。
 * 四个角按 radius 做圆角, 圆角之外全部填 corner_bg(用来把方形的画布贴在圆角卡片里: 外面露出的是页面底色)。
 * radius <= 0 表示不做圆角。dst == NULL 时什么都不做。 */
void ui_dither_vgradient(uint16_t *dst, int w, int h, int stride,
                         uint32_t c_top, uint32_t c_bot, int radius, uint32_t corner_bg);

#ifdef __cplusplus
}
#endif
