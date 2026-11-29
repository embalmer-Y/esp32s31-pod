/*
 * audio_test.c —— 耳机出声测试(CLI `tone`; M0 验证"耳机里有测试音")
 *
 * 走的是与正式播放【完全相同】的链路: 音源环形缓冲 → 混音器(10ms 节拍, master 音量曲线)
 * → drv_audio(I2S1 32bit 时隙, 含 DAC 空闲下电/唤醒状态机) → CS43131 → 耳机。
 * 所以它能验证整条链路, 而不只是 DAC。
 *
 * 分段定位(耳机不响时, 按由近及远):
 *   1. `dac`      读 DAC 寄存器: 耳放/串行接口是否上电、PCM 是否解除静音;
 *   2. 日志       有没有 "DAC wake" —— 没有 = 信号没到 drv_audio(混音/音源侧问题);
 *   3. Kconfig    ESP_POD_DAC_IDLE_PD_MS=0 关掉空闲下电重编重烧 —— 还不响 = 与下电
 *                 状态机无关, 查 I2S 数据线/耳机/硬件。
 *
 * 信号: 正弦, 振幅 0.1 满幅(-20dBFS), 首尾各 20ms 淡入淡出(防咔哒)。
 * 默认 440Hz / 2 秒 / 音量 30%(这条链路的实际响度没人听过, 第一次用小音量)。
 */
#include <math.h>
#include <string.h>

#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "cube_util.h"
#include "audio_mixer.h"
#include "audio_test.h"

static const char *TAG = "tone";

#define TONE_FRAME_FRAMES   (CONFIG_ESP_POD_MIXER_RATE / 100)   /* 10ms */
#define TONE_AMP            3277                                /* 0.1 满幅 */
#define TONE_RAMP_FRAMES    2                                   /* 20ms 淡入/淡出 */
#define TONE_BUF_MS         200
#define TONE_PREFILL_MS     60

static audio_source_handle_t s_tone;

/* 10ms 一帧的正弦, 交错立体声; phase 为 32 位相位累加器, step = hz·2^32/fs */
static void fill_frame(int16_t *pcm, int frames, uint32_t *phase, uint32_t step,
                       int32_t gain_q15)
{
    const float k = 6.28318530718f / 4294967296.0f;
    for (int i = 0; i < frames; i++) {
        int32_t s = (int32_t)(sinf(*phase * k) * TONE_AMP);
        *phase += step;
        s = (s * gain_q15) >> 15;
        pcm[2 * i] = (int16_t)s;
        pcm[2 * i + 1] = (int16_t)s;
    }
}

esp_err_t audio_test_tone(int hz, int ms, int vol)
{
    return audio_test_tone_fade(hz, ms, vol, -1, 0);
}

esp_err_t audio_test_tone_fade(int hz, int ms, int vol, int fade_at_ms, int fade_ms)
{
    if (hz < 20) hz = 20;
    if (hz > 8000) hz = 8000;
    if (ms < 50) ms = 50;
    if (ms > 10000) ms = 10000;        /* 最长 10s: 本命令在 CLI 任务里同步跑 */
    vol = cube_clamp(vol, 0, 100);

    if (s_tone == NULL) {
        audio_source_cfg_t cfg = {
            .name = "tone",
            .type = AUDIO_SRC_TONE,
            .buffer_ms = TONE_BUF_MS,
            .prefill_ms = TONE_PREFILL_MS,
            .blocking = true,
        };
        s_tone = audio_mixer_add_source(&cfg);
        if (s_tone == NULL) {
            ESP_LOGE(TAG, "add_source failed");
            return ESP_ERR_NO_MEM;
        }
    }

    const int saved_vol = audio_mixer_get_master_volume();
    audio_mixer_set_master_volume(vol);
    audio_mixer_set_source_active(s_tone, true);

    const int total_frames = ms / 10;
    /* 淡出: 放到第 fade_at 帧时把音源交给混音器淡出(1 → 0 后自动停), 这里就不再生成了 */
    bool fading = (fade_at_ms >= 0 && fade_at_ms < ms - 50);
    int fade_at = fading ? (fade_at_ms / 10) : total_frames;
    int fade_ms_c = (fade_ms < 10) ? 10 : fade_ms;
    uint32_t step = (uint32_t)(((uint64_t)hz << 32) / (uint64_t)CONFIG_ESP_POD_MIXER_RATE);
    uint32_t phase = 0;
    int16_t pcm[TONE_FRAME_FRAMES * 2];            /* 1920B, 在调用方(CLI 8KB)栈上 */
    int64_t t0 = esp_timer_get_time();

    for (int f = 0; f < total_frames; f++) {
        if (fading && f >= fade_at) {
            audio_mixer_source_fade_out(s_tone, fade_ms_c);
            break;
        }
        int32_t g = 32767;
        if (f < TONE_RAMP_FRAMES) {
            g = 32767 * (f + 1) / (TONE_RAMP_FRAMES + 1);          /* 1/3, 2/3 */
        } else if (!fading && f >= total_frames - TONE_RAMP_FRAMES) {
            g = 32767 * (total_frames - f) / (TONE_RAMP_FRAMES + 1); /* 2/3, 1/3 */
        }
        fill_frame(pcm, TONE_FRAME_FRAMES, &phase, step, g);
        size_t w = audio_mixer_source_write(s_tone, pcm, sizeof(pcm), portMAX_DELAY);
        if (w != sizeof(pcm)) {
            ESP_LOGW(TAG, "write short %u/%u", (unsigned)w, (unsigned)sizeof(pcm));
        }
    }
    /* 等混音器把缓冲里的尾音送出去(最长等 1s), 再多留 3 拍给 I2S DMA */
    int waited = 0;
    while (audio_mixer_source_buffered(s_tone) > 0 && waited < 1000) {
        vTaskDelay(pdMS_TO_TICKS(10));
        waited += 10;
    }
    if (fading) {
        vTaskDelay(pdMS_TO_TICKS(fade_ms_c + 60));      /* 等混音器把淡出走完(它会自己停掉音源) */
        waited = -1;
    } else {
        vTaskDelay(pdMS_TO_TICKS(40));
    }

    audio_mixer_set_source_active(s_tone, false);
    audio_mixer_set_master_volume(saved_vol);
    ESP_LOGI(TAG, "done: %dHz %dms vol=%d%s, wall=%lld ms, drain wait=%d ms", hz, ms, vol,
             fading ? " (faded out)" : "", (long long)((esp_timer_get_time() - t0) / 1000), waited);
    return ESP_OK;
}
