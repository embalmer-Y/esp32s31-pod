/*
 * test_icons.c —— 播放器小图标(纯像素)回归(宿主, 自带 main)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -fno-omit-frame-pointer -Wall -Wextra -Wno-unused-parameter \
 *       -I firmware/components/app_ui/ui -o /tmp/test_icons \
 *       firmware/components/app_ui/test/test_icons.c firmware/components/app_ui/ui/ui_icons.c \
 *   && /tmp/test_icons
 *
 * 覆盖: 音柱的形状(哪些点在图形里、哪些点一定是背景色)、边缘超采样(过渡色的值在前景和背景之间)、
 * 不同尺寸、空指针, 以及大号日期数字(形状占比、两位数、渐变背景)。
 * (播放 / 暂停 / 上一首 / 下一首 / 红心 / 箭头等 2026-12-01 起改用现成图标(Lucide / Phosphor)的位图, 见 tools/gen_icons.py; 这里不再测。)
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "ui_icons.h"

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)

#define FG 0xF800      /* 红 */
#define BG 0x0000      /* 黑 */

static int is_fg(uint16_t px) { return (px & 0x1F) == 0 && ((px >> 11) & 0x1F) == 0x1F; }
static int is_bg(uint16_t px) { return px == BG; }

static void draw(ui_icon_t icon, int size, uint16_t *buf)
{
    ui_icon_draw(buf, size, icon, FG, BG);
}

static void test_shapes(void)
{
    uint16_t buf[48 * 48];

    draw(UI_ICON_BARS, 48, buf);
    CHECK(is_fg(buf[24 * 48 + 12]) && is_fg(buf[24 * 48 + 24]) && is_fg(buf[24 * 48 + 36]), "音柱: 中线三根都是前景");
    CHECK(is_fg(buf[8 * 48 + 24]) && is_bg(buf[8 * 48 + 12]) && is_bg(buf[8 * 48 + 36]), "音柱: 只有中间那根够高");
    CHECK(is_bg(buf[30 * 48 + 36]), "音柱: 右边那根最矮");
    CHECK(is_bg(buf[24 * 48 + 18]) && is_bg(buf[24 * 48 + 30]), "音柱: 根与根之间是背景");
}

static void test_edges(void)
{
    uint16_t buf[24 * 24];
    draw(UI_ICON_BARS, 24, buf);
    int mixed = 0;
    for (int i = 0; i < 24 * 24; i++) {
        if (!is_fg(buf[i]) && !is_bg(buf[i])) mixed++;
    }
    CHECK(mixed > 0, "边缘: 有超采样出来的过渡色");
    for (int i = 0; i < 24 * 24; i++) {
        /* 过渡色只能是红色分量的深浅: 蓝和绿必须是 0 */
        CHECK((buf[i] & 0x07FF) == 0, "边缘: 红底黑字的过渡色里不该有绿 / 蓝");
    }
    /* 画得进任意尺寸 */
    uint16_t small[9 * 9];
    draw(UI_ICON_BARS, 9, small);
    CHECK(is_fg(small[4 * 9 + 4]), "小尺寸(9px): 中间的柱子还在");
    CHECK(mixed < 24 * 24 / 2, "边缘: 过渡色只占少数");
}

static void test_guards(void)
{
    uint16_t buf[4] = { 1, 2, 3, 4 };
    ui_icon_draw(NULL, 4, UI_ICON_BARS, FG, BG);
    ui_icon_draw(buf, 0, UI_ICON_BARS, FG, BG);
    ui_icon_draw(buf, -3, UI_ICON_BARS, FG, BG);
    CHECK(buf[0] == 1 && buf[3] == 4, "防御: 空指针 / 尺寸不对时什么都不写");
    uint16_t b2[16];
    draw((ui_icon_t)99, 4, b2);            /* 不认识的图标: 按音柱处理(默认分支), 不越界 */
    CHECK(b2[0] == BG, "防御: 不认识的图标也能画");
}

static void test_digits(void)
{
    uint16_t buf[88 * 60];
    /* 0..9 每个数字都应有合理占比的前景像素, 且四角是背景 */
    for (int d = 0; d <= 9; d++) {
        ui_digits_draw(buf, 48, 56, d, FG, BG);
        int fg_cnt = 0;
        int mix_cnt = 0;
        for (int i = 0; i < 48 * 56; i++) {
            if (is_fg(buf[i])) fg_cnt++;
            else if (!is_bg(buf[i])) mix_cnt++;
        }
        CHECK(fg_cnt > 250 && fg_cnt < 1800, "大号数字: 笔画占比合理");
        CHECK(mix_cnt > 20, "大号数字: 有超采样抗锯齿过渡色");
        CHECK(is_bg(buf[0]) && is_bg(buf[47]) && is_bg(buf[55 * 48]) && is_bg(buf[55 * 48 + 47]),
              "大号数字: 四角是背景");
    }

    /* 两位数(如 30): 左右半区都应有前景像素 */
    ui_digits_draw(buf, 84, 56, 30, FG, BG);
    int left_fg = 0, right_fg = 0;
    for (int y = 0; y < 56; y++) {
        for (int x = 0; x < 42; x++) {
            if (is_fg(buf[y * 84 + x])) left_fg++;
        }
        for (int x = 42; x < 84; x++) {
            if (is_fg(buf[y * 84 + x])) right_fg++;
        }
    }
    CHECK(left_fg > 250 && right_fg > 250, "两位数 30: 左右两位均有前景笔画");

    /* 渐变背景: 顶行背景色 != 底行背景色 */
    uint16_t grad_top = 0x8000; /* 深红 */
    uint16_t grad_bot = 0x2000; /* 更暗红 */
    ui_digits_draw_grad(buf, 84, 56, 18, 0xFFFF, grad_top, grad_bot);
    CHECK(buf[0] == grad_top && buf[55 * 84] == grad_bot, "渐变背景: 顶底边色与参数一致");

    /* 防御: 空指针与非法尺寸 */
    ui_digits_draw(NULL, 48, 56, 5, FG, BG);
    ui_digits_draw(buf, 0, 56, 5, FG, BG);
    ui_digits_draw(buf, 48, -1, 5, FG, BG);
}

int main(void)
{
    int n = 0;
    printf("test_icons:\n");
    printf("  形状\n");    test_shapes(); n++;
    printf("  边缘\n");    test_edges();  n++;
    printf("  防御\n");    test_guards(); n++;
    printf("  大号数字\n"); test_digits(); n++;
    if (s_fail == 0) printf("PASS (%d groups)\n", n);
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
