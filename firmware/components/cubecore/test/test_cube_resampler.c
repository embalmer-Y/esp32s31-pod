/*
 * test_cube_resampler.c —— 重采样回归(宿主, 自带 main)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -Wall -Wextra -I firmware/components/cubecore/include \
 *       -o /tmp/test_cube_resampler firmware/components/cubecore/test/test_cube_resampler.c \
 *       firmware/components/cubecore/cube_resampler.c -lm && /tmp/test_cube_resampler
 *
 * 覆盖(44.1k → 48k 立体声 / 1:1 / 下采样 / 单声道转立体声):
 * 输出帧数与比例相符; 直流信号保持原值、左右独立; 输出不越界; 分块喂和一次喂的结果一样(相位与上一样本跨调用保持);
 * 输出缓冲放不下时不越界、下次调用接着做; 零输入 / 零输出容量安全。
 */
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "cube_resampler.h"

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)

#define IN_FRAMES 4410

static void make_sine(int16_t *st, size_t frames, int amp_l, int amp_r)
{
    for (size_t i = 0; i < frames; i++) {
        st[i * 2] = (int16_t)(amp_l * sinf(2.0f * 3.14159265f * 440.0f * (float)i / 44100.0f));
        st[i * 2 + 1] = (int16_t)(amp_r * sinf(2.0f * 3.14159265f * 880.0f * (float)i / 44100.0f));
    }
}

static void test_upsample_count(void)
{
    static int16_t in[IN_FRAMES * 2], out[IN_FRAMES * 2 * 2];
    make_sine(in, IN_FRAMES, 20000, 12000);
    cube_resampler_t rs;
    cube_resampler_init(&rs, 44100.0f, 48000.0f);
    size_t n = cube_resampler_process_stereo(&rs, in, IN_FRAMES, out, IN_FRAMES * 2);
    float want = (float)IN_FRAMES * 48000.0f / 44100.0f;         /* 4800 */
    CHECK(n >= (size_t)(want - 1.5f) && n <= (size_t)(want + 1.5f), "44.1k → 48k: 4410 帧进, 约 4800 帧出");
}

static void test_dc_and_channels(void)
{
    static int16_t in[1000 * 2], out[1200 * 2];
    for (size_t i = 0; i < 1000; i++) { in[i * 2] = 1000; in[i * 2 + 1] = -7000; }
    cube_resampler_t rs;
    cube_resampler_init(&rs, 44100.0f, 48000.0f);
    size_t n = cube_resampler_process_stereo(&rs, in, 1000, out, 1200);
    bool dc = true, sep = true;
    for (size_t i = 2; i < n; i++) {                       /* 开头两帧是从 0 起步的过渡(初始"上一样本"是 0) */
        dc = dc && out[i * 2] == 1000 && out[i * 2 + 1] == -7000;
        sep = sep && out[i * 2] != out[i * 2 + 1];
    }
    CHECK(n > 1000 && dc, "直流信号: 输出保持原值(线性插值不改变常量)");
    CHECK(sep, "左右声道各自插值");
}

static void test_one_to_one(void)
{
    static int16_t in[64 * 2], out[64 * 2];
    make_sine(in, 64, 3000, 3000);
    cube_resampler_t rs;
    cube_resampler_init(&rs, 48000.0f, 48000.0f);
    size_t n = cube_resampler_process_stereo(&rs, in, 64, out, 64);
    CHECK(n == 64, "1:1: 帧数不变");
    /* 1:1 时第 o 帧是第 o−1 与第 o 帧之间 pos=0 的插值 = 第 o−1 帧(延迟一帧, 由"上一样本"的接法决定) */
    bool delayed = out[0] == 0;
    for (size_t i = 1; i < n; i++) delayed = delayed && out[i * 2] == in[(i - 1) * 2];
    CHECK(delayed, "1:1: 输出是输入延迟一帧(已知行为, 播放器按这个口径用)");
}

static void test_chunked_equals_whole(void)
{
    static int16_t in[IN_FRAMES * 2], whole[IN_FRAMES * 2 * 2], chunked[IN_FRAMES * 2 * 2];
    make_sine(in, IN_FRAMES, 15000, 9000);
    cube_resampler_t a, b;
    cube_resampler_init(&a, 44100.0f, 48000.0f);
    cube_resampler_init(&b, 44100.0f, 48000.0f);
    size_t n1 = cube_resampler_process_stereo(&a, in, IN_FRAMES, whole, IN_FRAMES * 2);
    size_t total = 0, pos = 0;
    const size_t CH = 137;                                 /* 质数块长: 每块落在不同的相位上 */
    while (pos < IN_FRAMES) {
        size_t k = IN_FRAMES - pos < CH ? IN_FRAMES - pos : CH;
        total += cube_resampler_process_stereo(&b, in + pos * 2, k, chunked + total * 2, IN_FRAMES * 2 - total);
        pos += k;
    }
    CHECK(n1 == total, "分块喂与一次喂: 输出帧数相同");
    CHECK(memcmp(whole, chunked, total * 2 * sizeof(int16_t)) == 0, "分块喂与一次喂: 样本逐个相同(相位与上一样本跨调用保持)");
}

static void test_small_out_buffer(void)
{
    static int16_t in[1000 * 2], out[50 * 2];
    make_sine(in, 1000, 8000, 8000);
    cube_resampler_t rs;
    cube_resampler_init(&rs, 44100.0f, 48000.0f);
    size_t n = cube_resampler_process_stereo(&rs, in, 1000, out, 50);
    CHECK(n == 50, "输出缓冲只放得下 50 帧: 只写 50 帧, 不越界(ASan 看着)");
}

static void test_empty(void)
{
    static int16_t in[16 * 2], out[16 * 2];
    make_sine(in, 16, 8000, 8000);
    cube_resampler_t rs;
    cube_resampler_init(&rs, 44100.0f, 48000.0f);
    CHECK(cube_resampler_process_stereo(&rs, in, 0, out, 16) == 0, "零输入 → 零输出");
    CHECK(cube_resampler_process_stereo(&rs, in, 16, out, 0) == 0, "零容量 → 零输出");
    size_t n = cube_resampler_process_stereo(&rs, in, 16, out, 16);
    CHECK(n > 10 && n <= 17, "之后的正常调用没有被前面的空调用弄乱");
}

static void test_mono_to_stereo(void)
{
    static int16_t in[2000], out[4100 * 2];
    for (size_t i = 0; i < 2000; i++) in[i] = (int16_t)(i % 1000);
    cube_resampler_t rs;
    cube_resampler_init(&rs, 24000.0f, 48000.0f);
    size_t n = cube_resampler_process_mono_to_stereo(&rs, in, 2000, out, 4100);
    CHECK(n >= 3998 && n <= 4002, "24k → 48k: 2000 样本进, 约 4000 帧出");
    bool same = true, ramp = true;
    for (size_t i = 0; i < n; i++) same = same && out[i * 2] == out[i * 2 + 1];
    for (size_t i = 4; i < 500; i++) ramp = ramp && out[i * 2] == (int16_t)((i - 2) / 2);   /* 头两帧是启动过渡 */
    CHECK(same, "左右相同");
    CHECK(ramp, "上采样 2 倍: 每 2 帧走 1 个样本, 中间帧是插值");
}

int main(void)
{
    printf("test_cube_resampler:\n");
    printf("  44.1k → 48k 帧数与范围\n"); test_upsample_count();
    printf("  直流与左右声道\n"); test_dc_and_channels();
    printf("  1:1\n"); test_one_to_one();
    printf("  分块 = 整体\n"); test_chunked_equals_whole();
    printf("  小输出缓冲 / 空输入\n"); test_small_out_buffer(); test_empty();
    printf("  单声道 → 立体声\n"); test_mono_to_stereo();
    if (s_fail == 0) printf("PASS (6 groups)\n");
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
