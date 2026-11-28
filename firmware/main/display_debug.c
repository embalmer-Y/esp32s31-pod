/*
 * display_debug.c —— 显示链路人工排查命令(CLI `disp`)
 *
 * 思路(搬自 esp-cube main/display_debug.c, 2026-11-28 首板上用来定位"只有亮光无画面"):
 * "主机侧 SPI 事务全部成功"不等于"面板显示出画面", 中间只能人眼判断。
 * 本文件绕开 LVGL 直接写面板, 按由近及远分段验证:
 *   bars/solid → 像素通路(窗口、QSPI 四线数据、字节序)   bl → 0x51 亮度命令
 *   off/on    → 28h/29h 开关显示                         cmd → 任意原始命令
 * 绘制期间停掉 LVGL 的 tick(lvgl_port_stop 只停定时器): LVGL 不再刷屏, 图案保持到
 * `disp ui`。帧缓冲按需从 PSRAM 分配、用完即还, 不占静态预算。
 * 命令封装与 esp_lcd_co5300 组件的 tx_param 一致(操作码 02h)。
 * esp-cube 里这组命令与"开机停 3 秒"由同一个调试开关控制; esp-pod 拆开: 停顿时长是
 * Kconfig ESP_POD_BOOT_BARS_HOLD_MS(默认 0), 本文件恒编译(几 KB 代码, 换来"屏不亮时
 * 不必重烧就能分段定位")。
 */
#include "display_debug.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"

#include "drv_display.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lvgl_port.h"
#include "lvgl.h"

#define DISP_DBG_H_RES        CONFIG_ESP_POD_LCD_H_RES
#define DISP_DBG_V_RES        CONFIG_ESP_POD_LCD_V_RES
#define DISP_DBG_QSPI_CMD_OP  (0x02u << 24)   /* 命令字放在 bit 8..15 */
#define DISP_DBG_MAX_PARAMS   16
#define DISP_DBG_FRAME_PX     4               /* 彩条外圈黑边框宽度 */

static void usage(void)
{
    printf("  disp bars            六色彩条 + 黑边框(直写面板, 不经 LVGL; 会停 LVGL 刷屏)\n"
           "  disp solid <hex565>  纯色: F800 红 / 07E0 绿 / 001F 蓝 / FFFF 白 / 0000 黑\n"
           "  disp bl <0-100>      亮度(写 51h) | disp off / disp on 关/开显示(28h/29h)\n"
           "  disp cmd <hex命令> [hex参数...]  原始面板命令, 如 disp cmd 3A 55\n"
           "  disp ui              恢复 LVGL 刷屏\n");
}

static bool parse_byte(const char *s, uint8_t *out)
{
    char *end = NULL;
    long v = strtol(s, &end, 16);
    if (end == s || *end != 0 || v < 0 || v > 0xFF) return false;
    *out = (uint8_t)v;
    return true;
}

/* 在 LVGL 锁内发一条面板命令: SPI 总线与 LVGL 刷屏共用, 显示命令与 LVGL 任务互斥(docs/06 §9.4) */
static esp_err_t panel_cmd(uint8_t cmd, const uint8_t *data, size_t len)
{
    esp_lcd_panel_io_handle_t io = drv_display_get_io();
    if (io == NULL) return ESP_ERR_INVALID_STATE;
    return esp_lcd_panel_io_tx_param(io, (int)(DISP_DBG_QSPI_CMD_OP | ((uint32_t)cmd << 8)),
                                     data, len);
}

static void draw_pattern(bool bars, uint16_t color565)
{
    esp_lcd_panel_handle_t panel = drv_display_get_panel();
    if (panel == NULL) {
        printf("  disp: 面板未初始化\n");
        return;
    }
    const size_t fb_bytes = (size_t)DISP_DBG_H_RES * DISP_DBG_V_RES * sizeof(uint16_t);
    uint16_t *fb = heap_caps_aligned_alloc(64, fb_bytes, MALLOC_CAP_SPIRAM);
    if (fb == NULL) {
        printf("  disp: 帧缓冲分配失败(%u 字节 PSRAM)\n", (unsigned)fb_bytes);
        return;
    }

    /* 面板按大端收 RGB565(与 LVGL 的 swap_bytes 口径一致); 边框用于判断窗口是否
     * 对齐可视区: 四周都有黑边 = 对, 某一侧缺边 = 窗口偏移不对 */
    static const uint16_t bands[] = { 0xFFFF, 0xF800, 0x07E0, 0x001F, 0x0000, 0xFFFF };
    for (int y = 0; y < DISP_DBG_V_RES; y++) {
        uint16_t c = bars ? bands[(size_t)y * 6 / DISP_DBG_V_RES] : color565;
        bool row_frame = y < DISP_DBG_FRAME_PX || y >= DISP_DBG_V_RES - DISP_DBG_FRAME_PX;
        for (int x = 0; x < DISP_DBG_H_RES; x++) {
            bool frame = row_frame || x < DISP_DBG_FRAME_PX ||
                         x >= DISP_DBG_H_RES - DISP_DBG_FRAME_PX;
            uint16_t px = frame ? 0x0000 : c;
            fb[(size_t)y * DISP_DBG_H_RES + x] = (uint16_t)((px << 8) | (px >> 8));
        }
    }

    if (!lvgl_port_lock(0)) {               /* 0 = 一直等 */
        heap_caps_free(fb);
        printf("  disp: 拿不到 LVGL 锁\n");
        return;
    }
    (void)lvgl_port_stop();                 /* 停 tick(tick 已停时返回 INVALID_STATE, 无妨) */
    esp_err_t err = esp_lcd_panel_draw_bitmap(panel, 0, 0, DISP_DBG_H_RES, DISP_DBG_V_RES, fb);
    if (err == ESP_OK) {
        /* draw_bitmap 是异步的; 随后一条命令会等队列里的事务做完(同首亮帧的做法),
         * 之后才能释放帧缓冲 */
        err = esp_lcd_panel_disp_on_off(panel, true);
    }
    lvgl_port_unlock();
    heap_caps_free(fb);
    printf("  disp %s: %s (%ux%u; LVGL 刷屏已停, disp ui 恢复)\n",
           bars ? "bars" : "solid", esp_err_to_name(err),
           (unsigned)DISP_DBG_H_RES, (unsigned)DISP_DBG_V_RES);
}

bool display_debug_cmd(const char *arg)
{
    char buf[64];
    if (arg == NULL) {
        usage();
        return true;
    }
    if (strlcpy(buf, arg, sizeof(buf)) >= sizeof(buf)) {
        printf("  disp: 参数过长\n");
        return true;
    }
    char *save = NULL;
    char *sub = strtok_r(buf, " ", &save);
    char *a1 = strtok_r(NULL, " ", &save);
    if (sub == NULL) {
        usage();
        return true;
    }

    if (strcmp(sub, "ui") == 0) {
        if (lvgl_port_lock(0)) {
            lvgl_port_resume();                    /* 恢复 tick(tick 在跑时返回 INVALID_STATE) */
            lv_obj_invalidate(lv_screen_active()); /* 整屏重画, 盖掉调试图案 */
            lvgl_port_unlock();
            printf("  disp: LVGL 刷屏已恢复\n");
        } else {
            printf("  disp: 拿不到 LVGL 锁\n");
        }
        return true;
    }
    if (strcmp(sub, "bars") == 0 || strcmp(sub, "solid") == 0) {
        bool bars = (sub[0] == 'b');
        uint16_t color = 0;
        bool ok = bars;
        if (!bars) {
            uint8_t hi = 0, lo = 0;
            char tmp[3];
            ok = a1 != NULL && strlen(a1) == 4;
            if (ok) {
                tmp[0] = a1[0];
                tmp[1] = a1[1];
                tmp[2] = 0;
                ok = parse_byte(tmp, &hi) && parse_byte(a1 + 2, &lo);
                color = (uint16_t)((hi << 8) | lo);
            }
        }
        if (!ok) {
            printf("  用法: disp solid <4位hex565>, 如 disp solid F800\n");
        } else {
            draw_pattern(bars, color);
        }
        return true;
    }
    if (strcmp(sub, "bl") == 0) {
        char *end = NULL;
        long pct = a1 != NULL ? strtol(a1, &end, 10) : -1;
        if (a1 == NULL || end == a1 || *end != 0 || pct < 0 || pct > 100) {
            printf("  用法: disp bl <0-100>\n");
            return true;
        }
        esp_err_t err = ESP_ERR_INVALID_STATE;
        if (lvgl_port_lock(0)) {
            err = drv_display_set_brightness((int)pct);
            lvgl_port_unlock();
        }
        printf("  disp bl %ld: %s\n", pct, esp_err_to_name(err));
        return true;
    }
    if (strcmp(sub, "on") == 0 || strcmp(sub, "off") == 0) {
        bool on = (sub[1] == 'n');
        esp_err_t err = ESP_ERR_INVALID_STATE;
        if (lvgl_port_lock(0)) {
            err = drv_display_sleep(!on);
            lvgl_port_unlock();
        }
        printf("  disp %s: %s\n", sub, esp_err_to_name(err));
        return true;
    }
    if (strcmp(sub, "cmd") == 0) {
        uint8_t cmd = 0;
        uint8_t data[DISP_DBG_MAX_PARAMS];
        size_t n = 0;
        bool ok = a1 != NULL && parse_byte(a1, &cmd);
        for (char *tok = ok ? strtok_r(NULL, " ", &save) : NULL; tok != NULL && ok;
             tok = strtok_r(NULL, " ", &save)) {
            ok = n < DISP_DBG_MAX_PARAMS && parse_byte(tok, &data[n]);
            if (ok) n++;
        }
        if (!ok) {
            printf("  用法: disp cmd <hex命令> [hex参数...](每项两位 hex, 最多 %d 个参数)\n",
                   DISP_DBG_MAX_PARAMS);
            return true;
        }
        esp_err_t err = ESP_ERR_INVALID_STATE;
        if (lvgl_port_lock(0)) {
            err = panel_cmd(cmd, n > 0 ? data : NULL, n);
            lvgl_port_unlock();
        }
        printf("  disp cmd %02X(%u 参数): %s\n", cmd, (unsigned)n, esp_err_to_name(err));
        return true;
    }
    usage();
    return true;
}
