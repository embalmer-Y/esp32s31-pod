/*
 * test_dither.c —— 带抖动的竖向渐变(纯像素)回归(宿主, 自带 main)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -fno-omit-frame-pointer -Wall -Wextra -Wno-unused-parameter \
 *       -I firmware/components/app_ui/ui -o /tmp/test_dither \
 *       firmware/components/app_ui/test/test_dither.c firmware/components/app_ui/ui/ui_dither.c \
 *   && /tmp/test_dither
 *
 * 覆盖: 颜色范围很小的渐变不再只剩几级(一列里不同颜色的个数 / 每个 8×8 块的平均值贴着理想值);
 *       纯色时输出只在理想刻度相邻的两级之间; 圆角之外是 corner_bg、圆角之内不是; 行跨度; NULL 与非法尺寸。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#include "ui_dither.h"

static int s_fail;

static void check(int ok, const char *what)
{
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) s_fail++;
}

static void unpack(uint16_t c, int *r, int *g, int *b)
{
    *r = (c >> 11) & 0x1F;
    *g = (c >> 5) & 0x3F;
    *b = c & 0x1F;
}

/* 一个 8×8 块(一个完整的抖动周期)的平均色, 换回 0 ~ 255, 乘 10 避免小数 */
static void block_avg(const uint16_t *buf, int stride, int x0, int y0, long *r10, long *g10, long *b10)
{
    long sr = 0, sg = 0, sb = 0;
    for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 8; x++) {
            int r, g, b;
            unpack(buf[(y0 + y) * stride + x0 + x], &r, &g, &b);
            sr += r * 8;
            sg += g * 4;
            sb += b * 8;
        }
    }
    *r10 = sr * 10 / 64;
    *g10 = sg * 10 / 64;
    *b10 = sb * 10 / 64;
}

static int iabs(int v)
{
    return v < 0 ? -v : v;
}

int main(void)
{
    printf("test_dither:\n");

    /* 1. 热门歌曲卡的渐变: #2E2E3A -> #1B1B24, 214 行。不抖动的话红色只有 2 ~ 3 级 */
    {
        enum { W = 64, H = 216 };
        static uint16_t buf[W * H];
        ui_dither_vgradient(buf, W, H, W, 0x2E2E3A, 0x1B1B24, 0, 0x000000);
        int distinct = 0;
        uint16_t seen[64];
        for (int y = 0; y < H; y++) {
            uint16_t c = buf[y * W + 8];
            int found = 0;
            for (int i = 0; i < distinct; i++) found = found || (seen[i] == c);
            if (!found && distinct < 64) seen[distinct++] = c;
        }
        int worst10 = 0;
        for (int y0 = 0; y0 + 8 <= H; y0 += 8) {
            long r10, g10, b10;
            block_avg(buf, W, 0, y0, &r10, &g10, &b10);
            int t = (y0 + 3.5f) * 255 / (H - 1);
            int er10 = (int)(r10 - (0x2E + (0x1B - 0x2E) * t / 255) * 10);
            int eg10 = (int)(g10 - (0x2E + (0x1B - 0x2E) * t / 255) * 10);
            int eb10 = (int)(b10 - (0x3A + (0x24 - 0x3A) * t / 255) * 10);
            if (iabs(er10) > worst10) worst10 = iabs(er10);
            if (iabs(eg10) > worst10) worst10 = iabs(eg10);
            if (iabs(eb10) > worst10) worst10 = iabs(eb10);
        }
        printf("  一列里不同颜色的个数 %d(不抖动只有 5 左右), 每个 8x8 块的平均色与理想值最大差 %d/2550\n", distinct, worst10);
        check(distinct >= 12, "小范围渐变不再是几条色带");
        check(worst10 <= 60, "每个 8x8 块的平均颜色贴着理想值(误差不超过一个量化级: 红 8/255)");
    }

    /* 2. 纯色(两端相同): 每个像素只落在理想刻度相邻的两级里, 平均值贴着理想值 */
    {
        enum { W = 32, H = 32 };
        static uint16_t buf[W * H];
        ui_dither_vgradient(buf, W, H, W, 0x2E2E3A, 0x2E2E3A, 0, 0);
        int ok = 1;
        for (int i = 0; i < W * H; i++) {
            int r, g, b;
            unpack(buf[i], &r, &g, &b);
            /* 理想刻度: 红 46*31/255 = 5.59, 绿 46*63/255 = 11.36, 蓝 58*31/255 = 7.05 */
            /* 蓝 58*31/255 = 7.05, 抖动后绝大部分是 7、少数是 8 */
            ok = ok && (r == 5 || r == 6) && (g == 11 || g == 12) && (b == 7 || b == 8);
        }
        check(ok, "纯色时每个像素在理想刻度相邻的两级之间");
        long r10, g10, b10;
        block_avg(buf, W, 0, 0, &r10, &g10, &b10);
        /* 换成"刻度"来比(量化后每一级是 8 或 4, 最大只到 248 / 252, 所以不能直接拿 0 ~ 255 的原值比):
         * 理想刻度 红 5.59、绿 11.36、蓝 7.05, 容差半级 */
        check(iabs((int)(r10 * 100 / 80 - 559)) <= 50 && iabs((int)(g10 * 100 / 40 - 1136)) <= 50 &&
              iabs((int)(b10 * 100 / 80 - 705)) <= 50,
              "纯色 8x8 块的平均刻度贴着理想刻度(红 5.59 绿 11.36 蓝 7.05, 乘 100)");
        check(ui_dither_rgb565(0x2E2E3A) == (uint16_t)(0x06 << 11 | 0x0B << 5 | 0x07), "0x2E2E3A 的 RGB565 值");
        check(ui_dither_rgb565(0xFF0000) == 0xF800 && ui_dither_rgb565(0x00FF00) == 0x07E0 &&
              ui_dither_rgb565(0xFFFFFF) == 0xFFFF && ui_dither_rgb565(0x000000) == 0x0000, "纯红 / 绿 / 白 / 黑");
    }

    /* 3. 圆角: 角上是 corner_bg, 圆角之内不是; 行跨度 */
    {
        enum { W = 60, H = 40, R = 8 };
        static uint16_t buf[W * H];
        ui_dither_vgradient(buf, W, H, W, 0xAA2228, 0x521016, R, 0x0A0A0A);
        uint16_t bg = ui_dither_rgb565(0x0A0A0A);
        check(buf[0] == bg && buf[W - 1] == bg && buf[(H - 1) * W] == bg && buf[H * W - 1] == bg, "四个角是 corner_bg");
        check(buf[R * W + R] != bg && buf[W / 2] != bg && buf[W / 2 + (H - 1) * W] != bg &&
              buf[H / 2 * W] != bg, "圆角以内(弧心 / 上边中点 / 下边中点 / 左边中点)不是 corner_bg");
        int r, g, b;
        unpack(buf[R * W + R], &r, &g, &b);
        check(r >= 18 && r <= 19, "左上弧心处(第 8 行, 渐变到 152/255)的红色落在理想刻度 18.5 的两级之间(18 / 19)");
        static uint16_t wide[W * H * 2];
        ui_dither_vgradient(wide, W, H, W * 2, 0x112233, 0x445566, 0, 0);
        int differs = 0;
        for (int y = 0; y < H; y++) {
            for (int x = 0; x < W; x++) {
                int r1, g1, b1, r2, g2, b2;
                unpack(wide[y * W * 2 + x], &r1, &g1, &b1);
                unpack(buf[y * W + x], &r2, &g2, &b2);
                differs = differs || (r1 != r2);
            }
        }
        check(differs, "按 stride 写行(第二张图与第一张不是同一块数据)");
    }

    /* 4. 防御 */
    {
        ui_dither_vgradient(NULL, 10, 10, 10, 0, 0, 0, 0);
        static uint16_t buf[16];
        memset(buf, 0x55, sizeof(buf));
        ui_dither_vgradient(buf, 0, 10, 10, 0, 0, 0, 0);
        ui_dither_vgradient(buf, 10, 10, 5, 0, 0, 0, 0);
        check(buf[0] == 0x5555, "空指针 / 非法尺寸什么都不写");
    }

    printf(s_fail ? "test_dither: FAIL\n" : "test_dither: PASS\n");
    return s_fail ? 1 : 0;
}
