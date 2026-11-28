/*
 * test_player_logic.c —— 播放器判定逻辑回归(宿主, 自带 main)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -fno-omit-frame-pointer -Wall -Wextra -Wno-unused-parameter \
 *       -I firmware/components/app_player/include -I firmware/components/app_ncm/include \
 *       -o /tmp/test_player_logic \
 *       firmware/components/app_player/test/test_player_logic.c \
 *       firmware/components/app_player/player_logic.c \
 *   && /tmp/test_player_logic
 *
 * 覆盖: 取到的地址能不能播(mp3 / 没写格式 / FLAC / 没地址 / 试听片段)、下一首(列表循环、
 * 无效序号、空表)、上一首(回到开头 / 上一首 / 边界 / 循环 / 空表)、连着跳过的上限、重试等待、
 * 地址过期判定(含边界、没给有效期)、续播定位点(空、各处查询、环形覆盖后的行为)、已播帧数、
 * Range 请求头。
 */
#include <stdio.h>
#include <string.h>

#include "player_logic.h"

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)
#define CHECK_STR(a, b, msg) do { \
    if (strcmp((a), (b)) != 0) { \
        printf("  FAIL %s:%d %s: got \"%s\" want \"%s\"\n", __FILE__, __LINE__, msg, (a), (b)); \
        s_fail++; \
    } \
} while (0)

static void test_url_usable(void)
{
    ncm_song_url_t u;
    memset(&u, 0, sizeof(u));
    CHECK(!player_url_usable(&u), "没地址: 不能播");
    CHECK(!player_url_usable(NULL), "NULL: 不能播");

    memset(&u, 0, sizeof(u));
    u.ok = true;
    strcpy(u.url, "http://x/y.mp3");
    strcpy(u.type, "mp3");
    CHECK(player_url_usable(&u), "mp3: 能播");
    memset(u.type, 0, sizeof(u.type));
    CHECK(player_url_usable(&u), "没写格式: 能播");
    strcpy(u.type, "flac");
    CHECK(!player_url_usable(&u), "FLAC: 不能播(播放器只解 MP3)");
    strcpy(u.type, "MP3");
    CHECK(!player_url_usable(&u), "格式名大小写不同: 不能播(照实)");
    strcpy(u.type, "mp3");
    u.trial = true;
    CHECK(player_url_usable(&u), "试听片段: 能播");
    u.ok = false;
    CHECK(!player_url_usable(&u), "ok 为假: 不能播");

    /* ok 为真但地址是空串(防御) */
    memset(&u, 0, sizeof(u));
    u.ok = true;
    CHECK(!player_url_usable(&u), "ok 为真但地址为空: 不能播");
}

static void test_next_index(void)
{
    CHECK(player_next_index(0, 5) == 1, "下一首: 0 → 1");
    CHECK(player_next_index(3, 5) == 4, "下一首: 3 → 4");
    CHECK(player_next_index(4, 5) == 0, "下一首: 末尾接开头");
    CHECK(player_next_index(0, 1) == 0, "只有一首: 接到自己");
    CHECK(player_next_index(-1, 5) == 0, "没有当前歌: 第一首");
    CHECK(player_next_index(9, 5) == 0, "序号越界: 第一首");
    CHECK(player_next_index(0, 0) == -1, "空表: -1");
    CHECK(player_next_index(-1, 0) == -1, "空表 + 无效序号: -1");
}

static void test_prev_index(void)
{
    CHECK(player_prev_index(2, 5, 5000) == 2, "上一首: 播了 5 秒 → 回到开头");
    CHECK(player_prev_index(2, 5, PLAYER_RESTART_MS + 1) == 2, "上一首: 刚过阈值 → 回到开头");
    CHECK(player_prev_index(2, 5, PLAYER_RESTART_MS) == 1, "上一首: 正好阈值 → 上一首");
    CHECK(player_prev_index(2, 5, 0) == 1, "上一首: 刚开始 → 上一首");
    CHECK(player_prev_index(0, 5, 0) == 4, "上一首: 开头接末尾");
    CHECK(player_prev_index(0, 5, 9000) == 0, "上一首: 第一首播了很久 → 回到开头");
    CHECK(player_prev_index(-1, 5, 0) == 4, "没有当前歌: 最后一首");
    CHECK(player_prev_index(7, 5, 0) == 4, "序号越界: 最后一首");
    CHECK(player_prev_index(0, 1, 0) == 0, "只有一首: 接到自己");
    CHECK(player_prev_index(0, 0, 0) == -1, "空表: -1");
}

static void test_skip_and_retry(void)
{
    CHECK(!player_skip_limit_reached(0), "没跳过: 没到上限");
    CHECK(!player_skip_limit_reached(PLAYER_MAX_SKIPS - 1), "差一次: 没到上限");
    CHECK(player_skip_limit_reached(PLAYER_MAX_SKIPS), "到上限");
    CHECK(player_skip_limit_reached(PLAYER_MAX_SKIPS + 7), "超过上限");

    CHECK(player_retry_wait_ms(0) == 1000, "第 0 次(防御): 1 秒");
    CHECK(player_retry_wait_ms(1) == 1000, "第 1 次失败: 1 秒");
    CHECK(player_retry_wait_ms(2) == 2000, "第 2 次失败: 2 秒");
    CHECK(player_retry_wait_ms(3) == 4000, "第 3 次失败: 4 秒");
    CHECK(player_retry_wait_ms(40) <= 64000, "次数很大: 不溢出");
}

static void test_url_stale(void)
{
    CHECK(!player_url_stale(1200, 0), "刚取到: 不过期");
    CHECK(!player_url_stale(1200, 1140), "20 分钟的有效期用到 1140 秒: 不过期(余量 60 秒)");
    CHECK(player_url_stale(1200, 1141), "过了 1140 秒: 过期");
    CHECK(player_url_stale(1200, 5000), "早就过了: 过期");
    CHECK(player_url_stale(0, 0), "没给有效期: 过期(重新取最稳妥)");
    CHECK(player_url_stale(-5, 0), "有效期为负: 过期");
    CHECK(player_url_stale(PLAYER_URL_MARGIN_S, 0), "有效期等于余量: 过期");
    CHECK(!player_url_stale(120, 59), "有效期 2 分钟, 过了 59 秒: 不过期");
    CHECK(player_url_stale(120, 61), "有效期 2 分钟, 过了 61 秒: 过期");
}

static void test_anchors(void)
{
    player_anchor_t buf[8];
    player_anchors_t an = { buf, 8, 0, 0 };
    player_anchors_reset(&an);
    CHECK(player_anchors_byte_for(&an, 100) == 0, "没有定位点: 0");
    CHECK(player_anchors_byte_for(NULL, 100) == 0, "NULL: 0");

    /* 四帧: 每帧 1152 帧(44.1k 的一帧), 每帧 1045 字节 */
    player_anchors_push(&an, 0, 0);
    player_anchors_push(&an, 1152, 1045);
    player_anchors_push(&an, 2304, 2090);
    player_anchors_push(&an, 3456, 3135);
    CHECK(an.n == 4 && an.head == 3, "四笔, 最新在 3");
    CHECK(player_anchors_byte_for(&an, 0) == 0, "第 0 帧: 第一帧");
    CHECK(player_anchors_byte_for(&an, 1151) == 0, "第 1151 帧: 还在第一帧里");
    CHECK(player_anchors_byte_for(&an, 1152) == 1045, "第 1152 帧: 第二帧");
    CHECK(player_anchors_byte_for(&an, 2500) == 2090, "第 2500 帧: 第三帧");
    CHECK(player_anchors_byte_for(&an, 3456) == 3135, "第 3456 帧: 第四帧");
    CHECK(player_anchors_byte_for(&an, 99999) == 3135, "很久以后: 最后一帧");

    /* 环形覆盖: 容量 3, 推 5 笔 → 只留第 3、4、5 笔 */
    player_anchor_t small[3];
    player_anchors_t sn = { small, 3, 0, 0 };
    for (int i = 0; i < 5; i++) player_anchors_push(&sn, (uint64_t)i * 100, (uint64_t)i * 10);
    CHECK(sn.n == 3 && sn.head == 1, "覆盖后: 3 笔, 最新在 (4 % 3) = 1");
    CHECK(player_anchors_byte_for(&sn, 250) == 20, "覆盖后: 第 250 帧 → 第 3 笔(字节 20)");
    CHECK(player_anchors_byte_for(&sn, 450) == 40, "覆盖后: 第 450 帧 → 第 5 笔(字节 40)");
    CHECK(player_anchors_byte_for(&sn, 50) == 0, "覆盖后: 第 50 帧在留下的最早一笔之前 → 0");

    player_anchors_reset(&sn);
    CHECK(sn.n == 0 && player_anchors_byte_for(&sn, 450) == 0, "清空后: 0");

    /* find: 取整笔 */
    player_anchor_t f = { 77, 88 };
    CHECK(player_anchors_find(&an, 2500, &f) && f.frames == 2304 && f.byte_pos == 2090, "find: 第 2500 帧 → 第三帧");
    CHECK(player_anchors_find(&an, 99999, &f) && f.frames == 3456, "find: 很久以后 → 最后一帧");
    /* 续播之后定位点的帧号从续播位置起算: 要找的位置在留下的最早一笔之前 → 没有满足的 */
    player_anchor_t seek[4];
    player_anchors_t sk = { seek, 4, 0, 0 };
    player_anchors_push(&sk, 10000, 500);
    player_anchors_push(&sk, 11152, 1545);
    f.frames = 77;
    CHECK(!player_anchors_find(&sk, 5000, &f) && f.frames == 77, "find: 没有满足的 → 假, out 不动");
    CHECK(player_anchors_byte_for(&sk, 5000) == 0, "byte_for: 没有满足的 → 0");
    CHECK(player_anchors_byte_for(&sk, 11152) == 1545, "byte_for: 帧号对上 → 那一帧");
    CHECK(player_anchors_find(&an, 0, NULL), "find: out 为空也查得出来");
    CHECK(!player_anchors_find(NULL, 1, &f), "find: NULL → 假");

    /* 防御: 容量 0 / 数组为空 */
    player_anchors_t bad = { NULL, 0, 0, 0 };
    player_anchors_push(&bad, 1, 2);
    CHECK(player_anchors_byte_for(&bad, 1) == 0, "容量 0: 不写, 查到 0");
    player_anchors_push(NULL, 1, 2);
    player_anchors_reset(NULL);
}

static void test_played_and_range(void)
{
    CHECK(player_played_frames(1000, 400) == 900, "已播: 1000 帧 − 缓冲里 100 帧");
    CHECK(player_played_frames(1000, 0) == 1000, "已播: 缓冲为空");
    CHECK(player_played_frames(10, 400) == 0, "已播: 缓冲比累计输出还多(防御) → 0");
    CHECK(player_played_frames(1000, 399) == 901, "已播: 不足一帧的字节舍掉");

    char h[32];
    CHECK(player_range_header(h, sizeof(h), 0) && strcmp(h, "bytes=0-") == 0, "Range: 从 0 开始");
    CHECK(player_range_header(h, sizeof(h), 123456789ULL) && strcmp(h, "bytes=123456789-") == 0,
          "Range: 任意位置");
    h[0] = 'x';
    CHECK(!player_range_header(h, 6, 123456789ULL) && h[0] == 'x', "Range: 放不下 → 假, 不写");
    CHECK(!player_range_header(NULL, 32, 1), "Range: 输出为空 → 假");
}

int main(void)
{
    int n = 0;
    printf("test_player_logic:\n");
    printf("  地址能不能播\n");     test_url_usable();     n++;
    printf("  下一首 / 上一首\n");  test_next_index();     n++;
    test_prev_index();
    printf("  跳过上限与重试\n");   test_skip_and_retry(); n++;
    printf("  地址过期\n");         test_url_stale();      n++;
    printf("  续播定位点\n");       test_anchors();        n++;
    printf("  已播帧数与 Range\n"); test_played_and_range(); n++;
    if (s_fail == 0) printf("PASS (%d groups)\n", n);
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
