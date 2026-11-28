/*
 * drv_audio.c —— 音频驱动实现: S31 Pod 的 CS43131 DAC(I2S1 发送)
 *
 * 搬自 esp-cube 工作区 drv_audio/drv_audio.c 的【B】段(2026-11-28), 只保留 CS43131 这套
 * (去掉 ES8311/esp_codec_dev 后端与 PDM 麦录音通道)。要点:
 *   - I2S1 仅发送: 标准 I2S 32bit 时隙, 主控供 BCLK/LRCK, 无 MCLK(DAC 用板载
 *     24.576MHz 晶振); int16 混音输出左移 16 位填进时隙(高 24 位有效);
 *   - CS43131 经 I2C1 寄存器驱动(cs43131.c), 耳机直出、无功放 —— drv_audio_pa_set
 *     在本后端的语义是"耳机放行/软斜坡静音";
 *   - DAC 空闲下电: 混音输出连续静音达 BOARD_DAC_IDLE_PD_MS 后, 在混音节拍里
 *     分步(每拍至多一小段 I2C, 不睡眠)按 pop-free 序列关耳机放大器与串行接口;
 *     来信号先上电, 约 2 拍后放行(起始 ~20ms 被静音, 等同淡入)。
 *
 * 验证状态(如实, esp-cube 首板 2026-11-28): 芯片应答(ID 43 13 10)、晶振 7ms 就绪、
 * 下电状态机 3s 后走完; 【实际出声、爆音、空闲唤醒都没有人耳验证过】—— esp-pod M0
 * 用 CLI tone/audio/dac 三个命令验证与分段定位。
 */
#include "drv_audio.h"

#include <stdio.h>
#include <string.h>
#include "esp_check.h"
#include "esp_log.h"
#include "driver/i2s_std.h"
#include "driver/i2c_master.h"
#include "board_pins.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cs43131.h"

static const char *TAG = "drv_audio";

static i2s_chan_handle_t s_tx = NULL;
static drv_audio_cfg_t s_cfg;
static bool s_pa_on = false;
static bool s_ready = false;                           /* 全链路走完才置位 */

#if BOARD_DAC_IDLE_PD_MS > 0
/* DAC 空闲下电状态机(在混音节拍里推进: 每拍至多一小段 I2C, 不睡眠) */
enum { DAC_RUN = 0, DAC_SLEEP_RAMP, DAC_SLEEP_HP_WAIT, DAC_SLEEP, DAC_WAKE_SETTLE };
static uint8_t  s_dac_state;                           /* 上电初值 0 = DAC_RUN */
static uint32_t s_dac_t_ms;                            /* RUN: 连续静音; 其余: 状态内时长 */
#define DAC_SILENCE_THR 4                              /* |样本| ≤ 此值视为静音(无音源时混音器输出精确 0) */
static void dac_idle_track(bool signal, uint32_t block_ms);
static void dac_wake_start(void);
static const char *dac_state_name(uint8_t st)
{
    static const char *const names[] = { "run", "sleep_ramp", "sleep_hp_wait", "sleep", "wake_settle" };
    return st < 5 ? names[st] : "?";
}
#else
static const char *dac_state_name(uint8_t st) { (void)st; return "run"; }
#endif

/* 实时路径(mixer 任务 prio20)的转换缓冲: 规则 3, 留内部 SRAM */
static int32_t s_out32[BOARD_AUDIO_DMA_FRAMES * 2];    /* int16 → 32bit 时隙 */

static esp_err_t i2c_bus_new(i2c_port_num_t port, gpio_num_t sda,
                             gpio_num_t scl, i2c_master_bus_handle_t *out)
{
    i2c_master_bus_config_t cfg = {
        .i2c_port = port,
        .sda_io_num = sda,
        .scl_io_num = scl,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,   /* 板载有上拉, 内部上拉兜底 */
    };
    return i2c_new_master_bus(&cfg, out);
}

esp_err_t drv_audio_init(const drv_audio_cfg_t *cfg)
{
    if (s_ready) {
        return ESP_OK;                          /* 幂等 */
    }
    if (s_tx != NULL) {
        i2s_del_channel(s_tx);                  /* 上次 init 中途失败的残留 */
        s_tx = NULL;
    }
    ESP_RETURN_ON_FALSE(cfg != NULL, ESP_ERR_INVALID_ARG, TAG, "cfg NULL");
    s_cfg = *cfg;
    if (s_cfg.channels <= 0) s_cfg.channels = 2;
    /* 混音引擎主时钟固定 48k/立体声: DAC 走板载晶振直通, 只支持 48k 家族 */
    ESP_RETURN_ON_FALSE(s_cfg.sample_rate == 48000 && s_cfg.channels == 2,
                        ESP_ERR_NOT_SUPPORTED, TAG, "need 48k/2ch, got %d/%d",
                        s_cfg.sample_rate, s_cfg.channels);

    /* ================= 1. I2S1 发送(32bit 时隙) ================= */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(BOARD_I2S_DAC_PORT, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = BOARD_AUDIO_DMA_DESC;
    chan_cfg.dma_frame_num = BOARD_AUDIO_DMA_FRAMES;
#if BOARD_AUDIO_I2S_AUTO_CLEAR
    chan_cfg.auto_clear = true;
#endif
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx, NULL), TAG, "i2s new tx");

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG((uint32_t)s_cfg.sample_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BOARD_PIN_CODEC_MCLK,       /* -1: DAC 用板载晶振 */
            .bclk = BOARD_PIN_CODEC_SCLK,
            .ws   = BOARD_PIN_CODEC_WS,
            .dout = BOARD_PIN_CODEC_DOUT,
            .din  = I2S_GPIO_UNUSED,            /* 仅发送 */
            .invert_flags = { 0 },
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &std_cfg), TAG, "init tx");
    /* 先让 BCLK/LRCK 跑起来: DAC 的从机接口要在时钟在场时才上电 */
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx), TAG, "enable tx");

    /* ================= 2. I2C1 + CS43131 ================= */
    static i2c_master_bus_handle_t dac_bus = NULL;
    ESP_RETURN_ON_ERROR(i2c_bus_new(BOARD_CODEC_I2C_PORT, BOARD_PIN_CODEC_I2C_SDA,
                                    BOARD_PIN_CODEC_I2C_SCL, &dac_bus),
                        TAG, "i2c1 bus");
    cs43131_cfg_t ccfg = {
        .bus = dac_bus,
        .i2c_speed_hz = BOARD_CODEC_I2C_SPEED_HZ,
        .rst_gpio = BOARD_PIN_DAC_RST,
        .sample_rate = (uint32_t)s_cfg.sample_rate,
        .hp_class_h = BOARD_CS43131_HP_CLASS_H,
        .hp_out_ctl = BOARD_CS43131_HP_OUT_CTL,
    };
    ESP_RETURN_ON_ERROR(cs43131_init(&ccfg), TAG, "cs43131 init");
    ESP_RETURN_ON_ERROR(cs43131_set_volume_percent(100), TAG, "cs43131 volume");

    s_ready = true;
    ESP_LOGI(TAG, "CS43131 ready: %dHz/%dch, 32bit slot on I2S%d, idle power-down %dms",
             s_cfg.sample_rate, s_cfg.channels, BOARD_I2S_DAC_PORT,
             (int)BOARD_DAC_IDLE_PD_MS);
    return ESP_OK;
}

int drv_audio_output(const int16_t *samples, int frames)
{
    if (s_tx == NULL || samples == NULL || frames <= 0) {
        return 0;
    }
    int done = 0;
    const int ch = s_cfg.channels;
#if BOARD_DAC_IDLE_PD_MS > 0
    bool signal = false;                /* 命中即停: 有信号时只看头几个样本 */
    for (int i = 0; i < frames * ch && !signal; i++) {
        signal = samples[i] > DAC_SILENCE_THR || samples[i] < -DAC_SILENCE_THR;
    }
#endif
    while (done < frames) {
        int n = frames - done;
        if (n > BOARD_AUDIO_DMA_FRAMES) n = BOARD_AUDIO_DMA_FRAMES;
        const int16_t *src = samples + (size_t)done * ch;
        for (int i = 0; i < n * ch; i++) {
            s_out32[i] = (int32_t)src[i] * 65536;  /* 高 24 位有效, 填 32bit 时隙 */
        }
        size_t written = 0;
        /* 阻塞语义: DMA 环满时等待 —— 即混音器节拍 */
        esp_err_t err = i2s_channel_write(s_tx, s_out32,
                                          (size_t)n * ch * sizeof(int32_t), &written,
                                          portMAX_DELAY);
        if (err != ESP_OK) {
            break;
        }
        done += n;
    }
#if BOARD_DAC_IDLE_PD_MS > 0
    if (done > 0) {
        dac_idle_track(signal, (uint32_t)done * 1000u / (uint32_t)s_cfg.sample_rate);
    }
#endif
    return done;
}

#if BOARD_DAC_IDLE_PD_MS > 0
/* DAC 空闲下电状态机(说明见文件头)。任一步 I2C 失败: 状态留在原地并清零
 * 计时, 下个空闲期/下一拍重试; 绝不阻塞等待。
 * 下电: 静音 3s → 软斜坡静音 150ms → 关耳放 → 等 20ms → 关串行接口;
 * 上电: pop-free 上电 → 等 12ms → 按需放行。来信号时最多 2 拍后出声。 */
static void dac_wake_start(void)
{
    if (cs43131_wake_begin() == ESP_OK) {
        s_dac_state = DAC_WAKE_SETTLE;     /* 输出仍静音, 等 pop-free 稳定 */
        ESP_LOGI(TAG, "DAC wake (signal after idle)");
    } else {                               /* 状态不明: 按运行态恢复, 本段可能无声 */
        (void)cs43131_wake_finish(s_pa_on);
        s_dac_state = DAC_RUN;
        ESP_LOGW(TAG, "DAC wake_begin failed: resumed without pop-free setup");
    }
    s_dac_t_ms = 0;
}

static void dac_idle_track(bool signal, uint32_t block_ms)
{
    switch (s_dac_state) {
    case DAC_RUN:
        if (signal) {
            s_dac_t_ms = 0;
        } else {
            s_dac_t_ms += block_ms;
            if (s_dac_t_ms >= BOARD_DAC_IDLE_PD_MS) {
                if (cs43131_sleep_begin() == ESP_OK) s_dac_state = DAC_SLEEP_RAMP;
                s_dac_t_ms = 0;
            }
        }
        break;
    case DAC_SLEEP_RAMP:                /* 软斜坡静音中(耳放仍在): 来信号直接回运行态 */
        if (signal) {
            (void)cs43131_wake_finish(s_pa_on);
            s_dac_state = DAC_RUN;
            s_dac_t_ms = 0;
        } else {
            s_dac_t_ms += block_ms;
            if (s_dac_t_ms >= CS43131_PDN_MUTE_WAIT_MS) {
                if (cs43131_sleep_hp() == ESP_OK) {
                    s_dac_state = DAC_SLEEP_HP_WAIT;
                } else {
                    s_dac_state = DAC_RUN;
                }
                s_dac_t_ms = 0;
            }
        }
        break;
    case DAC_SLEEP_HP_WAIT:             /* 耳放已关, 等它真正掉电再关串行接口 */
        if (signal) {
            dac_wake_start();
        } else {
            s_dac_t_ms += block_ms;
            if (s_dac_t_ms >= CS43131_HP_PDN_WAIT_MS) {
                if (cs43131_sleep_finish() == ESP_OK) {
                    s_dac_state = DAC_SLEEP;
                    ESP_LOGI(TAG, "DAC idle: HP+ASP powered down");
                } else {
                    s_dac_state = DAC_RUN;
                }
                s_dac_t_ms = 0;
            }
        }
        break;
    case DAC_SLEEP:                     /* 耳放 + 串行接口已关, 晶振运行 */
        if (signal) {
            dac_wake_start();
        }
        break;
    case DAC_WAKE_SETTLE:               /* pop-free 上电稳定期: 输出仍静音 */
        s_dac_t_ms += block_ms;
        if (s_dac_t_ms >= CS43131_HP_SETTLE_MS) {
            (void)cs43131_wake_finish(s_pa_on);
            s_dac_state = DAC_RUN;
            s_dac_t_ms = 0;
        }
        break;
    default:
        s_dac_state = DAC_RUN;
        s_dac_t_ms = 0;
        break;
    }
}
#endif

esp_err_t drv_audio_set_volume(int vol)
{
    if (s_tx == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return cs43131_set_volume_percent(vol);
}

esp_err_t drv_audio_pa_set(bool on)
{
    if (s_tx == NULL || s_pa_on == on) {
        return ESP_OK;
    }
    /* 无功放: "PA"= 耳机放行/软斜坡静音(CS43131 初始化后保持静音, 等 mixer 起来) */
    esp_err_t ret = cs43131_set_mute(!on);
    if (ret != ESP_OK) {
        return ret;
    }
    s_pa_on = on;
    ESP_LOGI(TAG, "HP %s", on ? "ON (unmuted)" : "OFF (muted)");
    return ESP_OK;
}

void drv_audio_get_state(drv_audio_state_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    out->ready = s_ready;
    out->hp_on = s_pa_on;
    out->dac_sleeping = cs43131_is_sleeping();
#if BOARD_DAC_IDLE_PD_MS > 0
    out->dac_state = dac_state_name(s_dac_state);
#else
    out->dac_state = dac_state_name(0);
#endif
}

void drv_audio_dump_dac(void)
{
    if (!s_ready) {
        printf("  dac: 未初始化\n");
        return;
    }
    uint8_t pwr = 0, pcm = 0, hp = 0;
    esp_err_t err = cs43131_debug_read(&pwr, &pcm, &hp);
    if (err != ESP_OK) {
        printf("  dac: 寄存器读失败 %s\n", esp_err_to_name(err));
        return;
    }
    /* 电源域 PDN 位(1 = 掉电): [7]XSP [6]ASP(串行接口) [5]DSDIF [4]HP(耳放) [3]XTAL [2]PLL [1]CLKOUT */
    printf("  dac: POWER_DOWN=0x%02X [ASP %s | HP %s | XTAL %s] | PCM_PATH=0x%02X (%s) | "
           "HP_PDN_CTL=0x%02X\n",
           pwr,
           (pwr & 0x40) ? "down" : "up", (pwr & 0x10) ? "DOWN" : "up",
           (pwr & 0x08) ? "DOWN" : "up",
           pcm, (pcm & 0x03) == 0x03 ? "MUTED" : "unmuted", hp);
}
