/*
 * flow.h —— 启动流程(装配层, main/flow.c): 决定屏幕显示哪一页、什么时候开/关配网窗口
 *
 * DESIGN.md §2 的用户流程:
 *   没有凭据        → 开配网窗口(一直开到配成功), 屏幕显示配网页
 *   有凭据、连上了  → 联网状态页(M2 起是登录页)
 *   有凭据、开机连不上(超过 ESP_POD_NET_BOOT_TIMEOUT_MS) → 开配网窗口(带空闲超时), 配网页
 *   配网窗口关上    → 联网状态页
 * 页面的实际显示由 main/ui_port_esp.c 写进数据模型; 本模块只做决定。
 */
#pragma once

#include <stdbool.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 订阅事件、决定初始页面、必要时开配网窗口。在 app_net_start() 之后、显示初始化之前调用
 * (显示失败时流程照常运行, 只是没地方画) */
esp_err_t flow_start(void);

/* CLI 调试: 强制显示某一页("touch"/"prov"/"net"), 或 "auto" 交还给自动流程 */
esp_err_t flow_debug_page(const char *name);

/* 配网窗口现在是不是本模块开着(或正在等它开) */
bool flow_prov_window(void);

#ifdef __cplusplus
}
#endif
