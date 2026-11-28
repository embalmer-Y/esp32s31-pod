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
 * 覆盖: 每个图标的形状(哪些点在图形里、哪些点一定是背景色)、边缘超采样(过渡色的值在前景和背景
 * 之间)、不同尺寸、空指针。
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
    /* 播放: 三角形 —— 左边中部是前景, 中间偏右是前景, 右上角和左上角是背景 */
    draw(UI_ICON_PLAY, 48, buf);
    CHECK(is_fg(buf[24 * 48 + 14]) && is_fg(buf[24 * 48 + 20]), "播放: 中线左侧、三角内部是前景");
    CHECK(is_fg(buf[24 * 48 + 30]), "播放: 中线靠右仍在三角里");
    CHECK(is_bg(buf[2 * 48 + 2]) && is_bg(buf[2 * 48 + 45]) && is_bg(buf[45 * 48 + 45]), "播放: 三个角是背景");
    CHECK(is_bg(buf[24 * 48 + 46]), "播放: 最右边是背景");

    /* 暂停: 两根竖条 —— 条内是前景, 中缝和两侧是背景 */
    draw(UI_ICON_PAUSE, 48, buf);
    CHECK(is_fg(buf[24 * 48 + 15]) && is_fg(buf[24 * 48 + 31]), "暂停: 两根条里是前景");
    CHECK(is_bg(buf[24 * 48 + 24]) && is_bg(buf[24 * 48 + 5]) && is_bg(buf[24 * 48 + 43]), "暂停: 中缝和两侧是背景");
    CHECK(is_bg(buf[3 * 48 + 15]) && is_bg(buf[45 * 48 + 15]), "暂停: 条的上下是背景");

    /* 下一首: 小三角 + 竖条 */
    draw(UI_ICON_NEXT, 48, buf);
    CHECK(is_fg(buf[24 * 48 + 16]) && is_fg(buf[24 * 48 + 34]), "下一首: 三角和竖条里是前景");
    CHECK(is_bg(buf[24 * 48 + 30]), "下一首: 三角和竖条之间是背景");
    CHECK(is_bg(buf[24 * 48 + 45]) && is_bg(buf[24 * 48 + 3]), "下一首: 两侧是背景");

    /* 音柱: 三根高矮不一 */
    draw(UI_ICON_BARS, 48, buf);
    CHECK(is_fg(buf[24 * 48 + 12]) && is_fg(buf[24 * 48 + 24]) && is_fg(buf[24 * 48 + 36]), "音柱: 中线三根都是前景");
    CHECK(is_fg(buf[8 * 48 + 24]) && is_bg(buf[8 * 48 + 12]) && is_bg(buf[8 * 48 + 36]), "音柱: 只有中间那根够高");
    CHECK(is_bg(buf[30 * 48 + 36]), "音柱: 右边那根最矮");
    CHECK(is_bg(buf[24 * 48 + 18]) && is_bg(buf[24 * 48 + 30]), "音柱: 根与根之间是背景");
}

static void test_edges(void)
{
    uint16_t buf[24 * 24];
    draw(UI_ICON_PLAY, 24, buf);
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
    ui_icon_draw(NULL, 4, UI_ICON_PLAY, FG, BG);
    ui_icon_draw(buf, 0, UI_ICON_PLAY, FG, BG);
    ui_icon_draw(buf, -3, UI_ICON_PLAY, FG, BG);
    CHECK(buf[0] == 1 && buf[3] == 4, "防御: 空指针 / 尺寸不对时什么都不写");
    uint16_t b2[16];
    draw((ui_icon_t)99, 4, b2);            /* 不认识的图标: 按音柱处理(默认分支), 不越界 */
    CHECK(b2[0] == BG, "防御: 不认识的图标也能画");
}

int main(void)
{
    int n = 0;
    printf("test_icons:\n");
    printf("  形状\n");    test_shapes(); n++;
    printf("  边缘\n");    test_edges();  n++;
    printf("  防御\n");    test_guards(); n++;
    if (s_fail == 0) printf("PASS (%d groups)\n", n);
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
