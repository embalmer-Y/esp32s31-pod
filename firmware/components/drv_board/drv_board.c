/*
 * drv_board.c —— 板级系统外设装配实现(说明见 drv_board.h)
 *
 * esp-pod 只有 S31 Pod 一块板: 恒为真实实现(BOARD_HAS_PMIC_AXP2101 分支保留,
 * 以便板级能力宏关掉时整文件编为空)。
 * 失败域: 总线建不起来 = 整体不可用(返回错误); 单个器件探测失败只降级该器件。
 */
#include "drv_board.h"
#include "board_pins.h"           /* 先于 #if: 板级能力宏决定本文件是否参与编译 */

#if BOARD_HAS_PMIC_AXP2101

#include <string.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "axp2101.h"
#include "pcf85063.h"
#include "rtc_time.h"

static const char *TAG = "drv_board";

static i2c_master_bus_handle_t s_bus;
static bool s_has_pmic;
static bool s_has_rtc;

esp_err_t drv_board_init(void)
{
    if (s_bus != NULL) return ESP_OK;                        /* 幂等 */

    i2c_master_bus_config_t bcfg = {
        .i2c_port = BOARD_SYS_I2C_PORT,
        .sda_io_num = BOARD_PIN_TP_SDA,
        .scl_io_num = BOARD_PIN_TP_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,   /* 原型期免外部上拉 */
    };
    esp_err_t err = i2c_new_master_bus(&bcfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C%d bus failed(%s): PMIC/RTC/touch degraded",
                 BOARD_SYS_I2C_PORT, esp_err_to_name(err));
        s_bus = NULL;
        return err;
    }

#if BOARD_HAS_PMIC_AXP2101
    axp2101_cfg_t acfg = {
        .bus = s_bus,
        .addr = BOARD_PMIC_I2C_ADDR,
        .i2c_speed_hz = BOARD_SYS_I2C_SPEED_HZ,
    };
    s_has_pmic = axp2101_init(&acfg) == ESP_OK;
    if (!s_has_pmic) ESP_LOGW(TAG, "AXP2101 not responding: power key/battery degraded");
#endif
#if BOARD_HAS_RTC_PCF85063
    pcf85063_cfg_t rcfg = {
        .bus = s_bus,
        .addr = BOARD_RTC_I2C_ADDR,
        .i2c_speed_hz = BOARD_SYS_I2C_SPEED_HZ,
    };
    s_has_rtc = pcf85063_init(&rcfg) == ESP_OK;
    if (!s_has_rtc) ESP_LOGW(TAG, "PCF85063 not responding: RTC time source degraded");
#endif
#if BOARD_HAS_BTN_BOTTOM
    /* 独立按键: 输入 + 内部上拉兜底(厂商: 低电平按下, 可配置上拉) */
    gpio_config_t kcfg = {
        .pin_bit_mask = 1ULL << BOARD_PIN_BTN_BOTTOM,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = BOARD_BTN_ACTIVE_LOW ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE,
        .pull_down_en = BOARD_BTN_ACTIVE_LOW ? GPIO_PULLDOWN_DISABLE : GPIO_PULLDOWN_ENABLE,
    };
    if (gpio_config(&kcfg) != ESP_OK) ESP_LOGW(TAG, "button GPIO%d config failed", BOARD_PIN_BTN_BOTTOM);
#endif

    ESP_LOGI(TAG, "sys I2C%d up: pmic=%d rtc=%d btn=%d", BOARD_SYS_I2C_PORT,
             s_has_pmic, s_has_rtc,
#if BOARD_HAS_BTN_BOTTOM
             1
#else
             0
#endif
    );
    return ESP_OK;
}

i2c_master_bus_handle_t drv_board_i2c_bus(void)
{
    return s_bus;
}

bool drv_board_has_pmic(void) { return s_has_pmic; }
bool drv_board_has_rtc(void) { return s_has_rtc; }

esp_err_t drv_board_pmu_read(drv_board_batt_t *out)
{
    if (!s_has_pmic || out == NULL) return ESP_ERR_INVALID_STATE;
    memset(out, 0, sizeof(*out));
    out->percent = 0xFF;

    uint8_t st1 = 0, st2 = 0;
    esp_err_t err = axp2101_read_status(&st1, &st2);
    if (err != ESP_OK) return err;
    out->vbus_good = (st1 & AXP2101_ST1_VBUS_GOOD) != 0;
    out->bat_present = (st1 & AXP2101_ST1_BAT_PRESENT) != 0;
    out->chg = st2 & AXP2101_ST2_CHG_MASK;
    out->bat_dir = (st2 & AXP2101_ST2_DIR_MASK) >> AXP2101_ST2_DIR_SHIFT;

    uint16_t mv = 0;
    if (axp2101_read_adc_mv(AXP2101_REG_VBAT_H, &mv) == ESP_OK) out->vbat_mv = mv;
    if (out->vbus_good && axp2101_read_adc_mv(AXP2101_REG_VBUS_H, &mv) == ESP_OK) {
        out->vbus_mv = mv;
    }
    uint8_t pct = 0xFF;
    if (axp2101_read_percent(&pct) == ESP_OK) out->percent = pct;
    return ESP_OK;
}

esp_err_t drv_board_pmu_irq_read_clear(drv_board_pmu_irq_t *st)
{
    if (!s_has_pmic || st == NULL) return ESP_ERR_INVALID_STATE;
    return axp2101_irq_read_clear(st->st);
}

esp_err_t drv_board_rtc_read(struct tm *tm, bool *valid)
{
    if (!s_has_rtc || tm == NULL || valid == NULL) return ESP_ERR_INVALID_STATE;
    uint8_t regs[7];
    esp_err_t err = pcf85063_read(regs);
    if (err != ESP_OK) return err;
    *valid = rtc_regs_decode(regs, tm) && !rtc_regs_osc_stopped(regs) && rtc_cal_valid(tm);
    return ESP_OK;
}

esp_err_t drv_board_rtc_write(const struct tm *tm)
{
    if (!s_has_rtc || tm == NULL) return ESP_ERR_INVALID_STATE;
    if (!rtc_cal_valid(tm)) return ESP_ERR_INVALID_ARG;
    uint8_t regs[7];
    rtc_regs_encode(tm, regs);
    return pcf85063_write(regs);
}

bool drv_board_btn_pressed(void)
{
#if BOARD_HAS_BTN_BOTTOM
    int lvl = gpio_get_level(BOARD_PIN_BTN_BOTTOM);
    return BOARD_BTN_ACTIVE_LOW ? (lvl == 0) : (lvl != 0);
#else
    return false;
#endif
}

#else /* !BOARD_HAS_PMIC_AXP2101: 空实现 */

esp_err_t drv_board_init(void) { return ESP_ERR_NOT_SUPPORTED; }
i2c_master_bus_handle_t drv_board_i2c_bus(void) { return NULL; }
bool drv_board_has_pmic(void) { return false; }
bool drv_board_has_rtc(void) { return false; }
esp_err_t drv_board_pmu_read(drv_board_batt_t *out) { (void)out; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t drv_board_pmu_irq_read_clear(drv_board_pmu_irq_t *st) { (void)st; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t drv_board_rtc_read(struct tm *tm, bool *valid) { (void)tm; (void)valid; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t drv_board_rtc_write(const struct tm *tm) { (void)tm; return ESP_ERR_NOT_SUPPORTED; }
bool drv_board_btn_pressed(void) { return false; }

#endif /* BOARD_HAS_PMIC_AXP2101 */
