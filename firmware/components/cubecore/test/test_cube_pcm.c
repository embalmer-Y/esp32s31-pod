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
 * 分拍斜坡上每一拍的起点 / 终点。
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

static void test_step(void)
{
    const int total = 15;
    CHECK(cube_ramp_step_q15(15, total) == 32767, "第 15 拍(共 15 拍)的起点: 1");
    CHECK(cube_ramp_step_q15(1, total) == (int32_t)(32767 / 15), "第 1 拍的起点: 1/15(它自己的终点是 0)");
    CHECK(cube_ramp_step_q15(1, total) - 1 >= 0 && cube_ramp_step_q15(8, total) == (int32_t)((int64_t)8 * 32767 / total),
          "第 8 拍的起点: 8/15");
    CHECK(cube_ramp_step_q15(0, total) == 0 && cube_ramp_step_q15(-3, total) == 0, "第 0 拍 / 负数: 0");
    CHECK(cube_ramp_step_q15(3, 0) == 0 && cube_ramp_step_q15(3, -1) == 0, "总拍数为 0 / 负数(防御): 0");
    CHECK(cube_ramp_step_q15(20, 15) == 32767, "超出总拍数(防御): 1");
    /* 整条斜坡: 第 k 拍从 step(k) 到 step(k-1), 第 1 拍的终点是 0 —— 中间每一拍的终点都等于下一拍的起点 */
    for (int k = 2; k <= total; k++) {
        CHECK(cube_ramp_step_q15(k, total) > cube_ramp_step_q15(k - 1, total), "斜坡逐拍下降");
    }
    CHECK(cube_ramp_step_q15(1, 1) == 32767, "只有 1 拍: 整拍从 1 到 0");
}

int main(void)
{
    printf("test_cube_pcm:\n");
    printf("  增益斜坡\n"); test_ramp();
    printf("  分拍斜坡\n"); test_step();
    if (s_fail == 0) printf("PASS (2 groups)\n");
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
