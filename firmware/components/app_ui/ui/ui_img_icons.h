/*
 * ui_img_icons.h —— 界面用的现成图标(自生成, 勿手改; 再生成: tools/gen_icons.py)
 *
 * 图标统一取自现成图标库(声明见 docs/vendor-licenses.md): 线宽(镂空)的用 Lucide 1.84.0(ISC), 实心的用 Phosphor Icons 2.1.2(MIT)。
 * 要新图标不要手画: 按 tools/gen_icons.py 头部的说明, 把字形并进 tools/icons/ 下的子集字体再重新生成。
 *
 * 每个图标是一张 A8 图(只有透明度), 用 ui_util_img_create() 创建、用颜色参数着色;
 * 位图是整个 em 框, 要按 em 框居中放置。
 */
#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 底栏: 上一首: skip-back, 线宽版, em 48×48 */
extern const lv_image_dsc_t ui_img_skip_back;

/* 底栏: 下一首: skip-forward, 线宽版, em 48×48 */
extern const lv_image_dsc_t ui_img_skip_forward;

/* 底栏: 播放(红色圆里): play, 线宽版, em 40×40 */
extern const lv_image_dsc_t ui_img_play;

/* 底栏: 暂停(红色圆里): pause, 线宽版, em 40×40 */
extern const lv_image_dsc_t ui_img_pause;

/* 主页三张卡右上角的箭头: chevron-right, 线宽版, em 28×28 */
extern const lv_image_dsc_t ui_img_chevron_right;

/* 主页: 我喜欢的音乐: heart, 实心, em 40×40 */
extern const lv_image_dsc_t ui_img_heart;

/* 主页: 热门歌曲: chart-bar, 实心, em 40×40 */
extern const lv_image_dsc_t ui_img_chart;

/* 主页: 日期无效时的替代图标: calendar-blank, 实心, em 48×48 */
extern const lv_image_dsc_t ui_img_calendar;

#ifdef __cplusplus
}
#endif
