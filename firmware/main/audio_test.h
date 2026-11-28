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

#ifdef __cplusplus
}
#endif
