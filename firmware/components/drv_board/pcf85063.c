/*
 * pcf85063.c —— PCF85063 RTC 寄存器驱动实现(说明与出处见 pcf85063.h)
 */
#include "pcf85063.h"
#include "board_pins.h"           /* 先于 #if: 板级能力宏决定本文件是否参与编译 */

#if BOARD_HAS_RTC_PCF85063

#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"

#define REG_CONTROL_1   0x00       /* [5] STOP [4] SR(软件复位, 写 1) [0] CAP_SEL */
#define CTRL1_STOP      0x20u
#define REG_SECONDS     0x04       /* 日历首寄存器; [7] OS 停振标志 */
#define CAL_REGS        7
#define I2C_TIMEOUT_MS  50

static const char *TAG = "pcf85063";

static i2c_master_dev_handle_t s_dev;
static bool s_ready;

static esp_err_t read_ctrl1(uint8_t *v)
{
    uint8_t reg = REG_CONTROL_1;
    return i2c_master_transmit_receive(s_dev, &reg, 1, v, 1, I2C_TIMEOUT_MS);
}

esp_err_t pcf85063_init(const pcf85063_cfg_t *cfg)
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

    /* 自检: 七寄存器连读必须应答(器件在位且支持地址自增) */
    uint8_t regs[CAL_REGS];
    esp_err_t err = pcf85063_read(regs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "read failed(%s)", esp_err_to_name(err));
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        return err;
    }
    s_ready = true;
    ESP_LOGI(TAG, "ready @0x%02x (osc stopped flag=%d)", cfg->addr, (regs[0] & 0x80u) != 0);
    return ESP_OK;
}

esp_err_t pcf85063_read(uint8_t regs[7])
{
    ESP_RETURN_ON_FALSE(s_dev != NULL && regs != NULL, ESP_ERR_INVALID_STATE, TAG, "not ready");
    uint8_t reg = REG_SECONDS;
    return i2c_master_transmit_receive(s_dev, &reg, 1, regs, CAL_REGS, I2C_TIMEOUT_MS);
}

esp_err_t pcf85063_write(const uint8_t regs[7])
{
    ESP_RETURN_ON_FALSE(s_ready && regs != NULL, ESP_ERR_INVALID_STATE, TAG, "not ready");
    uint8_t buf[1 + CAL_REGS];
    buf[0] = REG_SECONDS;
    for (int i = 0; i < CAL_REGS; i++) buf[1 + i] = regs[i];
    ESP_RETURN_ON_ERROR(i2c_master_transmit(s_dev, buf, sizeof(buf), I2C_TIMEOUT_MS), TAG, "write");

    /* 时钟若停在 STOP 态(从未有人写过时间之外的异常态), 解除; 否则不动 Control_1 */
    uint8_t c1 = 0;
    esp_err_t err = read_ctrl1(&c1);
    if (err == ESP_OK && (c1 & CTRL1_STOP)) {
        err = i2c_master_transmit(s_dev, (uint8_t[]) { REG_CONTROL_1, c1 & (uint8_t)~CTRL1_STOP },
                                  2, I2C_TIMEOUT_MS);
    }
    return err;
}

#endif /* BOARD_HAS_RTC_PCF85063 */
