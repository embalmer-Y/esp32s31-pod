/*
 * drv_display_qspi.c —— CO5300 QSPI AMOLED 驱动实现(S31 Pod)
 *
 * 搬自 esp-cube 工作区 drv_display/drv_display_qspi.c(2026-11-28), 只保留 Pod 内置屏
 * 这一条路径。要点:
 *   1. QSPI 4-line 面板: esp_lcd_panel_io_spi_config 由 CO5300 组件提供的
 *      CO5300_PANEL_IO_QSPI_CONFIG 宏构造(dc 引脚不存在, 命令/数据通过 QSPI 特定时序);
 *   2. 面板窗口坐标必须【偶数对齐】(CO5300 硬约束)—— LVGL 全帧双缓冲, 刷新区域恒为
 *      整屏(0..459), 天然满足对齐; 后续切部分刷新时需在 flush 前对齐;
 *   3. 亮度走寄存器 0x51(0-100), 无 PWM 背光。
 *
 * 初始化序列只有一张表: 原厂固件口径(见 s_stock_init)。esp-cube 里另有一张"鱼鹰模组
 * 例程"表(SLPOUT 在最前), 在 Pod 上用户目视只有亮光无画面, 本项目不搬。
 *
 * ⚠ 线程约定(esp-cube 首板教训, docs/06 §9.4): LVGL 任务启动之后, 任何在本驱动之外
 * 直接操作面板的调用(亮度、休眠、发命令)都必须持 lvgl_port_lock —— 刷屏与这些命令
 * 共用同一条 SPI 总线, 不加锁并发会撞坏 esp_lcd 面板 IO 的在途事务记账(重启循环)。
 * 本驱动不知道 LVGL, 加锁是调用方的责任。
 */
#include "drv_display.h"

#include <limits.h>
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_co5300.h"          /* espressif/esp_lcd_co5300 组件 */
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/spi_master.h"
#include "sdkconfig.h"
#include "board_pins.h"
#include "esp_log.h"

static const char *TAG = "drv_display";

static esp_lcd_panel_io_handle_t s_io = NULL;
static esp_lcd_panel_handle_t s_panel = NULL;

/* Pod 内置屏: 原厂固件口径(2026-11-28 自板上原厂 app 反汇编读出的 10 条, 即该 app 实际
 * 下发的命令与参数)。顺序: 睡眠态先写完接口/显示配置与窗口, 最后才 SLPOUT(等 120ms)
 * → DISPON(乐鑫组件自带的默认序列也是这个顺序)。
 *   - 原厂在 C4h 之后还发 35h(TE 输出开)供 TE 同步刷屏 —— 本固件不同步 TE, 不发;
 *   - 原厂不发 58h。
 * 窗口 = 可视区在 GRAM 中的位置(X 偏移 10), 与每次 draw 重设的一致。
 *
 * 验证状态(如实): esp-cube 里用本表的镜像, 经 VBUS 电压旁证像素通路、亮度、LVGL 刷屏
 * 三项均通, 用户目视"彩条 → 启动动画"正常 —— 但那个镜像带着"开机停 3 秒"的调试开关
 * (Kconfig DISPLAY_DEBUG)。【不带停顿的启动在 esp-cube 里没有验证过】, 是 esp-pod M0
 * 的重点; 停顿时长做成了 Kconfig ESP_POD_BOOT_BARS_HOLD_MS, 不亮时先把它调回 3000
 * 重编, 即可区分"停顿是不是必要条件"。
 * 另: 旧模组例程表在 Pod 上为什么失效没有查清(软复位后重放也能点亮), 见 esp-cube
 * docs/19 §55.39。 */
static const co5300_lcd_init_cmd_t s_stock_init[] = {
    {0xFE, (const uint8_t[]){0x00}, 1, 0},   /* 命令页 0 */
    {0xC4, (const uint8_t[]){0x80}, 1, 0},   /* QSPI 四线数据通路 */
    {0x3A, (const uint8_t[]){0x55}, 1, 0},   /* RGB565 */
    {0x53, (const uint8_t[]){0x20}, 1, 0},   /* 显控开 */
    {0x51, (const uint8_t[]){0x00}, 1, 0},   /* 亮度 0: 首帧画出后再设 */
    {0x63, (const uint8_t[]){0xFF}, 1, 0},
    {0x2A, (const uint8_t[]){0x00, 0x0A, 0x01, 0xD5}, 4, 0},   /* CASET 10..469 */
    {0x2B, (const uint8_t[]){0x00, 0x00, 0x01, 0xCB}, 4, 0},   /* PASET 0..459 */
    {0x11, NULL, 0, 120},                    /* SLPOUT */
    {0x29, NULL, 0, 20},                     /* DISPON */
};

esp_err_t drv_display_init(const drv_display_cfg_t *cfg)
{
    if (s_panel != NULL) {
        return ESP_OK;                  /* 幂等 */
    }
    ESP_RETURN_ON_FALSE(cfg != NULL, ESP_ERR_INVALID_ARG, TAG, "cfg is NULL");
    ESP_RETURN_ON_FALSE(cfg->h_res > 0 && cfg->h_res <= INT_MAX / 8 &&
                        cfg->h_res % 2 == 0 && cfg->v_res > 0 &&
                        cfg->v_res % 2 == 0 && cfg->pixel_clock_hz > 0 &&
                        (size_t)cfg->h_res <= SIZE_MAX / (size_t)cfg->v_res / sizeof(uint16_t),
                        ESP_ERR_INVALID_ARG, TAG, "invalid or unaligned display dimensions or clock");

    esp_err_t ret = ESP_OK;
    bool bus_initialized = false;
    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_handle_t panel = NULL;
    uint16_t *test_fb = NULL;

#if defined(BOARD_PIN_LCD_VCI_EN) && BOARD_PIN_LCD_VCI_EN >= 0
    /* ---- 0. AMOLED 供电使能(鱼鹰 S31 Pod, 厂商硬件说明 §2) ----
     * 排线侧 10K 上拉 → 复位重启后 VCI 不会自动断电, 须显式拉低 10ms 再拉高,
     * 等 120ms 后才做复位与控制器初始化 */
    const gpio_config_t vci_cfg = {
        .pin_bit_mask = 1ULL << BOARD_PIN_LCD_VCI_EN,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_GOTO_ON_ERROR(gpio_config(&vci_cfg), err, TAG, "configure VCI_EN GPIO");
    ESP_GOTO_ON_ERROR(gpio_set_level(BOARD_PIN_LCD_VCI_EN, 0), err, TAG, "VCI_EN low");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_GOTO_ON_ERROR(gpio_set_level(BOARD_PIN_LCD_VCI_EN, 1), err, TAG, "VCI_EN high");
    vTaskDelay(pdMS_TO_TICKS(120));
#endif

    /* ---- 1. RST GPIO 初始化 ----
     * 先把输出寄存器置 1 再切输出: 引脚变成输出的瞬间就是释放电平, 不会先毛刺一下
     * 低电平(面板复位脚一低即复位); 真正的复位脉冲由 esp_lcd_panel_reset 给 */
    ESP_GOTO_ON_ERROR(gpio_set_level(BOARD_PIN_LCD_RST, 1), err, TAG, "preset reset GPIO level");
    const gpio_config_t rst_cfg = {
        .pin_bit_mask = 1ULL << BOARD_PIN_LCD_RST,
        .mode = GPIO_MODE_OUTPUT,       /* 推挽(首亮期比开漏驱动更可靠) */
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_GOTO_ON_ERROR(gpio_config(&rst_cfg), err, TAG, "configure reset GPIO");
    ESP_GOTO_ON_ERROR(gpio_set_level(BOARD_PIN_LCD_RST, 1), err, TAG, "release reset GPIO");

    /* ---- 2. SPI 总线 + QSPI 面板 IO ---- */
    spi_bus_config_t bus_cfg = CO5300_PANEL_BUS_QSPI_CONFIG(
            BOARD_PIN_LCD_CLK, BOARD_PIN_LCD_D0, BOARD_PIN_LCD_D1,
            BOARD_PIN_LCD_D2, BOARD_PIN_LCD_D3,
            cfg->h_res * 8);                /* 约 4 行 RGB565, IDF 按 DMA 描述符取整 */
    ESP_GOTO_ON_ERROR(spi_bus_initialize(BOARD_LCD_HOST, &bus_cfg, SPI_DMA_CH_AUTO),
                      err, TAG, "spi bus init");
    bus_initialized = true;

    esp_lcd_panel_io_spi_config_t io_cfg = CO5300_PANEL_IO_QSPI_CONFIG(
            BOARD_PIN_LCD_CS, NULL, NULL);
    io_cfg.pclk_hz = cfg->pixel_clock_hz;
    /* PSRAM 缓冲优先直接 DMA; 不满足对齐要求时 IDF 仍可能分配临时缓冲。 */
    io_cfg.flags.psram_dma_direct = 1;
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BOARD_LCD_HOST,
                                               &io_cfg, &io), err, TAG, "new panel IO failed");

    /* ---- 3. 面板驱动对象 ---- */
    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = BOARD_PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,           /* RGB565 */
    };
    static co5300_vendor_config_t vendor_cfg = {
        .init_cmds = s_stock_init,
        .init_cmds_size = sizeof(s_stock_init) / sizeof(s_stock_init[0]),
        .flags.use_qspi_interface = 1,
    };
    panel_cfg.vendor_config = &vendor_cfg;
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_co5300(io, &panel_cfg, &panel),
                      err, TAG, "new co5300 panel failed");

    ESP_GOTO_ON_ERROR(esp_lcd_panel_reset(panel), err, TAG, "panel reset");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_init(panel), err, TAG, "panel init");
    ESP_LOGI(TAG, "init sequence: stock order, config before sleep-out (%u commands)",
             (unsigned)vendor_cfg.init_cmds_size);
    ESP_GOTO_ON_ERROR(esp_lcd_panel_set_gap(panel, BOARD_LCD_X_GAP, BOARD_LCD_Y_GAP),
                      err, TAG, "panel gap");

    /* ---- 4. 首亮测试帧: 白/红/绿/蓝/黑/白 ----
     * 开机瞬间会闪一下彩条, 随后被 LVGL 第一帧覆盖。它是像素通路的第一手证据(也是
     * 用 VBUS 电压旁证"面板是否真点亮"的时机), 所以骨架期保留; 产品化时换成黑屏或
     * Logo(留账 docs/开发台账)。 */
    size_t fb_bytes = (size_t)cfg->h_res * cfg->v_res * sizeof(uint16_t);
    test_fb = heap_caps_aligned_alloc(64, fb_bytes, MALLOC_CAP_SPIRAM);
    if (test_fb != NULL) {
        static const uint16_t bands[] = {
            0xFFFF, 0xF800, 0x07E0, 0x001F, 0x0000, 0xFFFF,
        };
        for (int y = 0; y < cfg->v_res; y++) {
            size_t band = (size_t)((int64_t)y * 6 / cfg->v_res);
            uint16_t color = bands[band];
            uint16_t wire_color = (uint16_t)((color << 8) | (color >> 8));
            for (int x = 0; x < cfg->h_res; x++) {
                test_fb[(size_t)y * cfg->h_res + x] = wire_color;
            }
        }
        ESP_GOTO_ON_ERROR(esp_lcd_panel_draw_bitmap(panel, 0, 0, cfg->h_res, cfg->v_res,
                                                   test_fb), err, TAG, "first-light draw");
    } else {
        ESP_LOGW(TAG, "test frame alloc fail (%u bytes)", (unsigned)fb_bytes);
    }

    /* 显示开启命令会等待先前的异步彩条传输完成, 再释放帧缓冲。 */
    ESP_GOTO_ON_ERROR(esp_lcd_panel_disp_on_off(panel, true), err, TAG, "panel display on");
    ESP_GOTO_ON_ERROR(esp_lcd_panel_co5300_set_brightness(panel, CONFIG_ESP_POD_LCD_BRIGHTNESS),
                      err, TAG, "panel brightness");
    ESP_LOGI(TAG, "panel brightness %d%%: ok", CONFIG_ESP_POD_LCD_BRIGHTNESS);
    if (test_fb != NULL) {
        ESP_LOGI(TAG, "first-light color bars: transferred (%dx%d)", cfg->h_res, cfg->v_res);
#if CONFIG_ESP_POD_BOOT_BARS_HOLD_MS > 0
        /* 首亮观察窗(仅调试): esp-cube 最后一个验证能显示的镜像在这里停 3 秒。 */
        vTaskDelay(pdMS_TO_TICKS(CONFIG_ESP_POD_BOOT_BARS_HOLD_MS));
#endif
        heap_caps_free(test_fb);
        test_fb = NULL;
    }

    s_io = io;
    s_panel = panel;
    ESP_LOGI(TAG, "CO5300 QSPI AMOLED ready: %dx%d @%dHz",
             cfg->h_res, cfg->v_res, cfg->pixel_clock_hz);
    return ESP_OK;

err:
    if (panel != NULL) {
        esp_err_t cleanup_err = esp_lcd_panel_del(panel);
        if (cleanup_err != ESP_OK) {
            ESP_LOGE(TAG, "panel cleanup failed: %s", esp_err_to_name(cleanup_err));
        }
    }
    if (io != NULL) {
        esp_err_t cleanup_err = esp_lcd_panel_io_del(io);
        if (cleanup_err != ESP_OK) {
            ESP_LOGE(TAG, "panel IO cleanup failed; retaining DMA buffer and SPI bus: %s",
                     esp_err_to_name(cleanup_err));
            return ret;
        }
    }
    if (test_fb != NULL) {
        heap_caps_free(test_fb);
    }
    if (bus_initialized) {
        esp_err_t cleanup_err = spi_bus_free(BOARD_LCD_HOST);
        if (cleanup_err != ESP_OK) {
            ESP_LOGE(TAG, "SPI bus cleanup failed: %s", esp_err_to_name(cleanup_err));
        }
    }
    return ret;
}

esp_lcd_panel_io_handle_t drv_display_get_io(void)
{
    return s_io;
}

esp_lcd_panel_handle_t drv_display_get_panel(void)
{
    return s_panel;
}

esp_err_t drv_display_set_brightness(int percent)
{
    ESP_RETURN_ON_FALSE(s_panel != NULL, ESP_ERR_INVALID_STATE, TAG, "panel not initialized");
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    return esp_lcd_panel_co5300_set_brightness(s_panel, (uint8_t)percent);
}

esp_err_t drv_display_sleep(bool sleep)
{
    ESP_RETURN_ON_FALSE(s_panel != NULL, ESP_ERR_INVALID_STATE, TAG, "panel not initialized");
    return esp_lcd_panel_disp_on_off(s_panel, !sleep);
}
