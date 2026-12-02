/*
 * test_ui_lyric_sync.c —— 歌词时间戳匹配与 7 行定槽映射回归(宿主, 自带 main)
 */
#include <stdio.h>
#include <stdint.h>

#include "ui_lyric_sync.h"

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)

static void test_find_line(void)
{
    const uint32_t times[] = { 5000, 10000, 15000, 15000, 22000 };
    int n = 5;

    /* 前奏期: pos + lead < 5000 */
    CHECK(ui_lyric_find_line(times, n, 0, 150) == -1, "前奏 0ms 返回 -1");
    CHECK(ui_lyric_find_line(times, n, 4849, 150) == -1, "差 1ms 到首句仍返回 -1");

    /* 提前量命中首句 */
    CHECK(ui_lyric_find_line(times, n, 4850, 150) == 0, "恰好提前 150ms 命中首句");
    CHECK(ui_lyric_find_line(times, n, 9849, 150) == 0, "未到第 2 句仍为 0");
    CHECK(ui_lyric_find_line(times, n, 9850, 150) == 1, "命中第 2 句");

    /* 同时间戳多行: 返回最后一个匹配下标 */
    CHECK(ui_lyric_find_line(times, n, 15000, 0) == 3, "重复时间戳返回后一行");

    /* 末尾之后 */
    CHECK(ui_lyric_find_line(times, n, 999999, 150) == 4, "超出末句停在最后一行");

    /* 溢出保护: pos_ms 接近 UINT32_MAX */
    CHECK(ui_lyric_find_line(times, n, 0xFFFFFFF0u, 150) == 4, "大时间戳不回绕溢出");

    /* 单行歌词与空输入 */
    const uint32_t one[] = { 0 };
    CHECK(ui_lyric_find_line(one, 1, 0, 150) == 0, "0ms 起首单行立即命中");
    CHECK(ui_lyric_find_line(NULL, 3, 1000, 150) == -1, "NULL 返回 -1");
    CHECK(ui_lyric_find_line(times, 0, 1000, 150) == -1, "count=0 返回 -1");
}

static void test_window_slots(void)
{
    int s[UI_LYRIC_SLOTS];

    /* 前奏 cur=-1: 槽 4/5/6 预告第 0/1/2 句 */
    ui_lyric_window_slots(-1, 8, s);
    CHECK(s[0] == -1 && s[1] == -1 && s[2] == -1 && s[3] == -1 &&
          s[4] == 0 && s[5] == 1 && s[6] == 2, "前奏 7 槽映射");

    /* 首句 cur=0 */
    ui_lyric_window_slots(0, 8, s);
    CHECK(s[0] == -1 && s[1] == -1 && s[2] == -1 && s[3] == 0 &&
          s[4] == 1 && s[5] == 2 && s[6] == 3, "首句 7 槽映射");

    /* 中间 cur=3 */
    ui_lyric_window_slots(3, 8, s);
    CHECK(s[0] == 0 && s[1] == 1 && s[2] == 2 && s[3] == 3 &&
          s[4] == 4 && s[5] == 5 && s[6] == 6, "中间 7 槽映射");

    /* 末句 cur=7 */
    ui_lyric_window_slots(7, 8, s);
    CHECK(s[0] == 4 && s[1] == 5 && s[2] == 6 && s[3] == 7 &&
          s[4] == -1 && s[5] == -1 && s[6] == -1, "末句 7 槽映射");

    /* 只有 1 句 */
    ui_lyric_window_slots(-1, 1, s);
    CHECK(s[0] == -1 && s[3] == -1 && s[4] == 0 && s[5] == -1 && s[6] == -1, "单句前奏");

    /* 空歌词与 NULL */
    ui_lyric_window_slots(0, 0, s);
    CHECK(s[0] == -1 && s[3] == -1 && s[6] == -1, "0 行全 -1");
    ui_lyric_window_slots(0, 5, NULL);

    /* 无时间戳歌词映射 */
    ui_lyric_unsynced_slots(0, 4, s);
    CHECK(s[0] == 0 && s[1] == 1 && s[2] == 2 && s[3] == 3 &&
          s[4] == -1 && s[5] == -1 && s[6] == -1, "无时间戳 4 行");
    ui_lyric_unsynced_slots(2, 12, s);
    CHECK(s[0] == 2 && s[1] == 3 && s[2] == 4 && s[3] == 5 &&
          s[4] == 6 && s[5] == 7 && s[6] == 8, "无时间戳偏移 2");
}

int main(void)
{
    int n = 0;
    printf("test_ui_lyric_sync:\n");
    printf("  二分查找\n"); test_find_line();    n++;
    printf("  7槽映射\n");  test_window_slots(); n++;
    if (s_fail == 0) printf("PASS (%d groups)\n", n);
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
