/*
 * shell.h —— 应用控制器(装配层, main/shell.c): 产品层面"谁来决定做什么"
 *
 * 全机只有这一处做下面两类决定, 别处只执行(DESIGN.md §2):
 *
 * 1. 显示哪一页 —— 启动流程与页面路由:
 *      没有凭据                          → 开配网窗口(一直开到配成功), 屏幕显示配网页
 *      有凭据、连上了                    → 没登录显示登录页, 登录了显示主页(歌单在后台载入)
 *      有凭据、开机连不上(超过 ESP_POD_NET_BOOT_TIMEOUT_MS) → 开配网窗口(带空闲超时), 配网页
 *      配网窗口关上 / 网络或登录状态变了  → 按上面的规则重新挑
 *    页面的实际显示由 main/ui_port_model.c 写进数据模型; 本模块只做决定。
 *
 * 2. 按键的语义。板级监测(app_board)只把"哪个键、短按还是长按"发成 CUBE_EVT_KEY, 这里订阅它:
 *      电源键  短按 = 音量 +5%           长按通知 = 关机前保存设置(开关机本身由电源管理芯片硬件执行)
 *      底部键  短按 = 音量 −5%           长按     = 亮屏 / 熄屏
 *    动作本身走界面后端的入口: 调音量 ui_ctl_volume_step(main/ui_port_ctl.c, 控制台 `vol` 与将来的音量条也走它)、
 *    熄屏 / 亮屏 ui_port_set_screen_off(main/ui_port_display.c)。
 *    控制台的 `key sim ...` 发的是同一个事件, 所以没有手指也能把这一层在板上跑一遍。
 *
 * (2026-11-29 架构重构批次 F: 由 main/flow.c 与 main/keys.c 合并 —— 两个都只是"订阅事件 → 做产品决定"。)
 */
#pragma once

#include <stdbool.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 订阅事件、决定初始页面、必要时开配网窗口。在 app_net_start() 与 ui_port_init() 之后、显示初始化之前调用
 * (显示失败时流程照常运行, 只是没地方画) */
esp_err_t shell_start(void);

/* CLI 调试: 强制显示某一页("touch"/"prov"/"net"/"login"/"home"), 或 "auto" 交还给自动流程 */
esp_err_t shell_debug_page(const char *name);

/* 配网窗口现在是不是本模块开着(或正在等它开) */
bool shell_prov_window(void);

#ifdef __cplusplus
}
#endif
