/*
 * test_board_logic.c —— 板级服务纯逻辑回归(宿主, 自带 main)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -fno-omit-frame-pointer -Wall -Wextra -Wno-unused-parameter \
 *       -I firmware/components/app_board -o /tmp/test_board_logic \
 *       firmware/components/app_board/test/test_board_logic.c \
 *       firmware/components/app_board/board_logic.c \
 *   && /tmp/test_board_logic
 *
 * 覆盖: 按键消抖(稳定时长/每拍翻转/单拍毛刺/上电按住)、短按与长按分类(阈值
 * 边界、长按只发一次、松开不补短按)。
 * (搬自 esp-cube: 按键用例原样保留; 运动/姿态判定的用例随 IMU 一起去掉。
 *  esp-cube 里这两套测试做过变异验证: 19 处改坏实现, 16 处被抓。)
 * 阈值是首板前的保守取值, 本测试只验证状态机逻辑, 不代表实机手感。
 */
#include <stdio.h>
#include <string.h>

#include "board_logic.h"

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)

#define KEY_TICK  20

/* ==================== 按键 ==================== */
static void test_key_click(void)
{
    board_key_t k;
    board_key_init(&k, 800, false);
    for (int i = 0; i < 10; i++) {
        CHECK(board_key_feed(&k, false, KEY_TICK) == BOARD_KEY_EVT_NONE, "未按无事件");
    }
    /* 按下: 原始电平需稳定 ≥30ms(20ms 一拍 → 第 3 拍才满 40ms) */
    CHECK(board_key_feed(&k, true, KEY_TICK) == BOARD_KEY_EVT_NONE, "按下第 1 拍: 消抖中");
    CHECK(board_key_feed(&k, true, KEY_TICK) == BOARD_KEY_EVT_NONE, "按下第 2 拍(20ms): 消抖中");
    CHECK(board_key_feed(&k, true, KEY_TICK) == BOARD_KEY_EVT_DOWN, "按下第 3 拍(40ms): DOWN");
    for (int i = 0; i < 5; i++) {
        CHECK(board_key_feed(&k, true, KEY_TICK) == BOARD_KEY_EVT_NONE, "短按住期间无事件");
    }
    CHECK(board_key_feed(&k, false, KEY_TICK) == BOARD_KEY_EVT_NONE, "松开第 1 拍: 消抖中");
    CHECK(board_key_feed(&k, false, KEY_TICK) == BOARD_KEY_EVT_NONE, "松开第 2 拍: 消抖中");
    CHECK(board_key_feed(&k, false, KEY_TICK) == BOARD_KEY_EVT_CLICK, "松开第 3 拍: CLICK");
    for (int i = 0; i < 20; i++) {
        CHECK(board_key_feed(&k, false, KEY_TICK) == BOARD_KEY_EVT_NONE, "松开后静止无事件");
    }
}

static void test_key_long(void)
{
    board_key_t k;
    board_key_init(&k, 800, false);
    int lng = 0, other = 0;
    for (int i = 0; i < 60; i++) {                       /* 按住 1.2s */
        board_key_evt_t e = board_key_feed(&k, true, KEY_TICK);
        if (e == BOARD_KEY_EVT_LONG) lng++;
        else if (e != BOARD_KEY_EVT_NONE && e != BOARD_KEY_EVT_DOWN) other++;
    }
    CHECK(lng == 1, "按住 1.2s: 长按恰好一次");
    CHECK(k.long_fired == 1, "长按已发标志置位");
    CHECK(k.stable_down == 1, "仍处于按住态");

    /* 松开: 发 UP 而不是 CLICK */
    board_key_feed(&k, false, KEY_TICK);
    board_key_feed(&k, false, KEY_TICK);
    CHECK(board_key_feed(&k, false, KEY_TICK) == BOARD_KEY_EVT_UP, "长按后松开 = UP(不补短按)");

    /* 再来一次短按: 标志已复位 */
    board_key_evt_t e = BOARD_KEY_EVT_NONE;
    for (int i = 0; i < 3; i++) e = board_key_feed(&k, true, KEY_TICK);
    CHECK(e == BOARD_KEY_EVT_DOWN, "再次按下 DOWN");
    for (int i = 0; i < 3; i++) e = board_key_feed(&k, false, KEY_TICK);
    CHECK(e == BOARD_KEY_EVT_CLICK, "长按之后的下一次短按正常 CLICK");
    CHECK(other == 0, "长按过程中无其它事件");
}

static void test_key_threshold(void)
{
    /* 阈值边界: DOWN 之后按住 780ms 不算长按, 800ms 刚好算 */
    board_key_t k;
    board_key_init(&k, 800, false);
    for (int i = 0; i < 3; i++) board_key_feed(&k, true, KEY_TICK);
    int lng = 0;
    for (int i = 0; i < 39; i++) {                       /* 39 拍 = 780ms */
        if (board_key_feed(&k, true, KEY_TICK) == BOARD_KEY_EVT_LONG) lng++;
    }
    CHECK(lng == 0 && k.held_ms == 780, "780ms 未到长按");
    CHECK(board_key_feed(&k, true, KEY_TICK) == BOARD_KEY_EVT_LONG, "800ms 长按");
}

static void test_key_glitch(void)
{
    /* 每拍翻转: 永不稳定 → 无任何事件 */
    board_key_t k;
    board_key_init(&k, 800, false);
    int n = 0;
    for (int i = 0; i < 100; i++) {
        n += (board_key_feed(&k, (i & 1) == 0, KEY_TICK) != BOARD_KEY_EVT_NONE);
    }
    CHECK(n == 0, "每拍翻转的抖动不产生事件");

    /* 按下后单拍毛刺(松 1 拍又按): 不算松开, 按住时长照算 */
    board_key_init(&k, 800, false);
    for (int i = 0; i < 3; i++) board_key_feed(&k, true, KEY_TICK);     /* DOWN, held=0 */
    CHECK(board_key_feed(&k, false, KEY_TICK) == BOARD_KEY_EVT_NONE, "毛刺第 1 拍无事件");
    CHECK(board_key_feed(&k, true, KEY_TICK) == BOARD_KEY_EVT_NONE, "毛刺后继续按住无事件");
    CHECK(k.stable_down == 1, "毛刺不改变稳定态");
    int lng = 0;
    for (int i = 0; i < 60; i++) {
        if (board_key_feed(&k, true, KEY_TICK) == BOARD_KEY_EVT_LONG) lng++;
    }
    CHECK(lng == 1, "毛刺之后按满阈值仍发一次长按");
}

static void test_key_boot_held(void)
{
    /* 上电时键已按住: 不误报 DOWN, 按满阈值照发一次长按 */
    board_key_t k;
    board_key_init(&k, 800, true);
    int lng = 0, other = 0;
    for (int i = 0; i < 60; i++) {
        board_key_evt_t e = board_key_feed(&k, true, KEY_TICK);
        if (e == BOARD_KEY_EVT_LONG) lng++;
        else if (e != BOARD_KEY_EVT_NONE) other++;
    }
    CHECK(lng == 1 && other == 0, "上电按住: 仅一次长按, 无 DOWN");
}


int main(void)
{
    test_key_click();
    test_key_long();
    test_key_threshold();
    test_key_glitch();
    test_key_boot_held();
    if (s_fail == 0) {
        printf("test_board_logic: PASS\n");
        return 0;
    }
    printf("test_board_logic: %d FAIL\n", s_fail);
    return 1;
}
