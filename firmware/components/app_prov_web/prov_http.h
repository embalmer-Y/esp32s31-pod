/*
 * prov_http.h —— 配网窗口的内置网页服务(组件私有; 2026-11-29 架构重构批次 E 从 prov_web.c 拆出)
 *
 * 四个地址: /(网页)、/api/scan(周边热点)、/api/status(试连进度)、/api/creds(提交 WiFi)。只在热点接口上监听。
 * 处理器要碰的窗口状态(判定逻辑、空闲计时、关窗请求)都住在 prov_web.c, 开窗时把指针交进来
 * (prov_http_host_t)。全部在 httpd 任务的栈上跑(内部 RAM, 8KB): 提交凭据那条路要写 NVS。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"           /* struct ifreq */

#include "prov_logic.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    SemaphoreHandle_t  lock;         /* 保护 *logic 与 *idle_ms(短临界) */
    prov_logic_t      *logic;
    uint32_t          *idle_ms;      /* 空闲计时: 有请求进来就清零 */
    volatile bool     *stop_req;     /* 试连成功后请 prov 任务关窗 */
    TaskHandle_t      *task;         /* 关窗的请求发给它(开窗过程中任务可能还没建: 那时是 NULL) */
} prov_http_host_t;

/* 起服务(只在 if_name 指定的网络接口上监听; if_name 可空 = 所有接口)。失败时服务没起、内部已收拾干净;
 * 关热点是调用方的事 */
esp_err_t prov_http_start(const prov_http_host_t *host, struct ifreq *if_name);
/* 停服务(等 httpd 任务退出); 没起过也无妨 */
void prov_http_stop(void);

#ifdef __cplusplus
}
#endif
