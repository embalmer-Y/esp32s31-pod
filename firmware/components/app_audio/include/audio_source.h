/*
 * audio_source.h —— 音源抽象接口
 *
 * 模型(拉取式, 沿袭 esp-cube):
 *   生产者任务(网络流/提示音)通过 audio_mixer_source_write() 把 PCM 推进音源专属
 *   环形缓冲; 混音器每 10ms 从各源【拉取】一帧。
 *   好处: 混音节拍单一(I2S DMA), 源速率差异由环形缓冲吸收。
 *
 * 采样率契约(DESIGN.md §5.4): 源在【推入前】自行转换到混音主时钟 48k
 * (MP3 44.1k → 48k 由播放器用 cube_resampler 转换后推入)。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 音源类别(esp-pod 只有两类; 都不被压低 —— 没有 AI 说话) */
typedef enum {
    AUDIO_SRC_NET = 0,     /* 网易云音乐流(播放器推入) */
    AUDIO_SRC_TONE,        /* 提示音 / 测试音 */
} audio_src_type_t;

/* 音源句柄(实现在 audio_mixer.c, 对上层不透明) */
typedef struct audio_source *audio_source_handle_t;

#ifdef __cplusplus
}
#endif
