/*
 * ui_qr_draw.h —— 把二维码的模块位图画成屏幕像素(纯 C, 不依赖 LVGL; 宿主可测, 见 test/)
 *
 * 位图格式是 ui_model.h 里的约定(1 位/模块, 行优先, 每行从所在字节的最高位起, 1 = 黑;
 * 设备侧由 cube_qr_encode 生成)。这里直接往 LVGL 画布的 RGB565 缓冲里写, 绕过 LVGL 的
 * 绘图 API: 没有抗锯齿、没有缩放插值, 每个模块是边长为整数像素的纯色方块 —— 二维码要的
 * 正是这种锐利边缘。画完由调用方 invalidate 画布。
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 把 n×n 模块的二维码写进 canvas_px × canvas_px 的 RGB565 缓冲: 白底黑码, 每模块 px 像素,
 * 码在画布里居中, 两侧剩余的白色就是静区(扫码器要求码四周有空白)。
 *   bits 为 NULL 或 n <= 0: 整张铺白(没有码可画)
 *   码放不下(n * px > canvas_px): 自动缩小模块, 四周至少留 6 像素 */
void ui_qr_draw(uint16_t *buf_rgb565, int canvas_px, const uint8_t *bits, int n, int px);

#ifdef __cplusplus
}
#endif
