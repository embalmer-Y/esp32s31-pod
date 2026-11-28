/*
 * axp2101.c —— AXP2101 PMIC 寄存器驱动实现(安全策略与出处见 axp2101.h)
 *
 * I2C 访问一律单寄存器读写, 不依赖地址自增(两份参考实现做法不一, 手册未写明);
 * ADC 严格按手册"先高字节后低字节"。上电默认值下本驱动关心的事件(电源键短/长按、
 * VBUS 插拔、充电起止、电量告警)中断使能位均已为 1, 故不改任何使能寄存器。
 */
#include "axp2101.h"
#include "board_pins.h"           /* 先于 #if: 板级能力宏决定本文件是否参与编译 */

#if BOARD_HAS_PMIC_AXP2101

#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"

/* 本文件私有的寄存器(对外用到的地址在 axp2101.h) */
#define REG_STATUS1      0x00
#define REG_STATUS2      0x01
#define REG_COMMON_CFG   0x10     /* [0] 软关机 [1] PMU 重启 [2] PWRON 16s 强制关 —— 只读 */
#define REG_CHG_GAUGE    0x18     /* [3] 电量计使能 [1] 充电使能 [0] 看门狗使能 —— 只读 */
#define REG_ADC_EN       0x30     /* [2] VBUS 电压测量通道使能 */

#define ADC_EN_VBUS      0x04u
#define IC_TYPE_EXPECT   0x4A
#define I2C_TIMEOUT_MS   50

static const char *TAG = "axp2101";

static i2c_master_dev_handle_t s_dev;
static bool s_ready;

static esp_err_t reg_read(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, val, 1, I2C_TIMEOUT_MS);
}

static esp_err_t reg_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_dev, buf, sizeof(buf), I2C_TIMEOUT_MS);
}

esp_err_t axp2101_init(const axp2101_cfg_t *cfg)
{
    if (s_ready) return ESP_OK;                               /* 幂等 */
    ESP_RETURN_ON_FALSE(cfg != NULL && cfg->bus != NULL, ESP_ERR_INVALID_ARG, TAG, "cfg/bus NULL");

    ESP_RETURN_ON_ERROR(i2c_master_probe(cfg->bus, cfg->addr, I2C_TIMEOUT_MS), TAG, "probe 0x%02x",
                        cfg->addr);
    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = cfg->addr,
        .scl_speed_hz = cfg->i2c_speed_hz ? cfg->i2c_speed_hz : 100000,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(cfg->bus, &dev_cfg, &s_dev), TAG, "add dev");
    s_ready = true;                   /* 此后的寄存器读写才有效(首板实测: 清中断先于置位会报 not ready) */

    /* 1. 芯片 ID 软校验(寄存器未在手册登记, 不符只告警) */
    uint8_t id = 0;
    esp_err_t err = reg_read(AXP2101_REG_IC_TYPE, &id);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "read failed(%s)", esp_err_to_name(err));
        goto fail;
    }
    if (id != IC_TYPE_EXPECT) {
        ESP_LOGW(TAG, "ic_type=0x%02x (expect 0x%02x), continuing", id, IC_TYPE_EXPECT);
    }

    /* 2. 打开 VBUS 电压测量通道(读-改-写; 失败只少一项读数) */
    uint8_t en = 0;
    if (reg_read(REG_ADC_EN, &en) == ESP_OK && !(en & ADC_EN_VBUS)) {
        if (reg_write(REG_ADC_EN, en | ADC_EN_VBUS) != ESP_OK) {
            ESP_LOGW(TAG, "VBUS ADC enable failed: vbus_mv unavailable");
        }
    }

    /* 3. 清掉上电以来积压的中断状态(否则 IRQ 线可能一直是低的) */
    uint8_t st[3] = { 0 };
    (void)axp2101_irq_read_clear(st);

    /* 4. 开机诊断快照(全部只读): 供首板 bring-up 对照 */
    static const uint8_t irq_x10[4] = { 10, 15, 20, 25 };      /* 长按中断阈值, 0.1s 单位 */
    static const uint16_t on_ms[4] = { 128, 512, 1000, 2000 }; /* 开机按住时长 */
    uint8_t pon = 0, poff = 0, lvl = 0, com = 0, cg = 0;
    (void)reg_read(AXP2101_REG_PWRON_STATUS, &pon);
    (void)reg_read(AXP2101_REG_PWOFF_STATUS, &poff);
    (void)reg_read(AXP2101_REG_IRQ_LEVEL, &lvl);
    (void)reg_read(REG_COMMON_CFG, &com);
    (void)reg_read(REG_CHG_GAUGE, &cg);
    uint8_t il = (lvl >> 4) & 3u, ol = (lvl >> 2) & 3u, on = lvl & 3u;
    ESP_LOGI(TAG, "ready @0x%02x ic_type=0x%02x | pwron=0x%02x pwoff=0x%02x cfg10=0x%02x "
             "chg_gauge=0x%02x | key: long-irq=%u.%us poweroff=%us poweron=%ums | "
             "irq st=%02x %02x %02x",
             cfg->addr, id, pon, poff, com, cg, irq_x10[il] / 10u, irq_x10[il] % 10u,
             4u + 2u * ol, on_ms[on], st[0], st[1], st[2]);
    return ESP_OK;

fail:
    s_ready = false;
    i2c_master_bus_rm_device(s_dev);
    s_dev = NULL;
    return err;
}

esp_err_t axp2101_read_status(uint8_t *st1, uint8_t *st2)
{
    ESP_RETURN_ON_FALSE(s_ready && st1 != NULL && st2 != NULL, ESP_ERR_INVALID_STATE, TAG, "not ready");
    ESP_RETURN_ON_ERROR(reg_read(REG_STATUS1, st1), TAG, "status1");
    return reg_read(REG_STATUS2, st2);
}

esp_err_t axp2101_read_adc_mv(uint8_t reg_h, uint16_t *mv)
{
    ESP_RETURN_ON_FALSE(s_ready && mv != NULL, ESP_ERR_INVALID_STATE, TAG, "not ready");
    uint8_t hi = 0, lo = 0;
    ESP_RETURN_ON_ERROR(reg_read(reg_h, &hi), TAG, "adc hi");    /* 先读高字节(锁存) */
    ESP_RETURN_ON_ERROR(reg_read((uint8_t)(reg_h + 1), &lo), TAG, "adc lo");
    *mv = (uint16_t)(((uint16_t)(hi & 0x3Fu) << 8) | lo);       /* [13:8]+[7:0], 1 mV/LSB */
    return ESP_OK;
}

esp_err_t axp2101_read_percent(uint8_t *percent)
{
    ESP_RETURN_ON_FALSE(s_ready && percent != NULL, ESP_ERR_INVALID_STATE, TAG, "not ready");
    uint8_t v = 0;
    ESP_RETURN_ON_ERROR(reg_read(AXP2101_REG_SOC, &v), TAG, "soc");
    if (v > 100) return ESP_ERR_INVALID_RESPONSE;               /* 电量计未就绪/无电池 */
    *percent = v;
    return ESP_OK;
}

esp_err_t axp2101_irq_read_clear(uint8_t st[3])
{
    ESP_RETURN_ON_FALSE(s_ready && st != NULL, ESP_ERR_INVALID_STATE, TAG, "not ready");
    for (int i = 0; i < 3; i++) {
        ESP_RETURN_ON_ERROR(reg_read((uint8_t)(AXP2101_REG_IRQ_ST0 + i), &st[i]), TAG, "irq st%d", i);
    }
    esp_err_t err = ESP_OK;
    for (int i = 0; i < 3; i++) {
        if (st[i] != 0) {                                       /* RW1C: 写 1 清除 */
            esp_err_t w = reg_write((uint8_t)(AXP2101_REG_IRQ_ST0 + i), st[i]);
            if (w != ESP_OK) err = w;
        }
    }
    return err;
}

#endif /* BOARD_HAS_PMIC_AXP2101 */
