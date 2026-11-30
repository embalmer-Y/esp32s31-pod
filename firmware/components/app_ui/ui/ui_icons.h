/*
 * ui_icons.h —— 播放器的小图标(纯像素, 不靠字体; 纯 C, 宿主可测)
 *
 * 迷你播放条上的播放 / 暂停 / 下一首, 以及"正在播放"的三根音柱, 直接画到 RGB565 缓冲上,
 * 页面再放进 LVGL 画布。字库里没有合适的暂停、下一首字形(Noto Sans CJK 里那几个码位是空框),
 * 所以不靠字体。
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UI_ICON_PLAY = 0,       /* 实心三角 */
    UI_ICON_PAUSE,          /* 两根竖条 */
    UI_ICON_NEXT,           /* 小三角 + 右竖条 */
    UI_ICON_BARS,           /* 三根高矮不一的竖条(正在播放) */
    UI_ICON_PREV,           /* 左竖条 + 左指小三角(NEXT 水平镜像) */
    UI_ICON_HEART,          /* 极简实心心形(我喜欢的音乐) */
    UI_ICON_CALENDAR,       /* 圆角方框 + 顶双耳 + 中心圆点(每日推荐) */
    UI_ICON_TREND,          /* 三根递增竖条(热门歌曲) */
    UI_ICON_CHEVRON_R,      /* 右折箭头 ›(卡片与底栏入口) */
} ui_icon_t;

/* 把图标画进 buf(RGB565, size×size, 行优先)。图标用前景色 fg, 其余是背景色 bg。
 * 边缘做 4 倍超采样, 小尺寸下不毛糙 */
void ui_icon_draw(uint16_t *buf, int size, ui_icon_t icon, uint16_t fg, uint16_t bg);

#ifdef __cplusplus
}
#endif
