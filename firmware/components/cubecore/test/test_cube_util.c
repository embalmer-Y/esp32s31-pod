/*
 * test_cube_util.c —— 小工具回归(宿主, 自带 main)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -Wall -Wextra -I firmware/components/cubecore/include \
 *       -o /tmp/test_cube_util firmware/components/cubecore/test/test_cube_util.c \
 *       firmware/components/cubecore/cube_util.c && /tmp/test_cube_util
 *
 * 覆盖: 安全清零(整块变 0、n = 0 不写); 夹取; UTF-8 序列长度(ASCII / 2~4 字节 / 续字节打头 /
 * 不完整 / 过长编码 / 代理区 / 0xF8 以上); 按字符边界截断的拷贝(正好放下、切在多字节字符中间时
 * 退到字符起点、cap 很小、空指针)。
 */
#include <stdio.h>
#include <string.h>

#include "cube_util.h"

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)

static void test_wipe(void)
{
    uint8_t a[16];
    memset(a, 0xA5, sizeof(a));
    cube_wipe(a, sizeof(a));
    bool zero = true;
    for (int i = 0; i < 16; i++) zero = zero && a[i] == 0;
    CHECK(zero, "整块清零");
    memset(a, 0x5A, sizeof(a));
    cube_wipe(a + 4, 8);
    CHECK(a[0] == 0x5A && a[3] == 0x5A && a[4] == 0 && a[11] == 0 && a[12] == 0x5A, "只清中间一段");
    a[0] = 7;
    cube_wipe(a, 0);
    CHECK(a[0] == 7, "n = 0 不写");
}

static void test_clamp(void)
{
    CHECK(cube_clamp(5, 0, 100) == 5 && cube_clamp(-3, 0, 100) == 0 && cube_clamp(101, 0, 100) == 100,
          "夹取");
    CHECK(cube_clamp(0, 0, 100) == 0 && cube_clamp(100, 0, 100) == 100, "边界值不动");
}

static void test_utf8_seq(void)
{
    const char *zh = "\xE4\xBD\xA0\xE5\xA5\xBD";          /* 你好 */
    const char *emoji = "\xF0\x9F\x98\x80";                /* U+1F600 */
    const char *euro = "\xE2\x82\xAC";                     /* U+20AC */
    const char *eacute = "\xC3\xA9";                       /* U+00E9 */
    CHECK(cube_utf8_seq_len("a", 1) == 1, "ASCII");
    CHECK(cube_utf8_seq_len(eacute, 2) == 2 && cube_utf8_seq_len(euro, 3) == 3 &&
          cube_utf8_seq_len(zh, 3) == 3 && cube_utf8_seq_len(emoji, 4) == 4, "2 / 3 / 4 字节");
    CHECK(cube_utf8_seq_len(zh + 1, 2) == 0, "续字节打头");
    CHECK(cube_utf8_seq_len(zh, 2) == 0 && cube_utf8_seq_len("", 0) == 0, "不完整 / 空");
    CHECK(cube_utf8_seq_len("\xC0\x80", 2) == 0 && cube_utf8_seq_len("\xE0\x80\x80", 3) == 0 &&
          cube_utf8_seq_len("\xF0\x80\x80\x80", 4) == 0, "过长编码");
    CHECK(cube_utf8_seq_len("\xED\xA0\x80", 3) == 0, "代理区");
    CHECK(cube_utf8_seq_len("\xF8\x80\x80\x80\x80", 5) == 0, "0xF8 以上");
    CHECK(cube_utf8_seq_len("\xE4\xBD", 2) == 0, "3 字节的序列只给 2 个字节");
    CHECK(cube_utf8_seq_len("\xE4\x41\xA0", 3) == 0, "续字节位置上不是续字节");
    CHECK(cube_utf8_seq_len("\xEF\xBF\xBD", 3) == 3, "U+FFFD 本身是合法的 3 字节");
}

static void test_utf8_copy(void)
{
    char buf[32];
    const char *zh = "\xE4\xBD\xA0\xE5\xA5\xBD\xE4\xB8\x96\xE7\x95\x8C";    /* 你好世界: 12 字节 */

    memset(buf, 'x', sizeof(buf));
    CHECK(cube_utf8_copy(buf, sizeof(buf), zh) == 12 && strcmp(buf, zh) == 0, "放得下: 原样拷");
    CHECK(buf[12] == 0, "结尾有 0");

    /* cap = 11: 最多 10 字节, 第 10、11 字节是"界"的续字节 → 退到"界"的起点, 留下"你好世"(9 字节) */
    CHECK(cube_utf8_copy(buf, 11, zh) == 9 && memcmp(buf, zh, 9) == 0 && buf[9] == 0,
          "切在多字节字符中间: 退到字符起点");
    CHECK(cube_utf8_copy(buf, 10, zh) == 9, "cap = 10: 正好放下 3 个汉字");
    CHECK(cube_utf8_copy(buf, 3, zh) == 0 && buf[0] == 0, "cap = 3: 一个汉字都放不下(3 字节 + 0 放不进), 留空");
    CHECK(cube_utf8_copy(buf, 4, zh) == 3 && memcmp(buf, zh, 3) == 0, "cap = 4: 放下一个汉字");
    CHECK(cube_utf8_copy(buf, sizeof(buf), "abc") == 3 && strcmp(buf, "abc") == 0, "ASCII");
    CHECK(cube_utf8_copy(buf, 3, "abcdef") == 2 && strcmp(buf, "ab") == 0, "ASCII 截断");
    CHECK(cube_utf8_copy(buf, sizeof(buf), "") == 0 && buf[0] == 0, "空串");
    CHECK(cube_utf8_copy(buf, sizeof(buf), NULL) == 0 && buf[0] == 0, "空指针当空串");
    CHECK(cube_utf8_copy(NULL, 8, "x") == 0 && cube_utf8_copy(buf, 0, "x") == 0, "dst 空 / cap 0: 不写");

    /* 每一个截断点都不能产生半个字符: 对 1..12 的每个 cap, 结果的每个字符都是完整的 */
    bool ok = true;
    for (size_t cap = 1; cap <= 13; cap++) {
        cube_utf8_copy(buf, cap, zh);
        size_t i = 0;
        while (buf[i]) {
            int n = cube_utf8_seq_len(buf + i, strlen(buf + i));
            if (n == 0) ok = false;
            i += (size_t)n;
        }
    }
    CHECK(ok, "任意截断点下结果都是完整的字符");
}

int main(void)
{
    printf("test_cube_util:\n");
    printf("  安全清零\n"); test_wipe();
    printf("  夹取\n"); test_clamp();
    printf("  UTF-8 序列长度\n"); test_utf8_seq();
    printf("  按字符边界截断的拷贝\n"); test_utf8_copy();
    if (s_fail == 0) printf("PASS (4 groups)\n");
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
