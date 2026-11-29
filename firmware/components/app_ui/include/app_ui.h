/*
 * app_ui.h —— L4 表现层入口(LVGL 9)
 *
 * 依赖规则(DESIGN.md §4.1): 本组件只依赖 ui_model.h 契约与 LVGL,
 * 显示句柄由装配层(main)经启动参数注入 —— 组件不 include 任何
 * L1-L3 固件头。
 *
 * 刷新策略(DESIGN.md §3.3): 全帧双缓冲(2×460×460×2B 落 PSRAM, 不与 QSPI LCD 争带宽):
 * 坐标天然偶对齐(CO5300 硬约束), 无撕裂; esp-cube 在旧核心板(同款屏)实测 45-60fps
 * (40MHz QSPI), 【Pod 上没有重测】。
 *
 * 线程约定: 下面带"锁内"的函数必须在 lvgl_port_lock 持有期间调用(LVGL 任务与本驱动
 * 的刷屏共用 SPI 总线, 见 drv_display_qspi.c 文件头)。
 */
#pragma once

#include <stdbool.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 启动配置(句柄以 void* 传递: 免得 app_ui.h 引入 esp_lcd 头)。
 * LVGL 任务参数(优先级/栈/绑核)由装配层从任务登记表(cube_tasks.h)填入 —— L4 不认识
 * 任务表, 只负责用(DESIGN.md §4.1: L4 只依赖 ui_model.h 契约与 LVGL)。 */
typedef struct {
    void *io_handle;        /* esp_lcd_panel_io_handle_t(QSPI IO) */
    void *panel_handle;     /* esp_lcd_panel_handle_t(面板) */
    int h_res;
    int v_res;
    int lvgl_priority;      /* LVGL 任务优先级 */
    int lvgl_stack;         /* LVGL 任务栈(字节) */
    int lvgl_core;          /* LVGL 任务绑核(-1 = 不绑) */
} app_ui_boot_cfg_t;

/* 初始化 LVGL 运行环境 + 绑定显示 + 构建页面(在 drv_display_init 成功后) */
esp_err_t app_ui_start(const app_ui_boot_cfg_t *cfg);

/* ---- 触摸坐标上报(锁内): 由设备的触摸轮询每拍调用。
 * esp-pod 的 LVGL 输入设备由装配层创建(main/ui_port_touch.c), 页面要跟随手指,
 * 所以把坐标同时喂给页面层。pressed=false 时 x/y 被忽略。 ---- */
void app_ui_touch(bool pressed, int x, int y);

/* 按数据模型刷新页面上的动态内容(锁内; 页面自己也有 1s 定时器轮询) */
void app_ui_refresh(void);

#ifdef __cplusplus
}
#endif
