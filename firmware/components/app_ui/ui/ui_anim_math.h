/*
 * ui_anim_math.h —— 单曲页播放动画的纯整数数学计算(纯 C, 不依赖 LVGL 与 libm, 宿主可测)
 *
 * 依据 docs/界面设计方案-v1.md §5 与 docs/UI交接说明.md §5.2:
 *   - 全帧刷新实测 19~28 fps, 选定 UI_ANIM_FPS = 12 (83ms/帧);
 *   - 默认实现候选 A(极简律动音柱): 7 根细圆角胶囊竖条(宽 10px, 间距 14px, 高 16~112px),
 *     用 64 点整数正弦表双频叠加生成平滑律动; 未来后端若提供 audio_level(1..100) 可直接调制振幅;
 *   - 退路: UI_ANIM_FPS 设为 0 时走静态音柱高度, 0 次定时刷屏。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 可配置常量(对应设计稿 §9 问题 9 与 交接说明 §5.2) ---- */
#define UI_ANIM_STYLE_BARS    0     /* 候选 A: 极简律动音柱(默认) */
#define UI_ANIM_STYLE_VINYL   1     /* 候选 B: 极简黑胶光环(预留) */
#define UI_ANIM_STYLE_RIPPLE  2     /* 候选 C: 同心呼吸涟漪(预留) */
#define UI_ANIM_STYLE         UI_ANIM_STYLE_BARS

/* 动画目标帧率(fps); 0 = 退路静态模式(不启定时器) */
#define UI_ANIM_FPS           12
#define UI_ANIM_PERIOD_MS     ((UI_ANIM_FPS) > 0 ? (1000 / (UI_ANIM_FPS)) : 0)

/* ---- 候选 A(律动音柱)几何参数: 总宽 7*10 + 6*14 = 154px, 最大高 112px ---- */
#define UI_ANIM_BAR_COUNT     7
#define UI_ANIM_BAR_W         10
#define UI_ANIM_BAR_GAP       14
#define UI_ANIM_BAR_MIN_H     16
#define UI_ANIM_BAR_MAX_H     112

/* 计算第 frame 帧 7 根音柱的高度(px, 偶数对齐便于垂直居中):
 *   - playing == false: 全部返回 UI_ANIM_BAR_MIN_H(暂停态静止矮条);
 *   - audio_level == 0: 后端未提供实时音量包络, 走全幅伪律动;
 *   - audio_level in [1..100]: 按包络线性调制振幅(30%..100%) */
void ui_anim_bars_compute(uint32_t frame, bool playing, uint8_t audio_level,
                          uint16_t out_h[UI_ANIM_BAR_COUNT]);

/* 返回退路静态模式(UI_ANIM_FPS == 0)下第 idx 根音柱的静态美观高度 */
uint16_t ui_anim_bars_static_h(int idx);

/* 暂停/切态时将当前高度平滑收敛到目标高度(每帧每根最多变动 max_step px);
 * 返回 true 表示仍有高度在变化, false 表示已完全收敛 */
bool ui_anim_bars_approach(uint16_t cur_h[UI_ANIM_BAR_COUNT],
                           const uint16_t target_h[UI_ANIM_BAR_COUNT],
                           uint16_t max_step);

#ifdef __cplusplus
}
#endif
