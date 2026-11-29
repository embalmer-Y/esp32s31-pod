/*
 * ui_pages_internal.h —— 页面管理器与各页面的内部接口(只在 app_ui/ui/ 内使用)
 *
 * 一个页面 = 一组操作: create 建控件, refresh 读数据模型更新显示, touch 收触摸(可选)。
 * 管理器(ui_pages.c)开机时把所有页面都建好(只隐藏不销毁 —— 反复建/销毁控件在内部 RAM
 * 紧张的板子上是没必要的抖动), 在 LVGL 定时器里轮询 ui_model().page 切换显示。
 *
 * 性能约定(重要): 本屏是全帧刷新 —— 任何一次 invalidate 都是整屏重画 + 423KB 走 QSPI。
 * 所以 refresh() 必须自己做变更检测: 值没变就不要调 lv_label_set_text 之类的接口。
 * 所有函数在 LVGL 任务里、持 LVGL 锁时被调用。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void (*create)(lv_obj_t *root, int w, int h);
    void (*refresh)(void);
    void (*touch)(bool pressed, int x, int y);    /* 可为 NULL */
} ui_page_ops_t;

/* 页面(app_ui 的 ui_page_*.c); 顺序与 ui_page_t 一致 */
extern const ui_page_ops_t ui_page_touch_test;
extern const ui_page_ops_t ui_page_prov;
extern const ui_page_ops_t ui_page_net;
extern const ui_page_ops_t ui_page_login;
extern const ui_page_ops_t ui_page_home;        /* M3: 主页 */

/* ---- 共用的小工具(ui_pages.c) ---- */

/* DESIGN.md §3.1 的取色 */
#define UI_C_BG       0x121212
#define UI_C_CARD     0x1E1E1E
#define UI_C_LINE     0x2A2A2A
#define UI_C_PRIMARY  0xEC4141
#define UI_C_TEXT     0xF2F2F2
#define UI_C_TEXT2    0xA7A7A7
#define UI_C_TEXT3    0x5A5A5A

/* 纯展示对象: 不参与点击与滚动 */
void ui_util_set_inert(lv_obj_t *o);
/* 在 parent 里建一行文字(不可点), 颜色 color; 位置由调用方 align */
lv_obj_t *ui_util_label(lv_obj_t *parent, uint32_t color, const char *text);
/* 文本变了才 set_text(变更检测): 用 cache(页面自己的 static char[cap]) 记上次的值 */
bool ui_util_set_text_if_changed(lv_obj_t *label, char *cache, size_t cap, const char *text);
/* 颜色变了才设 */
void ui_util_set_text_color_if_changed(lv_obj_t *label, uint32_t *cache, uint32_t color);
/* 显隐变了才动(变更检测) */
void ui_util_set_hidden_if_changed(lv_obj_t *o, bool *cache, bool hidden);

/* 画二维码: 见 ui_qr_draw.h(纯 C, 不依赖 LVGL, 单独成文件便于宿主测试) */
#include "ui_qr_draw.h"
/* 播放器小图标(同样是纯像素) */
#include "ui_icons.h"
/* 文本小工具(昵称按字符截断、时长格式化; 纯 C, 宿主可测) */
#include "ui_text.h"
/* 胶囊按钮(DESIGN.md §3.1: 网易云红底、圆角 = 胶囊、白字)。clicked 在 LVGL 任务里被调 */
lv_obj_t *ui_util_button(lv_obj_t *parent, const char *text, int32_t w, int32_t h,
                         lv_event_cb_t clicked, void *user_data);

/* ---- 限时提示(DESIGN.md §3.3): 全机同一时刻只有一条, 显示 2 秒后消失; 后到的顶掉先到的、重新计时 ----
 * 两种内容共用同一个胶囊(挂在屏幕对象下、不属于任何页面: 哪个页面在前台都看得到, 切页带不走):
 * 一句文字(播放器的提示: "已跳过"…)/ 音量(按音量键)。文字没变、或音量提示还亮着时只是重新计时, 不重画。
 * 空串 = 收起 */
void ui_hint_text(const char *text);
void ui_hint_volume(int percent);
/* 管消失; 管理器每拍调一次(页面不用管) */
void ui_hint_poll(void);

#ifdef __cplusplus
}
#endif
