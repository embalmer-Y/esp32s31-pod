/*
 * test_cube_ringbuf.c —— 环形缓冲回归(宿主, 自带 main)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -Wall -Wextra -I firmware/components/cubecore/include -I tools/host_stubs \
 *       -o /tmp/test_cube_ringbuf firmware/components/cubecore/test/test_cube_ringbuf.c \
 *       firmware/components/cubecore/cube_ringbuf.c tools/host_stubs/freertos_stubs.c \
 *   && /tmp/test_cube_ringbuf
 *
 * 覆盖: 读写基本量; 写满后只写进放得下的; 读空了只读出有的; 多次绕回后数据不乱(随机长度交替读写);
 * reset; 头尾在缓冲末端时拆成两段拷贝(容量取质数、每次从不同位置开始); 销毁。
 * (宿主是单线程桩: 这里不验并发, 只验数据通路)
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cube_ringbuf.h"
#include "esp_heap_caps.h"

/* 宿主没有 IDF 的堆: 桩的 heap_caps_malloc 由这里实现(直接用 libc) */
void *heap_caps_malloc(size_t n, unsigned caps);
void *heap_caps_malloc(size_t n, unsigned caps) { (void)caps; return malloc(n); }

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)

static uint8_t s_pattern[4096];

static void fill(uint8_t *p, size_t n, unsigned seed)
{
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(seed * 131u + i * 7u);
}

static void test_basic(void)
{
    cube_ringbuf_handle_t rb = cube_ringbuf_create(16);
    CHECK(rb != NULL, "创建");
    CHECK(cube_ringbuf_available(rb) == 0, "新的缓冲是空的");
    CHECK(cube_ringbuf_read(rb, s_pattern, 8) == 0, "空的读不出东西");

    fill(s_pattern, 10, 1);
    CHECK(cube_ringbuf_write(rb, s_pattern, 10) == 10, "写 10");
    CHECK(cube_ringbuf_available(rb) == 10, "可读 10");
    fill(s_pattern + 2048, 20, 9);
    CHECK(cube_ringbuf_write(rb, s_pattern + 2048, 20) == 6, "只剩 6 的空间: 只写进 6");
    CHECK(cube_ringbuf_available(rb) == 16, "满了: 16");

    uint8_t out[32];
    memset(out, 0xEE, sizeof(out));
    CHECK(cube_ringbuf_read(rb, out, 4) == 4 && memcmp(out, s_pattern, 4) == 0, "先写进的先读出");
    CHECK(cube_ringbuf_available(rb) == 12, "读出 4 后剩 12");
    fill(s_pattern + 1024, 8, 5);
    CHECK(cube_ringbuf_write(rb, s_pattern + 1024, 8) == 4, "腾出 4 的空间: 写进 4");
    CHECK(cube_ringbuf_read(rb, out, 32) == 16, "读 32 只读出 16");
    CHECK(memcmp(out, s_pattern + 4, 6) == 0 && memcmp(out + 6, s_pattern + 2048, 6) == 0 &&
          memcmp(out + 12, s_pattern + 1024, 4) == 0, "顺序对: 第一次写的后 6、第二次写的 6、第三次的 4");
    CHECK(out[16] == 0xEE, "没有多写一个字节");
    cube_ringbuf_destroy(rb);
}

static void test_wrap_random(void)
{
    enum { CAP = 997 };                    /* 质数: 绕回点每次都落在不同位置 */
    cube_ringbuf_handle_t rb = cube_ringbuf_create(CAP);
    static uint8_t mirror[1 << 16], got[1 << 16];
    size_t mlen = 0, taken = 0;
    unsigned rng = 12345u;
    for (int round = 0; round < 20000; round++) {
        rng = rng * 1103515245u + 12345u;
        if ((rng >> 16) & 1) {
            size_t n = (rng >> 8) % 300 + 1;
            size_t room = CAP - cube_ringbuf_available(rb);
            fill(s_pattern, n, round);
            size_t w = cube_ringbuf_write(rb, s_pattern, n);
            CHECK(w == (n < room ? n : room), "写入量 = min(要写的, 剩余空间)");
            memcpy(mirror + mlen, s_pattern, w);
            mlen += w;
        } else {
            size_t n = (rng >> 8) % 250 + 1;
            size_t r = cube_ringbuf_read(rb, got, n);
            CHECK(r == (n < mlen - taken ? n : mlen - taken), "读出量 = min(要读的, 可读的)");
            CHECK(memcmp(got, mirror + taken, r) == 0, "绕回之后读出的内容仍然对");
            taken += r;
            if (taken == mlen) taken = mlen = 0;
            if (mlen - taken != cube_ringbuf_available(rb)) CHECK(false, "available 与记的账一致");
        }
    }
    CHECK(cube_ringbuf_available(rb) == mlen - taken, "2 万轮之后账还是对的");
    cube_ringbuf_reset(rb);
    CHECK(cube_ringbuf_available(rb) == 0, "reset 之后空");
    fill(s_pattern, 5, 3);
    CHECK(cube_ringbuf_write(rb, s_pattern, 5) == 5 && cube_ringbuf_read(rb, got, 5) == 5 &&
          memcmp(got, s_pattern, 5) == 0, "reset 之后照常读写");
    cube_ringbuf_destroy(rb);
}

static void test_two_segment_copies(void)
{
    /* 让头和尾都停在缓冲的末端: 先写满, 读掉 1, 再写 1 → 写入要从末尾绕回开头 */
    enum { CAP = 64 };
    cube_ringbuf_handle_t rb = cube_ringbuf_create(CAP);
    uint8_t out[CAP];
    fill(s_pattern, CAP, 7);
    CHECK(cube_ringbuf_write(rb, s_pattern, CAP) == CAP, "写满");
    CHECK(cube_ringbuf_read(rb, out, 1) == 1, "读 1");
    uint8_t one = 0xAB;
    CHECK(cube_ringbuf_write(rb, &one, 1) == 1, "写 1(落在缓冲开头)");
    CHECK(cube_ringbuf_read(rb, out, CAP) == CAP, "全读出来");
    CHECK(memcmp(out, s_pattern + 1, CAP - 1) == 0 && out[CAP - 1] == 0xAB, "绕回的那 1 个字节接在最后");

    /* 读的时候拆两段: 头在中间, 尾在末尾 */
    fill(s_pattern, CAP, 8);
    CHECK(cube_ringbuf_write(rb, s_pattern, CAP) == CAP, "再写满");
    CHECK(cube_ringbuf_read(rb, out, CAP - 3) == CAP - 3, "读到离末尾 3");
    CHECK(cube_ringbuf_write(rb, s_pattern, 10) == 10, "再写 10(7 个在末尾、3 个绕回)");
    CHECK(cube_ringbuf_read(rb, out, CAP) == 13, "读出 13(3 个在末尾、10 个绕回)");
    CHECK(memcmp(out, s_pattern + CAP - 3, 3) == 0 && memcmp(out + 3, s_pattern, 10) == 0, "两段拼接正确");
    cube_ringbuf_destroy(rb);
}

int main(void)
{
    printf("test_cube_ringbuf:\n");
    printf("  基本读写\n"); test_basic();
    printf("  随机绕回\n"); test_wrap_random();
    printf("  两段拷贝\n"); test_two_segment_copies();
    cube_ringbuf_destroy(NULL);            /* 空指针安全 */
    cube_ringbuf_destroy(cube_ringbuf_create(4));
    if (s_fail == 0) printf("PASS (3 groups)\n");
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
