/*
 * ui_bar.h —— 列表页与单曲播放页共用的底部三按键控制栏(上一首 / 播放暂停 / 下一首)
 *
 * 2026-12-01 按用户意见改成极简排布(用户原话: "按键离列表太近""上一首下一首左右的空白区域有些突兀""极简风格"),
 * 同日用户试过之后又调了两处("candidates.png中的镂空简约图标我觉得就挺好的""上一首下一首可以不要太靠边了…留出一点空间"):
 *   - 三键铺满整宽, 不再是挤在中间的一小簇: 上一首 / 下一首的中心各离屏幕边 77px(先定 52, 用户嫌太贴边, 改到三等分的位置);
 *   - 上一首 / 下一首没有圆底, 就是一枚浅色的镂空图标(Lucide 线宽, em 48), 按下才显出一圈很淡的圆(热区 72×72);
 *   - 播放暂停是全栏唯一的彩色: 62×62 的实心品牌红圆, 里面白色的镂空图标(Lucide, em 40);
 *   - 三键的竖直中心统一在 y=408(离屏幕底 52), 离上方内容(列表 / 歌词区)拉开 37px 以上。
 * 图标是现成的位图(ui_img_icons.h), 不再手画。两个页面的底栏坐标 100% 重合。
 */
#pragma once

#include <stdbool.h>
#include "lvgl.h"
#include "ui_model.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UI_BAR_CY           408    /* 三键共同的竖直中心 */
#define UI_BAR_MAIN_SZ      62     /* 播放暂停: 实心红圆 */
#define UI_BAR_SIDE_SZ      72     /* 上一首 / 下一首的圆形热区(平时透明) */
#define UI_BAR_SIDE_CX      77     /* 两侧键的中心离屏幕左右边的距离(≈ 460 / 6: 三键中心等距) */

typedef struct {
    lv_obj_t *btn_prev;
    lv_obj_t *btn_toggle;
    lv_obj_t *btn_next;
    lv_obj_t *ico_toggle;
    bool      c_show_pause;     /* 变更检测: 当前主按钮图标是不是"暂停" */
} ui_bar_t;

/* 在 parent 下创建三按键控制栏(y_offset 默认传 0; 加在三键的 y 上) */
void ui_bar_create(ui_bar_t *bar, lv_obj_t *parent, int y_offset);

/* 按播放器状态刷新播放/暂停图标(有变更检测, 值不变不换) */
void ui_bar_refresh(ui_bar_t *bar, ui_player_state_t state);

#ifdef __cplusplus
}
#endif
