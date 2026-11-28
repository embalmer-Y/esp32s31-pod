/*
 * cs43131.c —— CS43131 DAC 寄存器驱动实现(说明与出处见 cs43131.h)
 */
#include "cs43131.h"
#include "board_pins.h"           /* 先于 #if: 板级能力宏决定本文件是否参与编译 */

#if BOARD_AUDIO_DAC_CS43131

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "cs43131";

/* ---- 寄存器(24 位 MAP 地址; 名字取自芯片手册) ---- */
#define REG_CHIP_ID_AB          0x010000   /* 只读, 期望 0x43 */
#define REG_CHIP_ID_CD          0x010001   /* 只读, 期望 0x13 */
#define REG_CHIP_ID_E           0x010002   /* 只读, CS43131 = 0x10 */
#define REG_SYS_CLOCKING        0x010006   /* MCLK_SRC_SEL[3:2] + MCLK_INT[2:0] */
#define REG_ASP_SAMPLE_RATE     0x01000B   /* ASP_SPRATE[3:0] */
#define REG_ASP_SAMPLE_SIZE     0x01000C   /* XSP_SPSIZE[7:4] + ASP_SPSIZE[3:0] */
#define REG_POP_FREE_PWR_UP_1   0x010010   /* 耳机 pop-free 上电设置 1 */
#define REG_POWER_DOWN          0x020000   /* 各电源域 PDN 位(1 = 掉电) */
#define REG_CRYSTAL_SETTING     0x020052   /* XTAL_IBIAS 晶振偏置电流 */
#define REG_ASP_N_LSB           0x040010   /* ASP 时钟分频 N/M 与低相位长度 */
#define REG_ASP_N_MSB           0x040011
#define REG_ASP_M_LSB           0x040012
#define REG_ASP_M_MSB           0x040013
#define REG_ASP_LCHI_LSB        0x040014
#define REG_ASP_LCHI_MSB        0x040015
#define REG_ASP_LCPR_LSB        0x040016
#define REG_ASP_LCPR_MSB        0x040017
#define REG_ASP_CLOCK_CONFIG    0x040018   /* 主从 + SCLK/LRCK 极性 */
#define REG_ASP_FRAME_CONFIG    0x040019   /* LRCK 占空比 + 帧起始延迟 */
#define REG_ASP_CH1_LOCATION    0x050000
#define REG_ASP_CH2_LOCATION    0x050001
#define REG_ASP_CH1_SIZE_ENABLE 0x05000A   /* 通道 1 位宽/使能/所在半相位 */
#define REG_ASP_CH2_SIZE_ENABLE 0x05000B
#define REG_HP_OUTPUT_CONTROL   0x080000   /* 满幅输出电压档(OUT_FS 等) */
#define REG_POP_FREE_PWR_UP_2   0x080032   /* 耳机 pop-free 上电设置 2 */
#define REG_HP_PDN_CONTROL      0x080046   /* 耳机 pop-free 掉电设置(手册 Example 5-6) */
#define REG_PCM_FILTER_OPTION   0x090000   /* PCM 滤波器(快/慢, 延迟, 高通) */
#define REG_PCM_VOLUME_B        0x090001   /* 0.5dB 步衰减 */
#define REG_PCM_VOLUME_A        0x090002
#define REG_PCM_PATH_CONTROL_1  0x090003   /* 静音位 + SZC 斜坡 + 音量寄存器选择 */
#define REG_PCM_PATH_CONTROL_2  0x090004   /* 反相/交换/复制 */
#define REG_CLASS_H_CONTROL     0x0B0000   /* 高压模式 + 自适应功率 */
#define REG_INT_STATUS_1        0x0F0000   /* 读即清 sticky */
#define REG_INT_MASK_1          0x0F0010   /* 1 = 屏蔽 */

/* ---- 位域 ---- */
#define PDN_XSP                 (1u << 7)
#define PDN_ASP                 (1u << 6)
#define PDN_DSDIF               (1u << 5)
#define PDN_HP                  (1u << 4)
#define PDN_XTAL                (1u << 3)
#define PDN_PLL                 (1u << 2)
#define PDN_CLKOUT              (1u << 1)

#define INT1_XTAL_ERROR         0x08u
#define INT1_XTAL_READY         0x10u

/* ---- 取值 ---- */
#define CHIP_ID_AB_VAL          0x43
#define CHIP_ID_CD_VAL          0x13
#define CHIP_ID_E_CS43131       0x10
#define XTAL_IBIAS_24576M       0x06   /* 24.576MHz 晶振的偏置档 */
#define MCLK_XTAL_DIRECT_24576M 0x00   /* MCLK_INT = 晶振直通 24.576MHz */
#define ASP_RATE_48000          0x02
#define ASP_SIZE_32BIT          0x04   /* ASP_SPSIZE = 32bit(高 4 位 XSP 不用) */
#define PCM_FILTER_FAST         0x02   /* 快滤波 + 低延迟 + 高通(复位默认) */
#define PCM_PATH_MUTED          0xEF   /* 软斜坡 | 音量 A 控双声道 | 自动静音 | 两声道静音 */
#define PCM_PATH_UNMUTED        0xEC   /* 同上, 两声道放行 */
#define POP_FREE_SETUP          0x99   /* 上电/掉电 pop-free 设置 1 的进入值 */
#define HP_POP_FREE_UP          0x20   /* 上电期间耳机控制(0x080032) */
#define HP_POP_FREE_DN_ENTER    0x21   /* 掉电期间耳机控制(0x080046) */
#define HP_POP_FREE_DN_DEFAULT  0x20   /* 同上, 掉电完成后恢复值 */
#define ATT_HALF_DB_MAX         200    /* -100dB */

#define XTAL_READY_WAIT_MS      50
#define HP_POP_FREE_SETTLE_MS   12
#define I2C_TIMEOUT_MS         10     /* 单次事务超时: 混音任务也会进来, 总线异常时不得挂死音频 */
#define LOCK_WAIT_MS            20     /* 等锁超时: 同上, 超时按失败返回稍后重试 */

static i2c_master_dev_handle_t s_dev;
static bool s_ready;
static bool s_sleeping;              /* 耳机放大器 + 串行接口已掉电(晶振仍开) */
static StaticSemaphore_t s_lock_buf;
static SemaphoreHandle_t s_lock;     /* 多任务并发 I2C 序列互斥 */
static esp_err_t write_attenuation(uint8_t half_db);

/* I2C 帧: 3 字节 MAP 地址 + 控制字节(INCR=0, SIZE=00 即 8bit 访问)+ 数据 */
static esp_err_t reg_write(uint32_t addr, uint8_t val)
{
    uint8_t buf[5] = {
        (uint8_t)(addr >> 16), (uint8_t)(addr >> 8), (uint8_t)addr,
        0x00, val,
    };
    return i2c_master_transmit(s_dev, buf, sizeof(buf), I2C_TIMEOUT_MS);
}

static esp_err_t reg_read(uint32_t addr, uint8_t *val)
{
    uint8_t pre[4] = {
        (uint8_t)(addr >> 16), (uint8_t)(addr >> 8), (uint8_t)addr, 0x00,
    };
    return i2c_master_transmit_receive(s_dev, pre, sizeof(pre), val, 1, I2C_TIMEOUT_MS);
}

static esp_err_t power_set_domain(uint8_t pdn_bit, bool power_down)
{
    uint8_t pwr = 0;
    esp_err_t err = reg_read(REG_POWER_DOWN, &pwr);
    if (err != ESP_OK) return err;
    pwr = power_down ? (uint8_t)(pwr | pdn_bit) : (uint8_t)(pwr & (uint8_t)~pdn_bit);
    return reg_write(REG_POWER_DOWN, pwr);
}

/* 混音任务(高优先)与 CLI/控制任务都会进来: 拿不到锁按超时报错, 不死等 */

static bool lock(void)
{
    return s_lock != NULL && xSemaphoreTake(s_lock, pdMS_TO_TICKS(LOCK_WAIT_MS)) == pdTRUE;
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

static esp_err_t hw_reset(int pin)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_OUTPUT,
    };
    esp_err_t err = gpio_config(&cfg);
    if (err != ESP_OK) return err;
    gpio_set_level(pin, 0);
    vTaskDelay(pdMS_TO_TICKS(5));
    gpio_set_level(pin, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    return ESP_OK;
}

/* 晶振上电并等 XTAL_READY(sticky 状态, 读即清; 先清旧状态再解除屏蔽) */
static esp_err_t xtal_start(void)
{
    uint8_t v = 0;
    esp_err_t err = reg_read(REG_INT_STATUS_1, &v);        /* 清残留 */
    if (err != ESP_OK) return err;
    err = reg_read(REG_INT_MASK_1, &v);
    if (err != ESP_OK) return err;
    err = reg_write(REG_INT_MASK_1, v & (uint8_t)~(INT1_XTAL_READY | INT1_XTAL_ERROR));
    if (err != ESP_OK) return err;
    err = power_set_domain(PDN_XTAL, false);
    if (err != ESP_OK) return err;

    for (int ms = 0; ms < XTAL_READY_WAIT_MS; ms++) {
        vTaskDelay(pdMS_TO_TICKS(1));
        v = 0;
        err = reg_read(REG_INT_STATUS_1, &v);
        if (err != ESP_OK) return err;
        if (v & INT1_XTAL_ERROR) {
            ESP_LOGE(TAG, "XTAL error (INT_STATUS1=0x%02x)", v);
            return ESP_FAIL;
        }
        if (v & INT1_XTAL_READY) {
            ESP_LOGI(TAG, "XTAL ready after %dms", ms + 1);
            return ESP_OK;
        }
    }
    ESP_LOGE(TAG, "XTAL not ready in %dms (INT_STATUS1=0x%02x)", XTAL_READY_WAIT_MS, v);
    return ESP_ERR_TIMEOUT;
}

/* 耳机 pop-free 上电: 进入设置 → 上电 → 等稳定 → 恢复默认(调用方持锁; 期间不可
 * 在实时任务里睡眠, 故只在 init 用阻塞版; 空闲唤醒走分步的 wake_begin/finish) */
static esp_err_t hp_power_up_blocking(void)
{
    esp_err_t err = reg_write(REG_POP_FREE_PWR_UP_1, POP_FREE_SETUP);
    if (err == ESP_OK) err = reg_write(REG_POP_FREE_PWR_UP_2, HP_POP_FREE_UP);
    if (err == ESP_OK) err = power_set_domain(PDN_ASP, false);
    if (err == ESP_OK) err = power_set_domain(PDN_HP, false);
    if (err != ESP_OK) return err;
    vTaskDelay(pdMS_TO_TICKS(HP_POP_FREE_SETTLE_MS));
    err = reg_write(REG_POP_FREE_PWR_UP_2, 0x00);
    if (err == ESP_OK) err = reg_write(REG_POP_FREE_PWR_UP_1, 0x00);
    return err;
}

esp_err_t cs43131_init(const cs43131_cfg_t *cfg)
{
    ESP_RETURN_ON_FALSE(cfg != NULL && cfg->bus != NULL, ESP_ERR_INVALID_ARG, TAG, "cfg/bus NULL");
    if (s_ready) return ESP_OK;                           /* 幂等 */
    ESP_RETURN_ON_FALSE(cfg->sample_rate == 48000, ESP_ERR_NOT_SUPPORTED, TAG,
                        "only 48000 supported (XTAL direct MCLK), got %lu",
                        (unsigned long)cfg->sample_rate);
    if (s_dev != NULL) {
        i2c_master_bus_rm_device(s_dev);                  /* 上次 init 失败的残留 */
        s_dev = NULL;
    }
    if (s_lock == NULL) s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);

    /* 1. 硬件复位(低有效) */
    if (cfg->rst_gpio >= 0) {
        ESP_RETURN_ON_ERROR(hw_reset(cfg->rst_gpio), TAG, "hw reset");
    }

    /* 2. 地址探测: ADR 电阻决定低两位, 合法 0x30~0x33(7 位) */
    uint8_t addr = 0;
    for (uint8_t a = 0x30; a <= 0x33; a++) {
        if (i2c_master_probe(cfg->bus, a, 50) == ESP_OK) {
            addr = a;
            break;
        }
    }
    ESP_RETURN_ON_FALSE(addr != 0, ESP_ERR_NOT_FOUND, TAG,
                        "no ACK at 0x30~0x33 (check RESET/supply/level shifter)");
    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = cfg->i2c_speed_hz ? cfg->i2c_speed_hz : 100000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(cfg->bus, &dev_cfg, &s_dev), TAG, "add dev");

    /* 3. 芯片识别 */
    uint8_t id_ab = 0, id_cd = 0, id_e = 0;
    esp_err_t err = reg_read(REG_CHIP_ID_AB, &id_ab);
    if (err == ESP_OK) err = reg_read(REG_CHIP_ID_CD, &id_cd);
    if (err == ESP_OK) err = reg_read(REG_CHIP_ID_E, &id_e);
    ESP_RETURN_ON_ERROR(err, TAG, "read chip id");
    ESP_LOGI(TAG, "chip id %02x %02x %02x @0x%02x", id_ab, id_cd, id_e, addr);
    ESP_RETURN_ON_FALSE(id_ab == CHIP_ID_AB_VAL && id_cd == CHIP_ID_CD_VAL, ESP_ERR_NOT_FOUND,
                        TAG, "not a CS4313x (got %02x %02x %02x)", id_ab, id_cd, id_e);
    if (id_e != CHIP_ID_E_CS43131) {
        ESP_LOGW(TAG, "chip id E=0x%02x (CS43131 = 0x%02x), continuing",
                 id_e, CHIP_ID_E_CS43131);
    }

    /* 4. 晶振 → 直通 MCLK(48k 家族不需要 PLL) */
    ESP_RETURN_ON_ERROR(reg_write(REG_CRYSTAL_SETTING, XTAL_IBIAS_24576M), TAG, "xtal bias");
    ESP_RETURN_ON_ERROR(xtal_start(), TAG, "xtal start");
    ESP_RETURN_ON_ERROR(reg_write(REG_SYS_CLOCKING, MCLK_XTAL_DIRECT_24576M), TAG, "mclk src");
    vTaskDelay(pdMS_TO_TICKS(1));

    /* 5. ASP 从机接口: 标准 I2S(Philips), 立体声, 32bit 时隙, 主控供 BCLK/LRCK */
    static const struct { uint32_t reg; uint8_t val; } asp[] = {
        { REG_ASP_SAMPLE_RATE,     ASP_RATE_48000 },
        { REG_ASP_SAMPLE_SIZE,     ASP_SIZE_32BIT },
        { REG_ASP_N_LSB,           0x01 },   { REG_ASP_N_MSB,  0x00 },   /* N = 1  */
        { REG_ASP_M_LSB,           0x08 },   { REG_ASP_M_MSB,  0x00 },   /* M = 8  */
        { REG_ASP_LCHI_LSB,        0x1F },   { REG_ASP_LCHI_MSB, 0x00 }, /* LCHI = 31 */
        { REG_ASP_LCPR_LSB,        0x3F },   { REG_ASP_LCPR_MSB, 0x00 }, /* LCPR = 63 */
        { REG_ASP_CLOCK_CONFIG,    0x0C },   /* 从机; SCLK 下降沿采样 */
        { REG_ASP_FRAME_CONFIG,    0x0A },   /* LRCK 50/50; 帧起始延迟 1 SCLK */
        { REG_ASP_CH1_LOCATION,    0x00 },   /* 通道 1: 低相位(LRCK 低) */
        { REG_ASP_CH2_LOCATION,    0x00 },   /* 通道 2: 高相位 */
        { REG_ASP_CH1_SIZE_ENABLE, 0x07 },   /* 32bit, 使能 */
        { REG_ASP_CH2_SIZE_ENABLE, 0x0F },
    };
    for (size_t i = 0; i < sizeof(asp) / sizeof(asp[0]); i++) {
        ESP_RETURN_ON_ERROR(reg_write(asp[i].reg, asp[i].val), TAG, "asp reg 0x%06lx",
                            (unsigned long)asp[i].reg);
    }

    /* 6. PCM / 耳机路径: 先在掉电态写好档位, 再按 pop-free 序列上电; 保持静音 */
    uint8_t pwr = 0;
    err = reg_read(REG_POWER_DOWN, &pwr);
    ESP_RETURN_ON_ERROR(err, TAG, "read pwr");
    ESP_RETURN_ON_ERROR(reg_write(REG_POWER_DOWN, pwr | PDN_HP), TAG, "hp down");
    err = reg_write(REG_PCM_FILTER_OPTION, PCM_FILTER_FAST);
    if (err == ESP_OK) err = write_attenuation(0x28);                 /* 先 -20dB 起步 */
    if (err == ESP_OK) err = reg_write(REG_PCM_PATH_CONTROL_1, PCM_PATH_MUTED);
    if (err == ESP_OK) err = reg_write(REG_PCM_PATH_CONTROL_2, 0x00);
    if (err == ESP_OK) err = reg_write(REG_CLASS_H_CONTROL, cfg->hp_class_h);
    if (err == ESP_OK) err = reg_write(REG_HP_OUTPUT_CONTROL, cfg->hp_out_ctl);
    if (err == ESP_OK) err = hp_power_up_blocking();
    ESP_RETURN_ON_ERROR(err, TAG, "pcm/hp config");

    s_sleeping = false;
    s_ready = true;
    ESP_LOGI(TAG, "ready: 48k / I2S slave 32bit slot, HP on (muted), classH=0x%02x hp=0x%02x",
             cfg->hp_class_h, cfg->hp_out_ctl);
    return ESP_OK;
}

esp_err_t cs43131_set_mute(bool mute)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    if (!lock()) return ESP_ERR_TIMEOUT;
    esp_err_t err = reg_write(REG_PCM_PATH_CONTROL_1, mute ? PCM_PATH_MUTED : PCM_PATH_UNMUTED);
    unlock();
    return err;
}

static esp_err_t write_attenuation(uint8_t half_db)
{
    if (half_db > ATT_HALF_DB_MAX) half_db = ATT_HALF_DB_MAX;
    esp_err_t err = reg_write(REG_PCM_VOLUME_A, half_db);
    if (err == ESP_OK) err = reg_write(REG_PCM_VOLUME_B, half_db);
    return err;
}

esp_err_t cs43131_set_attenuation_half_db(uint8_t half_db)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    if (!lock()) return ESP_ERR_TIMEOUT;
    esp_err_t err = write_attenuation(half_db);
    unlock();
    return err;
}

esp_err_t cs43131_set_volume_percent(int vol)
{
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    esp_err_t err = cs43131_set_attenuation_half_db((uint8_t)((100 - vol) * 2));
    if (err == ESP_OK && vol == 0) err = cs43131_set_mute(true);
    return err;
}

/* ---- 空闲下电/唤醒(分步, 说明见 cs43131.h) ---- */
esp_err_t cs43131_sleep_begin(void)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    if (!lock()) return ESP_ERR_TIMEOUT;
    /* 手册 Example 5-6 步骤 1~2: pop-free 掉电设置 + PCM 双声道静音(软斜坡渐降) */
    esp_err_t err = reg_write(REG_POP_FREE_PWR_UP_1, POP_FREE_SETUP);
    if (err == ESP_OK) err = reg_write(REG_HP_PDN_CONTROL, HP_POP_FREE_DN_ENTER);
    if (err == ESP_OK) err = reg_write(REG_PCM_PATH_CONTROL_1, PCM_PATH_MUTED);
    unlock();
    return err;
}

esp_err_t cs43131_sleep_hp(void)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    if (!lock()) return ESP_ERR_TIMEOUT;
    /* 步骤 4: 关耳机放大器(此后调用方须等放大器真正掉电再关串行接口) */
    esp_err_t err = power_set_domain(PDN_HP, true);
    unlock();
    return err;
}

esp_err_t cs43131_sleep_finish(void)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    if (!lock()) return ESP_ERR_TIMEOUT;
    /* 步骤 5~6: 关串行接口; 恢复掉电设置默认值(HP 已关, 不出声)。
     * PCM 静音位保持静音, 唤醒时按 pa 状态统一恢复 */
    esp_err_t err = power_set_domain(PDN_ASP, true);
    if (err == ESP_OK) err = reg_write(REG_HP_PDN_CONTROL, HP_POP_FREE_DN_DEFAULT);
    if (err == ESP_OK) err = reg_write(REG_POP_FREE_PWR_UP_1, 0x00);
    if (err == ESP_OK) s_sleeping = true;
    unlock();
    return err;
}

esp_err_t cs43131_wake_begin(void)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    if (!lock()) return ESP_ERR_TIMEOUT;
    /* 与 init 同款 pop-free 上电序列的前半段 */
    esp_err_t err = reg_write(REG_POP_FREE_PWR_UP_1, POP_FREE_SETUP);
    if (err == ESP_OK) err = reg_write(REG_POP_FREE_PWR_UP_2, HP_POP_FREE_UP);
    if (err == ESP_OK) err = power_set_domain(PDN_ASP, false);
    if (err == ESP_OK) err = power_set_domain(PDN_HP, false);
    unlock();
    return err;
}

esp_err_t cs43131_wake_finish(bool unmute)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    if (!lock()) return ESP_ERR_TIMEOUT;
    /* 掉电设置寄存器也一并恢复默认: 下电中途(软斜坡期/等耳放掉电期)来信号直接
     * 回运行态时, sleep_begin 写入的进入值还留在里面 */
    esp_err_t err = reg_write(REG_POP_FREE_PWR_UP_2, 0x00);
    if (err == ESP_OK) err = reg_write(REG_POP_FREE_PWR_UP_1, 0x00);
    if (err == ESP_OK) err = reg_write(REG_HP_PDN_CONTROL, HP_POP_FREE_DN_DEFAULT);
    if (err == ESP_OK) err = reg_write(REG_PCM_PATH_CONTROL_1,
                                       unmute ? PCM_PATH_UNMUTED : PCM_PATH_MUTED);
    if (err == ESP_OK) s_sleeping = false;
    unlock();
    return err;
}

bool cs43131_is_sleeping(void)
{
    return s_sleeping;
}

esp_err_t cs43131_debug_read(uint8_t *power_down, uint8_t *pcm_path, uint8_t *hp_pdn_ctl)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    if (!lock()) return ESP_ERR_TIMEOUT;
    esp_err_t err = reg_read(REG_POWER_DOWN, power_down);
    if (err == ESP_OK) err = reg_read(REG_PCM_PATH_CONTROL_1, pcm_path);
    if (err == ESP_OK) err = reg_read(REG_HP_PDN_CONTROL, hp_pdn_ctl);
    unlock();
    return err;
}

#endif /* BOARD_AUDIO_DAC_CS43131 */
