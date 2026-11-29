/*
 * cli.h —— USB 控制台命令行入口(装配层, main/cli.c)
 *
 * 给 main 的入口只有 cli_start。命令在 cli_board.c / cli_net.c / cli_service.c / cli_capture.c 里,
 * 登记在各自的命令表上(约定见 cli_internal.h); 加命令只改那张表, help 自动跟着变。
 */
#pragma once

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 启动 CLI 任务(USB-Serial/JTAG 行输入; 幂等性由调用方保证仅启动一次) */
esp_err_t cli_start(void);

#ifdef __cplusplus
}
#endif
