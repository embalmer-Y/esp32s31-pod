/*
 * cli.h —— USB 控制台命令行入口(装配层, main/cli.c)
 */
#pragma once

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 启动 CLI 任务(USB-Serial/JTAG 行输入; 幂等性由调用方保证仅启动一次) */
esp_err_t cli_start(void);

/* SD 卡读写自检(main/sd_bench.c; CLI `sdtest [MB]` 调用): 写 MB 级校验文件后分别读进
 * 内部内存与 PSRAM 核对(缓冲前后带哨兵区), 用于实测 S31 SDMMC 的 DMA 越界风险 */
void sd_bench_run(int mb);

#ifdef __cplusplus
}
#endif
