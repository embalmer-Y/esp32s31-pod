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
 * Range 请求头; 2026-11-29 加: 还剩多久怎么估(按字节折算 / 标签修正 / 按歌曲时长 / 算不出来 / 大数)、
 * 提前量的边界、预取时播不了怎么往后找(循环 / 上限 / 只有一首)、结尾淡出(线性 / 只降不升 / 下限)、
 * 起播淡入、给一段 PCM 乘斜坡增益(恒定 / 0→1 / 1→0 / 不衰减时逐样本不动)。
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

static void test_fade_out(void)
{
    const uint32_t lead = 5000;
    player_fade_out_t f = { false, 32767 };
    CHECK(player_fade_out_step(&f, 100, lead, 0) == 32767, "没开始: 一直不衰减");
    CHECK(player_fade_out_step(NULL, 100, lead, 0) == 32767, "NULL: 不衰减");
    player_fade_out_begin(NULL);

    player_fade_out_begin(&f);
    CHECK(f.on && f.gain_q15 == 32767, "开始: 满增益");
    CHECK(player_fade_out_step(&f, 5000, lead, 0) == 32767, "还剩 5 秒: 不衰减");
    CHECK(player_fade_out_step(&f, 2500, lead, 0) == 16384, "还剩 2.5 秒: 一半");
    CHECK(player_fade_out_step(&f, 0, lead, 0) == 0, "放完: 0");
    CHECK(player_fade_out_step(&f, -1, lead, 0) == 0, "算不出来(已开始): 按 0");

    player_fade_out_begin(&f);
    CHECK(player_fade_out_step(&f, 1000, lead, 0) == 6553, "还剩 1 秒: 20%");
    CHECK(player_fade_out_step(&f, 4000, lead, 0) == 6553, "剩余时间估多了(歌比想的长): 停在原地, 不回升");
    CHECK(player_fade_out_step(&f, 3000, lead, 0) == 6553, "还是比开始时高: 继续停");
    CHECK(player_fade_out_step(&f, 500, lead, 0) == 3277, "降到比当前低了: 跟着降");
    CHECK(player_fade_out_step(&f, 0, 0, 0) == 0, "lead 为 0(防御): 放完就是 0");

    player_fade_out_begin(&f);
    CHECK(player_fade_out_step(&f, 100, lead, 655) == 655, "数据没收完: 停在下限(2%)");
    CHECK(player_fade_out_step(&f, 0, lead, 655) == 655, "估计说放完了, 但结尾没确定: 仍是下限");
    CHECK(player_fade_out_step(&f, 0, lead, 0) == 0, "收完了(下限 0): 降到 0");
    CHECK(player_fade_out_step(&f, 4000, lead, 0) == 0, "已经到 0: 不回升");
    player_fade_out_begin(&f);
    CHECK(player_fade_out_step(&f, 2500, lead, -5) == 16384, "下限为负(防御): 当 0");

    CHECK(!player_in_lead_window(6000, lead), "还剩 6 秒: 不该开始淡出");
    CHECK(player_in_lead_window(5000, lead), "还剩 5 秒: 该开始了");
}

static void test_end_frame(void)
{
    /* 解到第 720,000 帧(15 秒), 估计还剩 5,000 毫秒: 结尾在第 960,000 帧 */
    uint64_t end = player_song_end_frame(720000, 5000, 48000);
    CHECK(end == 960000, "结尾帧号 = 当前帧 + 剩余毫秒 × 48");
    CHECK(player_frame_remain_ms(end, 720000, 48000) == 5000, "现在这一帧: 还剩 5,000 毫秒");
    CHECK(player_frame_remain_ms(end, 720000 + 1254, 48000) == 4973, "一帧(1254 帧 = 26.125 毫秒)之后: 还剩 4,973 毫秒");
    CHECK(player_frame_remain_ms(end, 960000 - 480, 48000) == 10, "结尾前 10 毫秒");
    CHECK(player_frame_remain_ms(end, 960000, 48000) == 0, "结尾那一帧: 0");
    CHECK(player_frame_remain_ms(end, 970000, 48000) == 0, "过了结尾: 0(不是负数)");
    CHECK(player_song_end_frame(720000, 0, 48000) == 0 && player_song_end_frame(720000, -1, 48000) == 0,
          "没有估计(0 / 负数): 结尾帧号是 0");
    CHECK(player_frame_remain_ms(0, 720000, 48000) == 0, "没有结尾帧号: 0");
    /* 同一圈里连着解 40 帧: 每一帧的剩余时间都要各减各的 */
    uint64_t f = 720000;
    int64_t first = player_frame_remain_ms(end, f, 48000), last = first;
    for (int i = 0; i < 40; i++) { f += 1254; last = player_frame_remain_ms(end, f, 48000); }
    CHECK(first - last == 1045, "连解 40 帧(每帧 1254 帧 = 26.125 毫秒): 剩余时间少了 40 × 26.125 = 1,045 毫秒");
}

static void test_fade_in(void)
{
    const uint64_t len = 48 * 300;                  /* 300 毫秒 */
    player_fade_in_t fi = { false, 0, 0 };
    CHECK(player_fade_in_gain(&fi, 12345) == 32767, "没开: 不衰减");
    CHECK(player_fade_in_gain(NULL, 1) == 32767, "NULL: 不衰减");
    player_fade_in_begin(NULL, 0, len);

    player_fade_in_begin(&fi, 1000, len);
    CHECK(fi.on, "开了");
    CHECK(player_fade_in_gain(&fi, 999) == 0, "起点之前: 0");
    CHECK(player_fade_in_gain(&fi, 1000) == 0, "起点: 0");
    CHECK(player_fade_in_gain(&fi, 1000 + len / 2) == 16383, "一半: 一半");
    CHECK(player_fade_in_gain(&fi, 1000 + len - 1) < 32767, "最后一帧: 还差一点");
    CHECK(player_fade_in_gain(&fi, 1000 + len) == 32767, "斜坡之后: 不衰减");

    player_fade_in_begin(&fi, 1000, 0);
    CHECK(!fi.on && player_fade_in_gain(&fi, 1000) == 32767, "长度为 0: 等于没开");
}

static void test_apply_gain(void)
{
    int16_t pcm[8] = { 10000, -10000, 32767, -32768, 1, -1, 20000, -20000 };
    int16_t keep[8];
    memcpy(keep, pcm, sizeof(pcm));

    player_apply_gain(pcm, 4, 32767, 32767);
    CHECK(memcmp(pcm, keep, sizeof(pcm)) == 0, "两头都不衰减: 一个样本不动");
    player_apply_gain(pcm, 4, 40000, 40000);
    CHECK(memcmp(pcm, keep, sizeof(pcm)) == 0, "增益超过 1(防御): 也当不衰减");
    player_apply_gain(NULL, 4, 0, 0);
    player_apply_gain(pcm, 0, 0, 0);

    player_apply_gain(pcm, 4, 16384, 16384);
    CHECK(pcm[0] == 5000 && pcm[1] == -5000, "恒定一半: 样本减半");
    CHECK(pcm[2] == 16383 && pcm[3] == -16384, "恒定一半: 满幅样本(负的向负方向取整)");
    CHECK(pcm[4] == 0 && pcm[5] == -1 && pcm[6] == 10000 && pcm[7] == -10000,
          "恒定一半: 其余样本(−1 的一半向负取整成 −1, 只有 1 LSB)");

    memcpy(pcm, keep, sizeof(pcm));
    int16_t big[200];
    for (int i = 0; i < 200; i++) big[i] = 32767;
    player_apply_gain(big, 100, 0, 32767);
    CHECK(big[0] == 0 && big[1] == 0, "斜坡 0 → 1: 第 0 帧是 0");
    CHECK(big[198] > 32000 && big[198] < 32767, "斜坡: 最后一帧接近但不等于满幅");
    {
        _Bool mono = 1;
        for (int i = 0; i < 99; i++) mono = mono && big[2 * i] <= big[2 * i + 2];
        CHECK(mono, "斜坡: 逐帧不减");
    }

    for (int i = 0; i < 8; i++) pcm[i] = 20000;
    player_apply_gain(pcm, 4, 32767, 0);
    CHECK(pcm[0] == 20000, "斜坡 1 → 0: 第 0 帧不衰减");
    CHECK(pcm[6] > 0 && pcm[6] < 6000, "斜坡 1 → 0: 最后一帧还剩一点(下一帧才是 0)");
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
    printf("  结尾淡出 / 起播淡入 / 乘增益\n"); test_fade_out(); n++;
    test_end_frame();
    test_fade_in();
    test_apply_gain();
    if (s_fail == 0) printf("PASS (%d groups)\n", n);
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
