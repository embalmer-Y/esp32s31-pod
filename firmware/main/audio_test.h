/*
 * audio_test.h —— 耳机出声测试(装配层, main/audio_test.c; CLI `tone` 调用)
 */
#pragma once

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 经完整播放链路(混音器 → I2S → CS43131 → 耳机)播放一段正弦波。
 * 同步阻塞, 返回时尾音已送出。hz 20~8000 / ms 50~10000 / vol 0~100, 越界钳位 */
esp_err_t audio_test_tone(int hz, int ms, int vol);
/* 同上, 另外放到第 fade_at_ms 毫秒时让混音器把这个音源淡出 fade_ms 毫秒后停掉(2026-11-29 加: 不联网就能核对
 * "让声音停下来"的淡出 —— audio_mixer_source_fade_out; 用 tools/player_check.py tone + audio_gain_check.py switch)。
 * fade_at_ms < 0 = 不淡出(同 audio_test_tone) */
esp_err_t audio_test_tone_fade(int hz, int ms, int vol, int fade_at_ms, int fade_ms);

#ifdef __cplusplus
}
#endif
