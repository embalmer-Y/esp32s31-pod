/*
 * mem_budget.c —— 内存预算审计(docs/内存预算表的板上执法点; 搬自 esp-cube main/mem_budget.c)
 *
 * esp-cube 的教训: 固定开销靠运行期堆碰运气, 结果是各种"创建任务失败/分配失败"的
 * 级联崩溃。本模块把"预算"变成板上可对账的数字: 每次调用打印 internal/dma/psram
 * 三域水位, 并对照下限表逐条判定。
 *
 * 下限表是【初值】—— M0 首板实测后校准并回填 docs/内存预算表:
 *   参照: esp-cube 精简镜像首板(2026-11-28)实测 internal free 153,391 / dma largest 96,256 /
 *   PSRAM 15.43MB 空闲(那份还带着蓝牙); 全功能镜像 63,167 / 31,744 时判定"内部已无余量"。
 *   esp-pod 去掉蓝牙与语音/AI, 余量应更大; 之后的 HTTPS(到网易云)、JSON 解析、播放器
 *   都要从这里出。
 * FAIL 只告警, 不 abort(内存硬断言 = 开机循环)。
 */
#include <stdio.h>
#include "sdkconfig.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "mem_budget.h"

static const char *TAG = "membudget";

/* 单条预算下限: largest/free 低于此值 = 该域已被挤入危险区 */
typedef struct {
    const char *name;
    uint32_t floor;        /* 下限(字节) */
    char why[128];         /* 为什么是这个数(UTF-8 中文, 留足) */
} mem_floor_t;

static const mem_floor_t s_floors[] = {
    { "dma_largest",   24576, "内部 DMA 最大连续块: WiFi 动态缓冲峰值 + 任务创建余量(初值)" },
    { "internal_free", 65536, "内部空闲: 留给 HTTPS/JSON/任务创建等瞬态(初值)" },
    { "psram_free",   6U<<20, "16MB 中留 6MB 哨兵: LVGL 双帧 0.85MB + 播放/封面/歌单缓存" },
};

void mem_budget_audit(const char *when)
{
    unsigned in_free  = (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    unsigned in_larg  = (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    unsigned dma_larg = (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    unsigned ps_free  = (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    unsigned ps_larg  = (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);

    ESP_LOGI(TAG, "audit[%s] internal free=%u largest=%u | dma largest=%u | psram free=%u largest=%u",
             when, in_free, in_larg, dma_larg, ps_free, ps_larg);

    /* 下限对账(顺序与 s_floors 一致; FAIL 只告警 —— 见文件头) */
    unsigned vals[3] = { dma_larg, in_free, ps_free };
    for (size_t i = 0; i < sizeof(s_floors) / sizeof(s_floors[0]); i++) {
        if (vals[i] < s_floors[i].floor) {
            ESP_LOGW(TAG, "audit[%s] FAIL %s=%u < %u (%s)",
                     when, s_floors[i].name, vals[i], s_floors[i].floor,
                     s_floors[i].why);
        }
    }
}

void mem_budget_dump(void)
{
    mem_budget_audit("cli");
    heap_caps_print_heap_info(MALLOC_CAP_8BIT);
}
