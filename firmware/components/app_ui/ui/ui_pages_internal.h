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

/* ---- 460×460 方屏通用布局常量(整块 460×460 方形均可显示, 第五轮纠正前提) ---- */
#define UI_SCREEN_W          460
#define UI_SCREEN_H          460
#define UI_SCREEN_CX         (UI_SCREEN_W / 2)   /* 230 */
#define UI_SCREEN_CY         (UI_SCREEN_H / 2)   /* 230 */
#define UI_PAGE_MARGIN       12                  /* 页面四边外边距 */
#define UI_CONTENT_X         UI_PAGE_MARGIN      /* 12: 通栏内容左起点 */
#define UI_CONTENT_W         (UI_SCREEN_W - 2 * UI_PAGE_MARGIN) /* 436: 通栏内容宽 */
#define UI_TEXT_MARGIN       16                  /* 通栏文字 / 图标距屏边最小安全距 */
#define UI_TEXT_FULL_W       (UI_SCREEN_W - 2 * UI_TEXT_MARGIN) /* 428: 通栏文字宽 */

/* ---- 设计稿 §9 可配置常量(每项收口为一处常量, 后续可一行切换) ---- */
#define UI_CFG_HOT_TITLE          "热门歌曲"  /* 用户 2026-11-30 定: 平台的热门歌曲 */
/* Q2: 返回滑动方向 UI_BACK_SWIPE_DIR 与边缘开关 UI_BACK_EDGE_ONLY 见 ui_gesture.h */
#define UI_CFG_HOME_MINI_BAR      0           /* Q3: 0=主页无底部播放条(默认极简) */
#define UI_CFG_PLAYER_PROGRESS    0           /* Q4: 0=单曲页无进度条/封面(默认极简) */
#define UI_CFG_LYRIC_NONE_ANIM    1           /* Q5: 1=无歌词自动切动画模式(默认); 0=停在歌词模式 */
/* Q7(列表底栏的排布): 用户 2026-11-30 定 —— 列表页底部只留三键, 不要歌名条(原胶囊"非常突兀"); 进单曲页改为点正在播放的那一行 */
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

/* ---- 业务页取色(Minimalist OLED Dark + 层次渐变 + 品牌红强调, 第五轮方屏重排) ---- */
#define UI_MC_BG             0x0A0A0A    /* 近纯黑底, AMOLED 深黑省电且拉开卡片明度差 */
#define UI_MC_CARD           0x222228    /* 副卡 / 面板亮端(与近纯黑底明显拉开明度差) */
#define UI_MC_CARD_BOT       0x16161C    /* 副卡渐变暗端 */
#define UI_MC_CARD_BDR       0x363640    /* 副卡 1px 描边 */
#define UI_MC_HERO_TOP       0x9E2024    /* 每日推荐主卡深红渐变亮端 */
#define UI_MC_HERO_BOT       0x4A0F14    /* 每日推荐主卡深红渐变暗端 */
#define UI_MC_HERO_MID       0x74181C    /* 主卡中段色(用于画布图标底色融合) */
#define UI_MC_HERO_BDR       0xD4444A    /* 主卡描边 */
#define UI_MC_HERO_PRESS     0xB6282E    /* 主卡按压态 */
#define UI_MC_DATE_BG        0x2E090E    /* 日期块深酒红底 */
#define UI_MC_DATE_BDR       0x8A2830    /* 日期块描边 */
#define UI_MC_HEART_TOP      0x2A171B    /* 我喜欢的音乐副卡暗红渐变亮端 */
#define UI_MC_HEART_BOT      0x1A1014    /* 我喜欢的音乐副卡暗红渐变暗端 */
#define UI_MC_HEART_BDR      0x4E242A    /* 我喜欢的音乐副卡描边 */
#define UI_MC_BADGE          0x2E2E38    /* 副卡图标圆底(热门歌曲) */
#define UI_MC_HEART_BG       0x44161C    /* 红心徽章暗红圆底 */
/* 第五轮方屏 1+2 网格主页取色(品牌红一色系 + 深冷灰, 外框与渐变色通道均 < 200) */
#define UI_MC_HOME_HOT_TOP   0x2E2E3A    /* 热门歌曲卡顶部亮端 */
#define UI_MC_HOME_HOT_BOT   0x1B1B24    /* 热门歌曲卡底部暗端 */
#define UI_MC_HOME_HOT_EDGE  0x424252    /* 热门歌曲卡 1px 描边 */
#define UI_MC_HOME_HOT_PRESS 0x3A3A4A    /* 热门歌曲卡按压态亮端 */
#define UI_MC_HOME_HOT_PBOT  0x242430    /* 热门歌曲卡按压态暗端 */
#define UI_MC_HOME_HOT_BDG   0x383848    /* 热门歌曲 60×60 圆形徽章底 */
#define UI_MC_HOME_HOT_BDGB  0x4E4E60    /* 热门歌曲徽章 1px 描边 */
#define UI_MC_HOME_HOT_SUB   0xA8A8B4    /* 热门歌曲副文案浅冷灰 */
#define UI_MC_HOME_HERO_TOP  0xAA2228    /* 顶部主卡(每日推荐)顶部亮红 */
#define UI_MC_HOME_HERO_BOT  0x521016    /* 顶部主卡底部深红 */
#define UI_MC_HOME_HERO_BDR  0xB83238    /* 顶部主卡 1px 描边(最大通道 184 < 200) */
#define UI_MC_HOME_HERO_SEP  0xE25056    /* 顶部主卡内部 1px 发丝分隔线 */
#define UI_MC_HOME_HERO_PTOP 0xC22D34    /* 顶部主卡按压态亮端 */
#define UI_MC_HOME_HERO_PBOT 0x6A161E    /* 顶部主卡按压态暗端 */
#define UI_MC_HOME_LIKED_TOP 0x361A20    /* 我喜欢的音乐卡顶部暗红 */
#define UI_MC_HOME_LIKED_BOT 0x1E0F14    /* 我喜欢的音乐卡底部深暗红 */
#define UI_MC_HOME_LIKED_EDG 0x5E2B33    /* 我喜欢的音乐卡 1px 描边 */
#define UI_MC_HOME_LIKED_PRS 0x4A242C    /* 我喜欢的音乐卡按压态亮端 */
#define UI_MC_HOME_LIKED_PBT 0x2A151B    /* 我喜欢的音乐卡按压态暗端 */
#define UI_MC_HOME_LIKED_BDG 0x4A1820    /* 我喜欢的音乐 60×60 红心徽章底 */
#define UI_MC_HOME_LIKED_BGB 0x702832    /* 我喜欢的音乐红心徽章 1px 描边 */
#define UI_MC_HOME_LIKED_SUB 0xC2A2A8    /* 我喜欢的音乐副文案暖灰粉 */
#define UI_MC_PRESS          0x30303A    /* 卡片 / 圆形按钮按压反馈 */
#define UI_MC_ROW_PRESS      0x24242C    /* 列表行 / 底栏热区按压反馈 */
#define UI_MC_ROW_CUR_BG     0x2B1417    /* 列表页正在播放行底色 */
#define UI_MC_ROW_CUR_BDR    0x66242A    /* 列表页正在播放行描边 */
#define UI_MC_LYR_CUR_BG     0x241215    /* 单曲页当前歌词高亮条底色 */
#define UI_MC_LYR_CUR_BDR    0x64242A    /* 单曲页当前歌词高亮条描边 */
#define UI_MC_LINE           0x24242C    /* 1px 发丝分隔线 */
#define UI_MC_ROW_SEP        0x1E1E24    /* 列表行间发丝分隔线 */
#define UI_MC_PRIMARY        0xEC4141    /* 品牌点缀红(全屏彩色仅此一系 + 灰度) */
#define UI_MC_PRIMARY_P      0xC83232    /* 主红按钮按压态 */
#define UI_MC_ROSE_HI        0xFFDCE0    /* 主卡浅粉白副文字 */
#define UI_MC_ROSE_LO        0xD89EA4    /* 主卡次级预告文字 */
#define UI_MC_WHITE          0xFFFFFF    /* 当前高亮歌词 / 主卡标题 / 白图标 */
#define UI_MC_TEXT           0xF5F5F5    /* L1 主文字 */
#define UI_MC_ICON           0xEAEAF0    /* 按钮 / 徽章主图标 */
#define UI_MC_TEXT2          0x9898A2    /* L2 次文字(歌手 / 副文案) */
#define UI_MC_PAUSED         0x868690    /* 暂停态音柱 */
#define UI_MC_LYR_ADJ1       0x90909A    /* 邻近歌词(cur±1) */
#define UI_MC_LYR_ADJ2       0x5E5E68    /* 较远歌词(cur±2) */
#define UI_MC_LYR_ADJ3       0x3A3A42    /* 最远歌词(cur±3) */
#define UI_MC_NUM            0x72727C    /* 列表序号 / 时长 */
#define UI_MC_CHEVRON        0x7A7A84    /* 卡片右箭头 */
#define UI_MC_TEXT3          0x52525C    /* L3 不可播 / 空闲文案 */
#define UI_MC_DOT_OFF        0x3E3E48    /* 单曲页未选中模式点 */
#define UI_MC_TEXT4          0x3A3A42    /* L4 远端弱文字 */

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

/* 画布图标小工具(像素缓冲 lv_malloc 落 PSRAM, 存在 user_data 里)。现在只剩"正在播放"的音柱还在用它 ——
 * 其余图标一律是现成位图(下面 ui_util_img_*) */
uint16_t  ui_util_rgb565(uint32_t hex);
lv_obj_t *ui_util_icon_create(lv_obj_t *parent, int px, int x, int y,
                              ui_icon_t icon, uint32_t fg, uint32_t bg);
void      ui_util_icon_redraw(lv_obj_t *canvas, int px,
                              ui_icon_t icon, uint32_t fg, uint32_t bg);
/* 现成图标(Lucide / Phosphor, 见 ui_img_icons.h): 只有透明度的位图, 颜色由 color 指定, 随时可换。
 * 位图是整个 em 框, (x, y) 是 em 框左上角; 要居中就自己 lv_obj_center */
lv_obj_t *ui_util_img_create(lv_obj_t *parent, const lv_image_dsc_t *src, uint32_t color, int x, int y);
void      ui_util_img_set_color(lv_obj_t *img, uint32_t color);
void      ui_util_img_set_src(lv_obj_t *img, const lv_image_dsc_t *src);
/* 大号数字画布小工具(像素缓冲 lv_malloc 落 PSRAM, 存在 user_data 里) */
lv_obj_t *ui_util_digits_create(lv_obj_t *parent, int w, int h, int x, int y,
                                int value, uint32_t fg, uint32_t bg_top, uint32_t bg_bot);
void      ui_util_digits_redraw(lv_obj_t *canvas, int w, int h,
                                int value, uint32_t fg, uint32_t bg_top, uint32_t bg_bot);

/* ---- 限时提示(全机同一时刻只有一条, 显示 2 秒后消失; 后到的顶掉先到的、重新计时) ----
 * 文字提示是横向胶囊(列表底栏上方); 音量提示是右上角的横向小条(用户 2026-11-30 先定"换到右侧", 看真机照片后又嫌竖条太细、位置突兀) */
void ui_hint_text(const char *text);
void ui_hint_volume(int percent);
void ui_hint_poll(void);

#ifdef __cplusplus
}
#endif
