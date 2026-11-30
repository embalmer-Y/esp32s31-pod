/*
 * ui_pages_internal.h —— 页面管理器与各页面的内部接口(只在 app_ui/ui/ 内使用)
 *
 * 一个系统页 = 一组操作: create 建控件, refresh 读数据模型更新显示, touch 收触摸(可选)。
 * 登录后(ui_model()->page == UI_PAGE_HOME)由页面管理器在内部维护三级业务导航栈:
 *   UI_SUB_HOME(推荐页) → UI_SUB_LIST(播放列表页, 三源共用模板) → UI_SUB_PLAYER(单曲播放页)。
 * 所有页面开机一次性建好(只隐藏不销毁, 避免内部 RAM 碎片抖动)。
 *
 * 性能约定(重要): 本屏是全帧刷新 —— 任何一次 invalidate 都是整屏重画 + 423KB 走 QSPI。
 * 所以 refresh() 必须自己做变更检测: 值没变就不要调 lv_label_set_text 之类的接口。
 * 所有函数在 LVGL 任务里、持 LVGL 锁时被调用。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "lvgl.h"
#include "ui_model.h"

/* 纯 C 工具(不依赖 LVGL, 宿主可测) */
#include "ui_qr_draw.h"
#include "ui_icons.h"
#include "ui_text.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void (*create)(lv_obj_t *root, int w, int h);
    void (*refresh)(void);
    void (*touch)(bool pressed, int x, int y);    /* 可为 NULL */
} ui_page_ops_t;

/* 系统级页面(顺序与 ui_page_t 一致; 配网/联网/登录/触摸测试本轮保持原样) */
extern const ui_page_ops_t ui_page_touch_test;
extern const ui_page_ops_t ui_page_prov;
extern const ui_page_ops_t ui_page_net;
extern const ui_page_ops_t ui_page_login;

/* ---- 登录后业务三级子导航(挂载在 UI_PAGE_HOME 下) ---- */
typedef enum {
    UI_SUB_HOME = 0,     /* 主页: 推荐页(每日推荐 / 热门歌曲 / 我喜欢的音乐) */
    UI_SUB_LIST,         /* 播放列表页(三源共用同一模板) */
    UI_SUB_PLAYER,       /* 单曲播放页(滚动歌词 / 播放动画) */
    UI_SUB_COUNT,
} ui_sub_page_t;

typedef struct {
    void (*create)(lv_obj_t *root, int w, int h);
    void (*refresh)(void);
    void (*on_enter)(void);    /* 切入前台时调用(可为 NULL) */
    void (*on_leave)(void);    /* 离开前台或切离 HOME 时调用(可为 NULL) */
} ui_sub_ops_t;

extern const ui_sub_ops_t ui_sub_home;
extern const ui_sub_ops_t ui_sub_list;
extern const ui_sub_ops_t ui_sub_player;

/* 子导航控制(在 LVGL 任务里调用) */
void          ui_nav_open_list(ui_source_t src);
void          ui_nav_open_player(void);
void          ui_nav_back(void);
ui_source_t   ui_nav_source(void);
ui_sub_page_t ui_nav_current(void);
/* 当前/刚结束的触摸已锁定横向返回手势时返回 true, 按钮/列表行点击回调首行应直接忽略 */
bool          ui_nav_suppress_click(void);
/* 歌单源的短标题("每日推荐" / "热门歌曲" / "我喜欢的音乐") */
const char   *ui_source_title(ui_source_t src);

/* ---- 设计稿 §9 待确认项的默认配置(每项收口为一处常量, 后续可一行切换) ---- */
#define UI_CFG_HOT_TITLE          "热门歌曲"  /* 用户 2026-11-30 定: 平台的热门歌曲 */
/* Q2: 返回滑动方向 UI_BACK_SWIPE_DIR 与边缘开关 UI_BACK_EDGE_ONLY 见 ui_gesture.h */
#define UI_CFG_HOME_MINI_BAR      0           /* Q3: 0=主页无底部播放条(默认极简) */
#define UI_CFG_PLAYER_PROGRESS    0           /* Q4: 0=单曲页无进度条/封面(默认极简) */
#define UI_CFG_LYRIC_NONE_ANIM    1           /* Q5: 1=无歌词自动切动画模式(默认); 0=停在歌词模式 */
#define UI_CFG_LIST_TITLE_TOP     1           /* Q7: 1=列表底栏歌名在上三键在下(默认); 0=三键在上 */
/* Q8: 极简配色见下方 UI_MC_*; 系统页(配网/登录/联网)保持 UI_C_* 不变 */
/* Q9: 动画候选 UI_ANIM_STYLE 与帧率 UI_ANIM_FPS 见 ui_anim_math.h */

/* ---- 现有系统页取色(DESIGN.md §3.1; 配网 / 联网 / 登录 / 触摸页继续使用, 本轮不改) ---- */
#define UI_C_BG       0x121212
#define UI_C_CARD     0x1E1E1E
#define UI_C_LINE     0x2A2A2A
#define UI_C_PRIMARY  0xEC4141
#define UI_C_TEXT     0xF2F2F2
#define UI_C_TEXT2    0xA7A7A7
#define UI_C_TEXT3    0x5A5A5A

/* ---- 新极简业务页取色(Minimalist OLED Dark, 设计稿 §3.1) ---- */
#define UI_MC_BG        0x0A0A0A    /* 近纯黑底, 与圆屏物理黑边融合 */
#define UI_MC_CARD      0x161616    /* 卡片底色(无边框) */
#define UI_MC_BADGE     0x222222    /* 主页卡片徽章底(推荐 / 热门) */
#define UI_MC_HEART_BG  0x2A1515    /* 主页红心徽章暗红底 */
#define UI_MC_PRESS     0x242424    /* 卡片 / 圆形按钮按压反馈 */
#define UI_MC_ROW_PRESS 0x1E1E1E    /* 列表行 / 底栏歌名热区按压反馈 */
#define UI_MC_LINE      0x1D1D1D    /* 1px 发丝分隔线 */
#define UI_MC_BAR_LINE  0x1F1F1F    /* 底栏发丝分隔线 */
#define UI_MC_ROW_SEP   0x1C1C1C    /* 列表行间发丝分隔线 */
#define UI_MC_PRIMARY   0xEC4141    /* 品牌点缀红(若要纯黑白灰, 仅改此处为 0xE5E5E5 即可) */
#define UI_MC_PRIMARY_P 0xC83232    /* 主红按钮按压态 */
#define UI_MC_WHITE     0xFFFFFF    /* 当前高亮歌词 / 红按钮白图标 */
#define UI_MC_TEXT      0xF5F5F5    /* L1 主文字 */
#define UI_MC_ICON      0xE5E5E5    /* 按钮 / 徽章主图标 */
#define UI_MC_TEXT2     0x8A8A8A    /* L2 次文字(歌手 / 副文案) */
#define UI_MC_PAUSED    0x7A7A7A    /* 暂停态音柱 */
#define UI_MC_LYR_ADJ   0x6E6E6E    /* 相邻歌词(cur±1) */
#define UI_MC_NUM       0x666666    /* 列表序号 / 时长 / 底栏箭头 */
#define UI_MC_CHEVRON   0x4E4E4E    /* 主页卡片右箭头 */
#define UI_MC_TEXT3     0x4A4A4A    /* L3 不可播 / 空闲文案 */
#define UI_MC_DOT_OFF   0x3A3A3A    /* 单曲页未选中模式点 */
#define UI_MC_TEXT4     0x333333    /* L4 远端歌词(cur±2) */

/* ---- 共用的小工具(ui_pages.c) ---- */

/* 纯展示对象: 不参与点击与滚动 */
void ui_util_set_inert(lv_obj_t *o);
/* 透明无边框无阴影无内边距无圆角 */
void ui_util_plain_obj(lv_obj_t *o);
/* 在 parent 里建一行文字(不可点), 颜色 color; 位置由调用方设置 */
lv_obj_t *ui_util_label(lv_obj_t *parent, uint32_t color, const char *text);
/* 文本变了才 set_text(变更检测): 用 cache(页面自己的 static char[cap]) 记上次的值 */
bool ui_util_set_text_if_changed(lv_obj_t *label, char *cache, size_t cap, const char *text);
/* 颜色变了才设 */
void ui_util_set_text_color_if_changed(lv_obj_t *label, uint32_t *cache, uint32_t color);
/* 显隐变了才动(变更检测) */
void ui_util_set_hidden_if_changed(lv_obj_t *o, bool *cache, bool hidden);
/* 胶囊按钮(登录页在用) */
lv_obj_t *ui_util_button(lv_obj_t *parent, const char *text, int32_t w, int32_t h,
                         lv_event_cb_t clicked, void *user_data);

/* 画布图标小工具(像素缓冲 lv_malloc 落 PSRAM, 存在 user_data 里) */
uint16_t  ui_util_rgb565(uint32_t hex);
lv_obj_t *ui_util_icon_create(lv_obj_t *parent, int px, int x, int y,
                              ui_icon_t icon, uint32_t fg, uint32_t bg);
void      ui_util_icon_redraw(lv_obj_t *canvas, int px,
                              ui_icon_t icon, uint32_t fg, uint32_t bg);

/* ---- 限时提示(全机同一时刻只有一条, 显示 2 秒后消失; 后到的顶掉先到的、重新计时) ----
 * 文字提示是横向胶囊(列表底栏上方); 音量提示是贴右缘的竖条(用户 2026-11-30 定"换到右侧") */
void ui_hint_text(const char *text);
void ui_hint_volume(int percent);
void ui_hint_poll(void);

#ifdef __cplusplus
}
#endif
