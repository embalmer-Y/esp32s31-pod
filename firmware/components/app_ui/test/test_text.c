/*
 * test_text.c —— 界面的文本小工具( app_ui/ui_text.c )回归(宿主, 自带 main)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -fno-omit-frame-pointer -Wall -Wextra -Wno-unused-parameter \
 *       -I firmware/components/app_ui/ui -o /tmp/test_text \
 *       firmware/components/app_ui/test/test_text.c firmware/components/app_ui/ui/ui_text.c \
 *   && /tmp/test_text
 *
 * 覆盖: 按字符截断(ASCII / 汉字 / emoji / 混排)、字数正好、空串与 NULL、被按字节截坏的结尾、缓冲很小;
 * 时长格式化(取整、分秒进位、未知时长)。
 */
#include <stdio.h>
#include <string.h>

#include "ui_text.h"

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)
#define CHECK_STR(got, want, msg) do { \
    if (strcmp((got), (want)) != 0) { \
        printf("  FAIL %s:%d %s: 得到 \"%s\", 应为 \"%s\"\n", __FILE__, __LINE__, msg, (got), (want)); s_fail++; \
    } \
} while (0)

static void test_cut(void)
{
    char out[64];
    /* 不超字数: 原样 */
    ui_text_cut(out, sizeof(out), "abc", 5);
    CHECK_STR(out, "abc", "ASCII 不超");
    ui_text_cut(out, sizeof(out), "张三", 9);
    CHECK_STR(out, "张三", "汉字不超");
    /* 超字数: 截到 max_chars 个字加省略号, 按字符边界 */
    ui_text_cut(out, sizeof(out), "abcdefghij", 5);
    CHECK_STR(out, "abcde…", "ASCII 超了");
    ui_text_cut(out, sizeof(out), "一二三四五六七八九", 5);
    CHECK_STR(out, "一二三四五…", "汉字超了");
    ui_text_cut(out, sizeof(out), "张三\xF0\x9F\x98\x80\xF0\x9F\x8E\xB5", 3);   /* 张三 + 两个 emoji, 留 3 个字 */
    CHECK_STR(out, "张三\xF0\x9F\x98\x80…", "混排超了: 汉字 3 字节、emoji 4 字节都各算一个字");
    ui_text_cut(out, sizeof(out), "张三\xF0\x9F\x98\x80\xF0\x9F\x8E\xB5", 4);
    CHECK_STR(out, "张三\xF0\x9F\x98\x80\xF0\x9F\x8E\xB5", "混排正好 4 个: 不加省略号");
    /* 字数正好: 不加省略号 */
    ui_text_cut(out, sizeof(out), "abcde", 5);
    CHECK_STR(out, "abcde", "正好 5 个");
    ui_text_cut(out, sizeof(out), "一二三四五", 5);
    CHECK_STR(out, "一二三四五", "正好 5 个汉字");
    ui_text_cut(out, sizeof(out), "abcd", 5);
    CHECK_STR(out, "abcd", "少一个");
    /* 空串 / NULL / 0 个字 */
    ui_text_cut(out, sizeof(out), "", 5);
    CHECK_STR(out, "", "空串");
    ui_text_cut(out, sizeof(out), NULL, 5);
    CHECK_STR(out, "", "NULL");
    ui_text_cut(out, sizeof(out), "abc", 0);
    CHECK_STR(out, "…", "只许 0 个字: 只有省略号");
    /* 结尾被别人按字节截坏了: 停在坏掉的地方, 不加省略号 */
    ui_text_cut(out, sizeof(out), "ab\xe4\xb8", 9);
    CHECK_STR(out, "ab", "结尾不完整的多字节序列丢掉");
    /* 缓冲很小(与主页的昵称行同尺寸: 40 字节、9 个字): 9 个 4 字节的 emoji 放不下 9 个 */
    char small[40];
    ui_text_cut(small, sizeof(small), "\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80"
               "\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80", 9);
    CHECK_STR(small, "\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80"
                     "\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80\xF0\x9F\x98\x80…",
              "40 字节里放 8 个 emoji + 省略号(第 9 个放不下)");
    ui_text_cut(small, sizeof(small), "一二三四五六七八九", 9);
    CHECK_STR(small, "一二三四五六七八九", "40 字节里放得下 9 个汉字");
    /* 省略号本身也放不下: 只写省略号能写下的部分, 不越界 */
    char tiny[4];
    ui_text_cut(tiny, sizeof(tiny), "abcdef", 9);
    CHECK(strlen(tiny) <= 3 && tiny[3] == 0, "4 字节的缓冲不越界");
}

static void test_time(void)
{
    char out[16];
    ui_text_time(out, sizeof(out), 0);
    CHECK_STR(out, "--:--", "未知时长");
    ui_text_time(out, sizeof(out), 207000);
    CHECK_STR(out, "03:27", "3 分 27 秒");
    ui_text_time(out, sizeof(out), 206005);
    CHECK_STR(out, "03:27", "不足一秒按一秒算(206.005 秒)");
    ui_text_time(out, sizeof(out), 59999);
    CHECK_STR(out, "01:00", "59.999 秒进位到 1 分");
    ui_text_time(out, sizeof(out), 1000);
    CHECK_STR(out, "00:01", "1 秒");
    ui_text_time(out, sizeof(out), 3599000);
    CHECK_STR(out, "59:59", "59 分 59 秒(超过 1 小时的歌按分钟数往上数, 不进位到小时)");
    ui_text_time(out, sizeof(out), 3600000);
    CHECK_STR(out, "60:00", "整 1 小时显示 60:00");
}

int main(void)
{
    int n = 0;
    printf("test_text:\n");
    printf("  按字符截断\n"); test_cut();   n++;
    printf("  时长\n");       test_time();  n++;
    if (s_fail == 0) printf("PASS (%d groups)\n", n);
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
