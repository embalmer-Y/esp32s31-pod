/*
 * drv_touch.c —— CST820 触摸接入实现
 *
 * vendor 驱动(kodediy esp_lcd_touch_cst820, Apache-2.0, 原样拷贝)只依赖
 * esp_lcd_panel_io; 此处补 I2C panel-io 桥接与板级配置。
 * 屏为圆形 460×460, 触摸报告范围同为 460×460(FPC 同域)。
 * 方向校准(BOARD_TP_SWAP_XY / MIRROR_X / MIRROR_Y)由 esp_lcd_touch 在软件里做;
 * 首板未验证, 默认全不翻转。
 */
#include "drv_touch.h"
#include "esp_lcd_touch_cst820.h"

#include <string.h>
#include "esp_log.h"
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "sdkconfig.h"
#include "board_pins.h"
#include "driver/i2c_master.h"

static const char *TAG = "drv_touch";

static esp_lcd_touch_handle_t s_tp;

esp_err_t drv_touch_start(i2c_master_bus_handle_t bus)
{
    if (s_tp != NULL) return ESP_OK;
    if (bus == NULL) return ESP_ERR_INVALID_ARG;

    /* CST820 在系统 I2C 总线上的 panel-io(地址 0x15) */
    esp_lcd_panel_io_i2c_config_t io_cfg =
        ESP_LCD_TOUCH_IO_I2C_CST820_CONFIG();
    io_cfg.scl_speed_hz = 400000;   /* osptek lvgl-port demo 同款(触摸维持 400kHz) */

    esp_lcd_panel_io_handle_t io = NULL;
    esp_err_t err = esp_lcd_new_panel_io_i2c(bus, &io_cfg, &io);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "panel io: %s", esp_err_to_name(err));
        return err;
    }

    esp_lcd_touch_config_t tp_cfg = {
        .x_max = BOARD_TP_X_MAX,
        .y_max = BOARD_TP_Y_MAX,
        .rst_gpio_num = BOARD_PIN_TP_RST,
        .int_gpio_num = BOARD_PIN_TP_INT,
        .levels = {
            .reset = 0,          /* RST 低有效复位 */
            .interrupt = 0,      /* INT 低有效(按下) */
        },
        .flags = {
            .swap_xy = BOARD_TP_SWAP_XY,
            .mirror_x = BOARD_TP_MIRROR_X,
            .mirror_y = BOARD_TP_MIRROR_Y,
        },
    };
    err = esp_lcd_touch_new_i2c_cst820(io, &tp_cfg, &s_tp);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cst820 probe failed: %s(屏模组可能无触摸批次)",
                 esp_err_to_name(err));
        esp_lcd_panel_io_del(io);
        return err;
    }
    ESP_LOGI(TAG, "cst820 up (rst=%d int=%d, swap_xy=%d mirror_x=%d mirror_y=%d)",
             BOARD_PIN_TP_RST, BOARD_PIN_TP_INT, BOARD_TP_SWAP_XY, BOARD_TP_MIRROR_X,
             BOARD_TP_MIRROR_Y);
    return ESP_OK;
}

esp_lcd_touch_handle_t drv_touch_handle(void)
{
    return s_tp;
}

esp_err_t drv_touch_sample(drv_touch_sample_t *out)
{
    if (s_tp == NULL || out == NULL) return ESP_ERR_INVALID_STATE;
    memset(out, 0, sizeof(*out));

    /* ① 读芯片: 原始坐标在 tp->data(变换前) */
    esp_err_t err = esp_lcd_touch_read_data(s_tp);
    out->err = err;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "read: %s", esp_err_to_name(err));
        return err;
    }
    portENTER_CRITICAL(&s_tp->data.lock);
    out->points = s_tp->data.points;
    if (out->points > 0) {
        out->raw_x = s_tp->data.coords[0].x;
        out->raw_y = s_tp->data.coords[0].y;
    }
    portEXIT_CRITICAL(&s_tp->data.lock);

    /* ② 经 esp_lcd_touch 的软件方向变换, 得 LVGL 看到的坐标 */
    esp_lcd_touch_point_data_t pt[1];
    uint8_t n = 0;
    bool pressed = esp_lcd_touch_get_data(s_tp, pt, &n, 1) == ESP_OK && n > 0;
    out->pressed = pressed;
    if (pressed) {
        out->x = pt[0].x;
        out->y = pt[0].y;
    }
    return ESP_OK;
}
