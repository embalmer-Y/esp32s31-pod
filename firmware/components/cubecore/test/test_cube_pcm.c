/*
 * test_cube_pcm.c —— PCM 增益斜坡回归(宿主, 自带 main)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -fno-omit-frame-pointer -Wall -Wextra -Wno-unused-parameter \
 *       -I firmware/components/cubecore/include \
 *       -o /tmp/test_cube_pcm firmware/components/cubecore/test/test_cube_pcm.c \
 *       firmware/components/cubecore/cube_pcm.c \
 *   && /tmp/test_cube_pcm
 *
 * 覆盖: 恒定增益、0→1 / 1→0 的斜坡(首尾相接、逐帧单调)、两头都不衰减时逐样本不动、越界防御;
 * 按位置走的斜坡 cube_ramp(淡入 / 淡出 / 按拍 / 长度为 0 / NULL / 位置很大时不溢出);
 * 按位置走的淡出控制 cube_fade(逐拍报位置 / 首尾相接 / 最后一拍 / 取消 / len 不到 1)。
 */
#include <stdio.h>
#include <string.h>

#include "cube_pcm.h"

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)

static void test_ramp(void)
{
    int16_t pcm[8] = { 10000, -10000, 32767, -32768, 1, -1, 20000, -20000 };
    int16_t keep[8];
    memcpy(keep, pcm, sizeof(pcm));

    cube_pcm_ramp_gain(pcm, 4, 32767, 32767);
    CHECK(memcmp(pcm, keep, sizeof(pcm)) == 0, "两头都不衰减: 一个样本不动");
    cube_pcm_ramp_gain(pcm, 4, 40000, 40000);
    CHECK(memcmp(pcm, keep, sizeof(pcm)) == 0, "增益超过 1(防御): 也当不衰减");
    cube_pcm_ramp_gain(NULL, 4, 0, 0);
    cube_pcm_ramp_gain(pcm, 0, 0, 0);

    cube_pcm_ramp_gain(pcm, 4, 16384, 16384);
    CHECK(pcm[0] == 5000 && pcm[1] == -5000, "恒定一半: 样本减半");
    CHECK(pcm[2] == 16383 && pcm[3] == -16384, "恒定一半: 满幅样本(负的向负方向取整)");
    CHECK(pcm[4] == 0 && pcm[5] == -1 && pcm[6] == 10000 && pcm[7] == -10000,
          "恒定一半: 其余样本(−1 的一半向负取整成 −1, 只有 1 LSB)");

    int16_t big[200];
    for (int i = 0; i < 200; i++) big[i] = 32767;
    cube_pcm_ramp_gain(big, 100, 0, 32767);
    CHECK(big[0] == 0 && big[1] == 0, "斜坡 0 → 1: 第 0 帧是 0");
    CHECK(big[198] > 32000 && big[198] < 32767, "斜坡: 最后一帧接近但不等于满幅");
    {
        _Bool mono = 1;
        for (int i = 0; i < 99; i++) mono = mono && big[2 * i] <= big[2 * i + 2];
        CHECK(mono, "斜坡: 逐帧不减");
    }

    for (int i = 0; i < 8; i++) pcm[i] = 20000;
    cube_pcm_ramp_gain(pcm, 4, 32767, 0);
    CHECK(pcm[0] == 20000, "斜坡 1 → 0: 第 0 帧不衰减");
    CHECK(pcm[6] > 0 && pcm[6] < 6000, "斜坡 1 → 0: 最后一帧还剩一点(下一帧才是 0)");

    /* 首尾相接: 两段斜坡 1→0.5、0.5→0 拼起来, 接缝处没有台阶 */
    int16_t join[8];
    for (int i = 0; i < 8; i++) join[i] = 10000;
    cube_pcm_ramp_gain(join, 2, 32767, 16384);          /* 第 0 帧 1.0, 第 1 帧 0.75; 之后 0.5 */
    cube_pcm_ramp_gain(join + 4, 2, 16384, 0);          /* 第 2 帧 0.5, 第 3 帧 0.25 */
    CHECK(join[0] == 10000 && join[2] >= 7498 && join[2] <= 7501 && join[4] == 5000 && join[6] == 2500,
          "两段斜坡首尾相接: 1.0 / 0.75 / 0.5 / 0.25, 接缝处没有台阶");

    cube_pcm_ramp_gain(join, 4, -5, -5);
    CHECK(join[0] == 0 && join[1] == 0 && join[6] == 0, "增益为负(防御): 当 0");
}

static void test_ramp_curve(void)
{
    cube_ramp_t r;
    /* 淡入: 从第 100 帧起 200 帧之内 0 → 1 */
    cube_ramp_set(&r, 100, 200, 0, 32767);
    CHECK(cube_ramp_at(&r, 0) == 0 && cube_ramp_at(&r, 99) == 0 && cube_ramp_at(&r, 100) == 0, "起点及之前: 起点值");
    CHECK(cube_ramp_at(&r, 101) > 0 && cube_ramp_at(&r, 101) < 400, "起点之后一点点: 升了一点");
    CHECK(cube_ramp_at(&r, 200) == 16383, "一半");
    CHECK(cube_ramp_at(&r, 299) < 32767 && cube_ramp_at(&r, 299) > 32600, "终点前一点点: 快到了");
    CHECK(cube_ramp_at(&r, 300) == 32767 && cube_ramp_at(&r, 100000) == 32767, "终点及之后: 终点值");

    /* 淡出 15 拍: 第 0 拍从 1 开始, 第 1 拍是 14/15, 最后一拍从 1/15 开始、到 0 结束 */
    cube_ramp_set(&r, 50, 15, 32767, 0);
    CHECK(cube_ramp_at(&r, 50) == 32767, "第 0 拍的起点: 1");
    CHECK(cube_ramp_at(&r, 51) == 32767 - 32767 / 15, "第 1 拍的起点: 14/15");
    CHECK(cube_ramp_at(&r, 64) == 32767 - (int32_t)((int64_t)32767 * 14 / 15) && cube_ramp_at(&r, 65) == 0,
          "最后一拍: 从 1/15 到 0");
    CHECK(cube_ramp_at(&r, 70) == 0 && cube_ramp_at(&r, 49) == 32767, "斜坡之外: 两头都是端点的值");
    for (int k = 2; k <= 15; k++) {
        CHECK(cube_ramp_at(&r, (uint64_t)(50 + k)) < cube_ramp_at(&r, (uint64_t)(50 + k - 1)), "淡出: 逐拍下降");
    }
    /* 只有一拍: 整拍从 1 到 0 */
    cube_ramp_set(&r, 7, 1, 32767, 0);
    CHECK(cube_ramp_at(&r, 7) == 32767 && cube_ramp_at(&r, 8) == 0, "只有 1 拍: 从 1 直接到 0");

    /* 长度为 0 / 全零: 这条斜坡不存在, 任何位置都不衰减(零值安全) */
    cube_ramp_set(&r, 0, 0, 0, 32767);
    CHECK(cube_ramp_at(&r, 0) == 32767 && cube_ramp_at(&r, 999) == 32767, "长度为 0: 不衰减");
    cube_ramp_set(&r, 10, 0, 32767, 0);
    CHECK(cube_ramp_at(&r, 10) == 32767, "长度为 0 的淡出: 不衰减");
    memset(&r, 0, sizeof(r));
    CHECK(cube_ramp_at(&r, 10) == 32767, "全零的结构体: 不衰减(不是静音)");
    CHECK(cube_ramp_at(NULL, 5) == 32767, "NULL: 不衰减");
    cube_ramp_set(NULL, 0, 0, 0, 0);

    /* 位置很大(连续播放几小时的帧号)不溢出; 起点之前不出负数 */
    cube_ramp_set(&r, 4000000000ULL, 144000, 32767, 0);
    CHECK(cube_ramp_at(&r, 3999999999ULL) == 32767 && cube_ramp_at(&r, 4000000000ULL) == 32767, "40 亿帧: 起点仍是 1");
    CHECK(cube_ramp_at(&r, 4000144000ULL) == 0 && cube_ramp_at(&r, 4000144001ULL) == 0, "40 亿帧: 终点 0");
    CHECK(cube_ramp_at(&r, 4000000000ULL + 72000) == 32767 - 16383, "40 亿帧: 一半(淡出的一半是 16384: 1 减去淡入的一半 16383)");
}

static void test_fade_ctrl(void)
{
    cube_fade_t f;
    int32_t g0, g1;

    /* 全零: 没在淡出, 增益是满的 */
    memset(&f, 0, sizeof(f));
    CHECK(!cube_fade_active(&f), "全零: 没在淡出");
    CHECK(cube_fade_beat(&f, 100, &g0, &g1) && g0 == 32767 && g1 == 32767, "没在淡出: 增益满、不算最后一拍");
    CHECK(!cube_fade_active(NULL) && cube_fade_beat(NULL, 100, &g0, &g1) && g0 == 32767, "NULL(防御)");

    /* 从第 4576 拍起 15 拍: 逐拍报"现在的拍号", 第一拍从 1 开始, 第 15 拍到 0 结束(那一拍返回 false) */
    cube_fade_start(&f, 4576, 15);
    CHECK(cube_fade_active(&f), "开始了");
    CHECK(cube_fade_beat(&f, 4576, &g0, &g1) && g0 == 32767 && g1 == 32767 - 32767 / 15, "第 1 拍: 1 → 14/15");
    int32_t prev = g1;
    int beats = 1;
    for (uint64_t p = 4577;; p++) {
        bool more = cube_fade_beat(&f, p, &g0, &g1);
        CHECK(g0 == prev, "每一拍的起点 = 上一拍的终点(首尾相接)");
        CHECK(g1 < g0, "逐拍下降");
        prev = g1;
        beats++;
        if (!more) break;
    }
    CHECK(beats == 15 && g1 == 0, "一共 15 拍, 最后一拍到 0 并返回 false");
    cube_fade_cancel(&f);
    CHECK(!cube_fade_active(&f) && cube_fade_beat(&f, 5000, &g0, &g1) && g0 == 32767, "取消之后: 没在淡出");

    /* 拍号很小 / len 不到 1(按 1 拍算) */
    cube_fade_start(&f, 0, 0);
    CHECK(cube_fade_active(&f) && !cube_fade_beat(&f, 0, &g0, &g1) && g0 == 32767 && g1 == 0, "len 为 0: 一拍从 1 到 0");
    cube_fade_start(&f, 10, 3);
    CHECK(cube_fade_beat(&f, 10, &g0, &g1) && cube_fade_beat(&f, 11, &g0, &g1) && !cube_fade_beat(&f, 12, &g0, &g1),
          "3 拍: 前两拍 true, 第三拍 false");
    cube_fade_cancel(&f);
}

int main(void)
{
    printf("test_cube_pcm:\n");
    printf("  增益斜坡\n"); test_ramp();
    printf("  按位置走的斜坡\n"); test_ramp_curve();
    printf("  按位置走的淡出控制\n"); test_fade_ctrl();
    if (s_fail == 0) printf("PASS (3 groups)\n");
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
