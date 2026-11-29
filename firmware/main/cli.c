/*
 * cli.c —— USB 控制台内核(L5 排障入口)
 *
 * 搬自 esp-cube main/cli.c(2026-11-28), 大幅裁剪: 只留排障需要的命令。输入通道只保留
 * USB-Serial/JTAG —— Pod 只引出 USB, 没有 UART 探针, 这是唯一的命令输入口(控制台 TX
 * 保持 esp_stdio 默认直写路径, 不装 UART 驱动: esp-cube 实测 uart_vfs_dev_use_driver
 * 在 IDF6 控制台上会 vfprintf 递归爆栈)。
 *
 * 本文件只有内核: 行装配、任务、按命令表分发。命令本身在各自的文件里, 登记在同一张命令表上
 * (约定见 cli_internal.h): cli_board.c  cli_net.c  cli_service.c  cli_capture.c。
 * `help` 的输出由命令表生成 —— 加命令只改那张表。(2026-11-29 之前 help 是手写的一大段, 加命令时漏改过;
 * 文件头还另抄过一份命令清单, 后来也和 help 漂移了。)
 *
 * 纪律: 任何命令不得输出 cookie、WiFi 密码、带签名参数的播放地址。
 */
#include "cli.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/usb_serial_jtag.h"
#include "esp_log.h"
#include "esp_system.h"

#include "cube_tasks.h"
#include "cli_internal.h"

static const char *TAG = "cli";

#define CLI_LINE_MAX    160

/* ==================== 命令表 ==================== */

static void cli_help(char *arg);
static void cmd_reboot(char *arg);

/* 内核自己的两条; 四个领域的表在各自的文件里。数组顺序 = help 的输出顺序 */
static const cli_cmd_t s_kernel_cmds[] = {
    CLI_CMD("help", NULL, "查看命令", cli_help),
    CLI_CMD("reboot", NULL, "软复位", cmd_reboot),
    CLI_END
};

static const cli_cmd_t *const s_tables[] = {
    cli_board_cmds, cli_net_cmds, cli_service_cmds, cli_capture_cmds, s_kernel_cmds,
};

static const cli_cmd_t *find_cmd(const char *name)
{
    for (size_t t = 0; t < sizeof(s_tables) / sizeof(s_tables[0]); t++) {
        for (const cli_cmd_t *c = s_tables[t]; c->name != NULL; c++) {
            if (c->fn != NULL && strcmp(c->name, name) == 0) return c;
        }
    }
    return NULL;
}

/* 每条命令一行: 两格 + 名字和参数(不足 16 列补齐, 超了就空两格)+ 说明 */
static void cli_help(char *arg)
{
    (void)arg;
    for (size_t t = 0; t < sizeof(s_tables) / sizeof(s_tables[0]); t++) {
        for (const cli_cmd_t *c = s_tables[t]; c->name != NULL; c++) {
            char head[64];
            snprintf(head, sizeof(head), "%s%s%s", c->name, c->args != NULL ? " " : "",
                     c->args != NULL ? c->args : "");
            int w = (int)strlen(head);
            printf("  %s%*s%s\n", head, w < 16 ? 16 - w : 2, "", c->help);
        }
    }
}

static void cmd_reboot(char *arg)
{
    (void)arg;
    printf("  rebooting...\n");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
}

/* ==================== 命令分发 ==================== */

static void handle_line(char *line)
{
    char *sp = strchr(line, ' ');
    char *arg = NULL;
    if (sp != NULL) {
        *sp = 0;
        arg = sp + 1;
        while (*arg == ' ') arg++;
    }
    const cli_cmd_t *c = find_cmd(line);
    if (c != NULL) {
        c->fn(arg);
    } else {
        printf("  未知命令(%s), help 查看\n", line);
    }
    fflush(stdout);
}

/* 行装配状态机 */
static char s_line[CLI_LINE_MAX];
static int s_len;

static void cli_char(uint8_t ch)
{
    if (ch == '\r' || ch == '\n') {
        printf("\r\n");
        if (s_len > 0) {
            s_line[s_len] = 0;
            s_len = 0;
            handle_line(s_line);
        }
    } else if (ch == 0x08 || ch == 0x7f) {      /* 退格 */
        if (s_len > 0) {
            s_len--;
            printf("\b \b");
        }
    } else if (s_len == 0 && (ch & 0x80)) {
        /* 行首噪声字节(esp-cube 实测 0xFF: 主机打开串口的 DTR 切换毛刺)—— 命令恒以
         * ASCII 开头, 直接丢弃; 行中 UTF-8 不受影响 */
    } else if (s_len < CLI_LINE_MAX - 1 && ch >= 0x20 && ch != 0x7f) {
        s_line[s_len++] = (char)ch;
        putchar(ch);                        /* 本地回显 */
        fflush(stdout);
    }
}

static void cli_task(void *arg)
{
    (void)arg;
    const usb_serial_jtag_driver_config_t usj_cfg =
        USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    if (usb_serial_jtag_driver_install((usb_serial_jtag_driver_config_t *)&usj_cfg) != ESP_OK) {
        ESP_LOGE(TAG, "usb-serial/jtag driver install failed: no console input");
        vTaskDelete(NULL);
        return;
    }

    printf("\r\n=== esp-pod CLI(help 查看命令) ===\r\n");
    for (;;) {
        uint8_t ub[32];
        int m = usb_serial_jtag_read_bytes(ub, sizeof(ub), pdMS_TO_TICKS(100));
        for (int i = 0; i < m; i++) {
            cli_char(ub[i]);
        }
    }
}

esp_err_t cli_start(void)
{
    /* 栈预分配: 控制台是排障通道, 链接期占位(运行期分配失败曾致 esp-cube 无控制台)。
     * RTCRAM 定置(非 DMA/非实时栈入 LP SRAM, 释放 HP DRAM): esp-cube v6.1 板上实证。 */
    static StaticTask_t s_cli_tcb;
    static StackType_t s_cli_stack[CUBE_TASK_CLI_STACK / sizeof(StackType_t)]
        __attribute__((section(".rtc.bss")));
    TaskHandle_t h = xTaskCreateStatic(cli_task, CUBE_TASK_CLI_NAME,
                                       CUBE_TASK_CLI_STACK, NULL,
                                       CUBE_TASK_CLI_PRIO,
                                       s_cli_stack, &s_cli_tcb);
    return h != NULL ? ESP_OK : ESP_FAIL;
}
