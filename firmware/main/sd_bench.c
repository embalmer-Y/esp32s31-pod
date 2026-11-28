/*
 * sd_bench.c —— SD 卡读写自检(CLI `sdtest [MB]`; 原样搬自 esp-cube, 首板实测用)
 *
 * 背景: S31 的 SDMMC 有上游"DMA 越界约 4KB 写坏堆"的报告(espressif/esp-idf #18976,
 * 乐鑫未复现、未修复)。本自检把这条通路压一遍:
 *   1. 用确定性伪随机序列写出一个 MB 级文件;
 *   2. 分别读进【内部 DMA 内存】与【PSRAM】的缓冲区, 缓冲区前后各留 4KB 哨兵(填 0xA5);
 *   3. 核对读回数据与重新生成的序列、哨兵区是否完好。
 * 任一不符 = 数据错或 DMA 越界; 全过之后再跑 CLI `memcheck` 复核堆链。
 * 速度按实测打印(SDMMC 4-bit @ 板级频率)。写卡上的 /sdcard/logs/sdtest.bin。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"

#define SB_CHUNK     (32 * 1024)
#define SB_GUARD     4096
#define SB_PATH      "/sdcard/logs/sdtest.bin"
#define SB_GUARD_VAL 0xA5

static uint32_t sb_prng(uint32_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 17;
    *s ^= *s << 5;
    return *s;
}

static bool sb_guards_intact(const uint8_t *raw)
{
    for (size_t i = 0; i < SB_GUARD; i++) {
        if (raw[i] != SB_GUARD_VAL || raw[SB_GUARD + SB_CHUNK + i] != SB_GUARD_VAL) return false;
    }
    return true;
}

/* 把文件读进 buf(位于 raw + SB_GUARD), 与序列逐字核对。
 * 返回不匹配字节数(打不开文件返回 UINT32_MAX); 速度与哨兵结果经出参带回 */
static uint32_t sb_read_verify(uint32_t *seed, const uint8_t *raw, uint8_t *buf,
                               uint32_t *kbps, bool *guards_ok)
{
    FILE *f = fopen(SB_PATH, "rb");
    if (f == NULL) {
        printf("  sdtest: 打不开 %s\n", SB_PATH);
        return UINT32_MAX;
    }
    *seed = 0x12345678;
    uint32_t bad = 0, total = 0;
    int64_t t0 = esp_timer_get_time();
    for (;;) {
        size_t n = fread(buf, 1, SB_CHUNK, f);
        if (n == 0) break;
        total += (uint32_t)n;
        for (size_t i = 0; i + 4 <= n; i += 4) {
            uint32_t got, want = sb_prng(seed);
            memcpy(&got, buf + i, 4);
            if (got != want && bad < 100000) {
                if (bad < 3) {
                    printf("    数据错 @+%lu: 读到 %08lx 期望 %08lx\n",
                           (unsigned long)(total - n + i), (unsigned long)got, (unsigned long)want);
                }
                bad++;
            }
        }
        if (n < SB_CHUNK) break;
    }
    int64_t ms = (esp_timer_get_time() - t0) / 1000;
    *kbps = ms > 0 ? total / 1024 * 1000 / (uint32_t)ms : 0;
    fclose(f);
    *guards_ok = sb_guards_intact(raw);
    return bad;
}

void sd_bench_run(int mb)
{
    if (mb < 1) mb = 1;
    if (mb > 32) mb = 32;
    const uint32_t chunks = (uint32_t)mb * 1024 * 1024 / SB_CHUNK;

    uint32_t *wbuf = heap_caps_malloc(SB_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (wbuf == NULL) {
        printf("  sdtest: 内存不足\n");
        return;
    }
    FILE *f = fopen(SB_PATH, "wb");
    if (f == NULL) {
        free(wbuf);
        printf("  sdtest: 建不了 %s(卡挂载了吗? 先 sdretry)\n", SB_PATH);
        return;
    }
    uint32_t seed = 0x12345678, wbad = 0;
    int64_t t0 = esp_timer_get_time();
    for (uint32_t c = 0; c < chunks; c++) {
        for (size_t i = 0; i < SB_CHUNK / 4; i++) wbuf[i] = sb_prng(&seed);
        if (fwrite(wbuf, 1, SB_CHUNK, f) != SB_CHUNK) {
            wbad++;
            break;
        }
    }
    int64_t wms = (esp_timer_get_time() - t0) / 1000;
    fclose(f);
    free(wbuf);

    if (wbad) {
        printf("  sdtest %dMB: 写失败\n", mb);
        return;
    }
    printf("  sdtest %dMB: 写完成(%lu KB/s)\n", mb,
           wms > 0 ? (unsigned long)((uint64_t)chunks * SB_CHUNK / 1024 * 1000 / wms) : 0);

    for (int pass = 0; pass < 2; pass++) {
        uint32_t caps = pass == 0 ? (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
                                  : (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        uint8_t *raw = heap_caps_malloc(SB_CHUNK + 2 * SB_GUARD, caps);
        if (raw == NULL) {
            printf("    %s: 分配不到缓冲, 跳过\n", pass == 0 ? "内部内存" : "PSRAM");
            continue;
        }
        memset(raw, SB_GUARD_VAL, SB_CHUNK + 2 * SB_GUARD);
        uint32_t kbps = 0;
        bool guards_ok = false;
        uint32_t bad = sb_read_verify(&seed, raw, raw + SB_GUARD, &kbps, &guards_ok);
        if (bad != UINT32_MAX) {
            printf("    %s读回: %lu KB/s | 数据核对: %s | 哨兵区: %s\n",
                   pass == 0 ? "内部内存" : "PSRAM", (unsigned long)kbps,
                   bad == 0 ? "全部一致" : "有错误!", guards_ok ? "完好" : "被改写(越界!)");
        }
        free(raw);
    }
    printf("  (接着跑 memcheck 复核堆链)\n");
}
