/*
 * cube_qr.h —— 文本 → 二维码 → 界面约定的模块位图(L0; 全层可用)
 *
 * 配网页的地址码(app_prov_web → main/ui_port_model.c)和登录码(app_session)都要把
 * qrcodegen 的结果变成同一种位图交给屏幕, 这段打包只写在这里一处。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 把文本编成二维码(纠错等级 M, 版本 1~10, 自动选掩码), 打包成界面约定的模块位图
 * (ui_model.h 里的格式): 1 位/模块, 行优先, 每行从所在字节的最高位起, 1 = 黑。
 * 模块 (x, y) → 第 (y*n+x)/8 字节的第 7-(y*n+x)%8 位。
 *   bits/cap   调用方给的缓冲(要装得下 10 版的码, cap ≥ 512)
 *   out_size   边长的模块数(21, 25, 29 …)
 * 返回 false = 编码失败或放不下(此时 bits 被清零)。缓冲由调用方持有 */
bool cube_qr_encode(const char *text, uint8_t *bits, size_t cap, uint8_t *out_size);

/* 读位图里的一个模块(1 = 黑)。x / y 须在 0..n-1 内 */
static inline bool cube_qr_module(const uint8_t *bits, int n, int x, int y)
{
    int i = y * n + x;
    return ((bits[i >> 3] >> (7 - (i & 7))) & 1) != 0;
}

#ifdef __cplusplus
}
#endif
