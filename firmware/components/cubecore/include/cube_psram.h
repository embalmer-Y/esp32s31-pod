/*
 * cube_psram.h —— 常驻大缓冲的 PSRAM 落点(docs/22 §2 规则 6)
 *
 * 内部 SRAM 只留给实时/DMA/flash 写路径(S31 上 IRAM 与 DRAM 共用 492KB,
 * 每字节静态都直接挤占堆)。常驻且大小固定的非实时缓冲不在 .bss 里静态占位,
 * 改经本头懒分配: 首次使用落 PSRAM, 无 PSRAM 或分配失败时回退内部堆
 * (与 cube_ringbuf 同口径), 无 PSRAM 的板上行为退回原静态数组等价。
 *
 * 用法: 调用方持有文件级 `static T *slot;`(零初始化), 每次进入使用路径取一次:
 *     T *buf = cube_psram_static((void **)&slot, sizeof(T) * N);
 *     if (buf == NULL) return <失败>;         // PSRAM 与内部堆都分配失败
 * 缓冲一经分配常驻不释放 —— 瞬态缓冲请直接用堆, 不要用本接口。
 */
#pragma once

#include <stddef.h>
#include <stdlib.h>

#if __has_include("esp_heap_caps.h")
#include "esp_heap_caps.h"
#define CUBE_PSRAM_HAVE_HEAP_CAPS 1
#else
#define CUBE_PSRAM_HAVE_HEAP_CAPS 0   /* 宿主回归: 无 IDF 堆, 走 libc */
#endif

static inline void *cube_psram_static(void **slot, size_t bytes)
{
    if (*slot == NULL) {
#if CUBE_PSRAM_HAVE_HEAP_CAPS
        *slot = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (*slot == NULL) {
            *slot = malloc(bytes);
        }
#else
        *slot = malloc(bytes);
#endif
    }
    return *slot;
}
