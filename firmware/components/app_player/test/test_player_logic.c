/*
 * test_player_logic.c —— 播放器判定逻辑回归(宿主, 自带 main)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -fno-omit-frame-pointer -Wall -Wextra -Wno-unused-parameter \
 *       -I firmware/components/app_player/include -I firmware/components/app_ncm/include \
 *       -I firmware/components/cubecore/include \
 *       -o /tmp/test_player_logic \
 *       firmware/components/app_player/test/test_player_logic.c \
 *       firmware/components/app_player/player_logic.c firmware/components/cubecore/cube_pcm.c \
 *   && /tmp/test_player_logic
 *
 * 覆盖: 取到的地址能不能播(mp3 / 没写格式 / FLAC / 没地址 / 试听片段)、下一首(列表循环、
 * 无效序号、空表)、上一首(回到开头 / 上一首 / 边界 / 循环 / 空表)、连着跳过的上限、重试等待、
 * 地址过期判定(含边界、没给有效期)、续播定位点(空、各处查询、环形覆盖后的行为)、已播帧数、
 * Range 请求头; 2026-11-29 加: 还剩多久怎么估(按字节折算 / 标签修正 / 按歌曲时长 / 算不出来 / 大数)、
 * 提前量的边界、预取时播不了怎么往后找(循环 / 上限 / 只有一首)、淡入淡出(同一条 cube_ramp: 淡入 / 结尾淡出 /
 * 只降不升 / 下限 / 没有估计 / 相乘 / 一圈连解多帧)、结尾帧号。(斜坡本身和乘到 PCM 上的测试在
 * cubecore/test/test_cube_pcm.c。)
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

static void test_remaining(void)
{
    /* 一首 320k 的歌: 40 字节 / 毫秒。开头 5,000 字节标签, 音频 10,000,000 字节(250 秒) */
    const uint64_t tag = 5000, audio = 10000000;
    player_progress_t p;
    memset(&p, 0, sizeof(p));
    p.file_size = tag + audio;
    p.first_frame = tag;
    p.dec_bytes = tag + 4000000;                    /* 解了 100,000 毫秒的音频 */
    p.out_frames = 48000ULL * 100;
    CHECK(player_remaining_ms(&p, 48000) == 150000, "有大小: 剩 6,000,000 字节 = 150,000 毫秒");

    p.first_frame = 0;                              /* 把标签也算成音频字节(没有修正) */
    CHECK(player_remaining_ms(&p, 48000) < 150000, "标签算进去会估少一点(所以要先找到第一帧)");

    p.first_frame = tag;
    p.dec_bytes = p.file_size;
    CHECK(player_remaining_ms(&p, 48000) == 0, "解到文件末尾: 0");
    p.dec_bytes = p.file_size + 12345;
    CHECK(player_remaining_ms(&p, 48000) == 0, "解过了文件末尾(大小不准): 0");

    p.dec_bytes = tag + 40000;                      /* 才解了 1 秒: 样本太少 */
    p.out_frames = 48000;
    CHECK(player_remaining_ms(&p, 48000) == -1, "解出不足 2 秒、没有时长: 算不出来");
    p.duration_ms = 240000;
    CHECK(player_remaining_ms(&p, 48000) == 239000, "解出不足 2 秒、有时长: 时长 − 已解出的时间");

    memset(&p, 0, sizeof(p));                       /* 没有大小, 有时长 */
    p.duration_ms = 240000;
    p.out_frames = 48000ULL * 60;
    CHECK(player_remaining_ms(&p, 48000) == 180000, "没有大小: 时长 − 已解出的时间");
    p.out_frames = 48000ULL * 300;
    CHECK(player_remaining_ms(&p, 48000) == 0, "已解出的比时长还长: 0(不是负数)");

    memset(&p, 0, sizeof(p));
    CHECK(player_remaining_ms(&p, 48000) == -1, "大小和时长都没有: 算不出来");
    CHECK(player_remaining_ms(NULL, 48000) == -1, "NULL: 算不出来");
    p.file_size = 1000000;
    CHECK(player_remaining_ms(&p, 0) == -1, "采样率为 0(防御): 算不出来");

    /* 大数不溢出: 40 分钟的歌(96,000,000 字节), 解到一半 */
    p.file_size = 96000000;
    p.first_frame = 0;
    p.out_frames = 48000ULL * 1200;
    p.dec_bytes = 48000000;
    CHECK(player_remaining_ms(&p, 48000) == 1200000, "40 分钟的歌解到一半: 还剩 1,200,000 毫秒");
}

static void test_lead_window(void)
{
    CHECK(player_in_lead_window(5000, 5000), "正好 5 秒: 到了");
    CHECK(player_in_lead_window(4999, 5000), "4,999 毫秒: 到了");
    CHECK(player_in_lead_window(0, 5000), "放完了: 到了");
    CHECK(!player_in_lead_window(5001, 5000), "5,001 毫秒: 还没到");
    CHECK(!player_in_lead_window(-1, 5000), "算不出来: 不动手");
}

static void test_prefetch_next(void)
{
    int32_t t = 1;
    CHECK(player_prefetch_next(&t, 0, 5, 0) && t == 2, "第 1 首播不了 → 预取第 2 首");
    t = 4;
    CHECK(player_prefetch_next(&t, 1, 5, 0) && t == 0, "末尾的下一首播不了 → 绕到开头(不是当前歌)");
    CHECK(!player_prefetch_next(&t, 1, 5, 0) && t == 0, "再往后是正在播的这首: 不找了, 序号不动");
    t = 4;
    CHECK(!player_prefetch_next(&t, 0, 5, 0) && t == 4, "末尾的下一首正好是正在播的第 0 首: 不找了");
    t = 1;
    CHECK(!player_prefetch_next(&t, 0, 1, 0) && t == 1, "歌单里只有一首: 不预取自己");
    CHECK(!player_prefetch_next(&t, 0, 5, PLAYER_MAX_SKIPS) && t == 1, "连着跳过到上限: 不找了");
    CHECK(player_prefetch_next(&t, 0, 5, PLAYER_MAX_SKIPS - 1) && t == 2, "差一首到上限: 还能找");
    CHECK(!player_prefetch_next(NULL, 0, 5, 0), "NULL: 假");
    t = 0;
    CHECK(!player_prefetch_next(&t, -1, 0, 0) && t == 0, "空歌单: 假, 序号不动");
}

static void test_fade(void)
{
    player_fade_t f;
    int32_t g0, g1;

    /* 初值(全零): 不衰减 */
    memset(&f, 0, sizeof(f));
    player_fade_gains(&f, 100, 1254, &g0, &g1);
    CHECK(g0 == 32767 && g1 == 32767, "没设淡入淡出: 不衰减");
    player_fade_gains(NULL, 100, 1254, &g0, &g1);
    CHECK(g0 == 32767 && g1 == 32767, "NULL: 不衰减");
    player_fade_gains(&f, 100, 1254, NULL, NULL);
    player_fade_in(NULL, 0, 14400);
    player_fade_out(NULL, 0, 0, 0);

    /* 淡入: 从第 1000 帧起 14,400 帧(300 毫秒)之内 0 → 1 */
    player_fade_in(&f, 1000, 14400);
    player_fade_gains(&f, 999, 1, &g0, &g1);
    CHECK(g0 == 0, "淡入起点之前: 0");
    player_fade_gains(&f, 1000, 1254, &g0, &g1);
    CHECK(g0 == 0 && g1 > 0 && g1 < 3000, "淡入起点: 0, 一帧之后升了一点");
    player_fade_gains(&f, 1000 + 7200, 1254, &g0, &g1);
    CHECK(g0 == 16383 && g1 > 16383, "淡入一半: 一半");
    player_fade_gains(&f, 1000 + 14400, 1254, &g0, &g1);
    CHECK(g0 == 32767 && g1 == 32767, "淡入结束: 不衰减");
    player_fade_in(&f, 5000, 0);
    player_fade_gains(&f, 5000, 1254, &g0, &g1);
    CHECK(g0 == 32767, "淡入长度为 0: 等于没开");

    /* 结尾淡出: 结尾在第 960,000 帧, 斜坡 144,000 帧(3 秒), 下限 0 */
    memset(&f, 0, sizeof(f));
    player_fade_out(&f, 960000, 144000, 0);
    player_fade_gains(&f, 720000, 96000, &g0, &g1);          /* 一口气 2 秒: 斜坡起点之前, 再到起点 */
    CHECK(g0 == 32767 && g1 == 32767, "斜坡起点之前: 还是 1");
    player_fade_gains(&f, 816000, 72000, &g0, &g1);          /* 接着 1.5 秒: 起点到一半 */
    CHECK(g0 == 32767 && g1 == 16384, "这一段起点 = 上一段终点; 一半处是 16384");
    player_fade_gains(&f, 888000, 1254, &g0, &g1);           /* 接着一帧: 从一半斜着往下 */
    CHECK(g0 == 16384 && g1 < g0 && g1 > g0 - 300, "连着解: 这一段从上一段的终点接着往下降");
    player_fade_gains(&f, 889254, 70746, &g0, &g1);          /* 接着解到结尾 */
    CHECK(g1 == 0, "结尾: 0");
    player_fade_gains(&f, 960000, 1254, &g0, &g1);
    CHECK(g0 == 0 && g1 == 0, "过了结尾: 0");

    /* 只降不升: 结尾的估计往后挪了(歌比想的长), 增益停在原地; 往前挪了, 跟着降 */
    memset(&f, 0, sizeof(f));
    player_fade_out(&f, 960000, 144000, 0);
    player_fade_gains(&f, 888000, 1254, &g0, &g1);
    int32_t low = g1;
    CHECK(low > 16000 && low < 16500, "先降到一半左右");
    player_fade_out(&f, 990000, 144000, 0);
    player_fade_gains(&f, 900000, 1254, &g0, &g1);
    CHECK(g0 == low && g1 == low, "估计往后挪: 停在原地, 不回升");
    player_fade_gains(&f, 1000, 1254, &g0, &g1);
    CHECK(g0 == low && g1 == low, "帧号倒着来(防御): 也不回升");
    player_fade_out(&f, 940000, 144000, 0);
    player_fade_gains(&f, 900000, 1254, &g0, &g1);
    CHECK(g0 == low && g1 < low, "估计往前挪: 跟着降");

    /* 下限: 数据没收完时留 2%, 收完了才到 0 */
    memset(&f, 0, sizeof(f));
    player_fade_out(&f, 960000, 144000, 655);
    player_fade_gains(&f, 816000, 144000, &g0, &g1);         /* 一口气解到结尾 */
    CHECK(g0 == 32767 && g1 == 655, "数据没收完: 到结尾只降到下限(2%)");
    player_fade_gains(&f, 960000, 1254, &g0, &g1);
    CHECK(g0 == 655 && g1 == 655, "过了结尾: 停在下限");
    player_fade_out(&f, 960000, 144000, 0);
    player_fade_gains(&f, 960000, 1254, &g0, &g1);
    CHECK(g1 == 0, "收完了(下限 0): 降到 0");
    memset(&f, 0, sizeof(f));
    player_fade_out(&f, 960000, 144000, -5);
    player_fade_gains(&f, 960000, 1254, &g0, &g1);
    CHECK(g1 == 0, "下限为负(防御): 当 0");

    /* 没有估计(结尾帧号 0)/ 歌比斜坡还短: 不淡出; 淡出过后取消, 增益回到 1 */
    player_fade_out(&f, 0, 144000, 0);
    player_fade_gains(&f, 1000, 1254, &g0, &g1);
    CHECK(g0 == 32767 && g1 == 32767, "结尾帧号是 0(没有估计): 不淡出");
    memset(&f, 0, sizeof(f));
    player_fade_out(&f, 100000, 144000, 0);
    player_fade_gains(&f, 1000, 1254, &g0, &g1);
    CHECK(g0 == 32767, "结尾比斜坡起点还靠前(歌太短): 不淡出");
    player_fade_out(&f, 960000, 0, 0);
    player_fade_gains(&f, 1000, 1254, &g0, &g1);
    CHECK(g0 == 32767, "斜坡长度为 0: 不淡出");

    /* 淡入 × 淡出同时: 各算各的, 相乘 */
    memset(&f, 0, sizeof(f));
    player_fade_in(&f, 0, 4800);
    player_fade_out(&f, 9600, 4800, 0);
    player_fade_gains(&f, 2400, 4800, &g0, &g1);
    CHECK(g0 == 16383 && g1 == 16384, "淡入的一半 × 1 = 16383; 1 × 淡出的一半 = 16384");
    player_fade_gains(&f, 0, 4800, &g0, &g1);
    CHECK(g0 == 0, "起点: 淡入是 0");

    /* 一圈里连着解 40 帧: 终点的增益按 40 帧之后算, 不是只减一帧 */
    memset(&f, 0, sizeof(f));
    player_fade_out(&f, 960000, 144000, 0);
    player_fade_gains(&f, 816000, 40 * 1254, &g0, &g1);
    CHECK(g0 == 32767 && g1 == cube_ramp_at(&f.out, 816000 + 50160) && g1 > 21000 && g1 < 21700,
          "连着 40 帧: 终点增益 = 斜坡上 40 帧之后那一点(约 1 − 40 × 26 毫秒 / 3 秒)");
}

static void test_end_frame(void)
{
    /* 解到第 720,000 帧(15 秒), 估计还剩 5,000 毫秒: 结尾在第 960,000 帧 */
    uint64_t end = player_song_end_frame(720000, 5000, 48000);
    CHECK(end == 960000, "结尾帧号 = 当前帧 + 剩余毫秒 × 48");
    CHECK(player_song_end_frame(720000, 0, 48000) == 0 && player_song_end_frame(720000, -1, 48000) == 0,
          "没有估计(0 / 负数): 结尾帧号是 0");
    CHECK(player_song_end_frame(720000, 5000, 999) == 0, "采样率不到 1000(防御): 0");
    /* 用它铺斜坡: 第 720,000 帧播出时还剩 5,000 毫秒 → 增益 1; 结尾那一帧 → 0 */
    player_fade_t f;
    memset(&f, 0, sizeof(f));
    player_fade_out(&f, end, 144000, 0);
    int32_t g0, g1;
    player_fade_gains(&f, 720000, 1254, &g0, &g1);
    CHECK(g0 == 32767 && g1 == 32767, "斜坡起点之前(现在这一帧): 还是 1");
    player_fade_gains(&f, 816000, 1254, &g0, &g1);
    CHECK(g0 == 32767 && g1 == 32767 - (int32_t)((int64_t)32767 * 1254 / 144000),
          "斜坡起点是 1, 一帧(1254 帧)之后按比例降了一点");
}


static void test_frame_rules(void)
{
    /* 帧长: MPEG1 Layer III。44.1k 320k: 144*320000/44100 = 1044; 48k 320k: 960; 44.1k 128k: 417(+padding 1);
     * MPEG2 24k 64k: 72*64000/24000 = 192; MPEG2.5 8k 8k: 72*8000/8000 = 72 */
    /* 帧头 4 字节: FF | 111 版本(2) 层(2) 保护(1) | 码率(4) 采样率(2) 填充(1) 私有(1) | …
     * MPEG1 Layer III 无 CRC = FB; MPEG2 = F3; MPEG2.5 = E3。
     * 码率索引 320k = 14(E), 128k = 9; MPEG2 / 2.5 的 64k = 8, 8k = 1。
     * 采样率索引 44.1k = 0, 48k = 1; MPEG2 的 24k = 1; MPEG2.5 的 8k = 2 */
    uint8_t h[4] = { 0xFF, 0xFB, 0xE0, 0x00 };      /* MPEG1, Layer III, 320k, 44.1k, no pad */
    CHECK(player_mp3_frame_length(h) == 1044, "帧长: MPEG1 320k 44.1k = 1044");
    h[2] = 0xE4;                                    /* 320k, 48k */
    CHECK(player_mp3_frame_length(h) == 960, "帧长: MPEG1 320k 48k = 960");
    h[2] = 0x92;                                    /* 128k, 44.1k, pad */
    CHECK(player_mp3_frame_length(h) == 418, "帧长: 128k 44.1k + padding = 418");
    h[1] = 0xF3; h[2] = 0x84;                       /* MPEG2, Layer III, 64k(索引 8), 24k */
    CHECK(player_mp3_frame_length(h) == 192, "帧长: MPEG2 64k 24k = 192");
    h[1] = 0xE3; h[2] = 0x18;                       /* MPEG2.5, 8k, 8k */
    CHECK(player_mp3_frame_length(h) == 72, "帧长: MPEG2.5 8k = 72");
    h[0] = 0xFE; h[1] = 0xFB; h[2] = 0xE0;
    CHECK(player_mp3_frame_length(h) == 0, "帧头不对: 0");
    h[0] = 0xFF; h[1] = 0xFC; h[2] = 0xE0;          /* MPEG1, Layer II */
    CHECK(player_mp3_frame_length(h) == 0, "不是 Layer III: 0");
    h[1] = 0xFB; h[2] = 0x00;                       /* 自由格式码率 */
    CHECK(player_mp3_frame_length(h) == 0, "非法码率索引: 0");
    h[2] = 0xEC;                                    /* 保留的采样率索引 */
    CHECK(player_mp3_frame_length(h) == 0, "非法采样率索引: 0");
    CHECK(player_mp3_frame_length(NULL) == 0, "空指针: 0");
    CHECK(player_mp3_frame_length((const uint8_t *)"ID3") == 0, "ID3 标签开头: 0(交给解码器自己找)");

    /* 一帧到齐了没有(320k 44.1k 的一帧 1044 字节: 要 1048 才交给解码器) */
    CHECK(player_frame_ready(1044, 1048, false) == PLFR_GO, "整帧 + 下一帧头: 交给解码器");
    CHECK(player_frame_ready(1044, 2000, false) == PLFR_GO, "更多也一样");
    CHECK(player_frame_ready(1044, 1047, false) == PLFR_WAIT, "缺 1 个字节: 等");
    CHECK(player_frame_ready(1044, 1044, false) == PLFR_WAIT, "整帧在、下一帧头没到: 等");
    CHECK(player_frame_ready(1044, 100, false) == PLFR_WAIT, "帧本身没到齐: 等");
    CHECK(player_frame_ready(1044, 1044, true) == PLFR_LAST, "收完了: 整帧在、缺下一帧头 → 用自己的帧头凑数");
    CHECK(player_frame_ready(1044, 1047, true) == PLFR_LAST, "收完了: 整帧在、下一帧头只有一部分 → 同上");
    CHECK(player_frame_ready(1044, 1043, true) == PLFR_WAIT, "收完了但帧本身不全: 等(永远等不到, 由上层按超时丢)");
    CHECK(player_frame_ready(1044, 1048, true) == PLFR_GO, "收完了、也到齐了: 照常");
    CHECK(player_frame_ready(0, 10, false) == PLFR_GO && player_frame_ready(0, 1, true) == PLFR_GO,
          "帧头不合法: 照常交给解码器(它自己找下一帧)");

    /* 这一首解完了没有 */
    CHECK(player_seg_done(false, 0, 0, true, 9999, 6912) == false, "网络没收完: 不算完");
    CHECK(player_seg_done(true, 1, 0, true, 9999, 6912) == false, "环里还有这一首的: 不算完");
    CHECK(player_seg_done(true, 0, 0, true, 0, 6912) == true, "收完、环空、缓冲空: 解完了");
    CHECK(player_seg_done(true, 0, 50, true, 9999, 6912) == false, "缓冲里还有、而且这一轮解出过东西: 还没完");
    CHECK(player_seg_done(true, 0, 50, false, 9999, 6912) == true, "缓冲里剩半帧、这一轮什么都没解出、混音器有地方: 当作完");
    CHECK(player_seg_done(true, 0, 50, false, 1000, 6912) == false, "缓冲里剩东西、这一轮没解出、但混音器满了: 不算完(可能是没地方写)");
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
    printf("  还剩多久 / 提前量 / 预取推进\n"); test_remaining(); n++;
    test_lead_window();
    test_prefetch_next();
    printf("  淡入淡出\n"); test_fade(); n++;
    test_end_frame();
    printf("  MP3 帧长 / 一帧到齐了没有 / 解完了没有\n"); test_frame_rules(); n++;
    if (s_fail == 0) printf("PASS (%d groups)\n", n);
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
