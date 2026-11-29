/*
 * cli_internal.h —— 控制台的内部约定(装配层 main/ 内部; 2026-11-29 架构重构批次 F 随拆分建立)
 *
 * 控制台原来是 1378 行的一个文件, 自带 HTTP、socket 探测、base64 传输、快照、控件树。现在分成:
 *   cli.c            内核: 行装配、任务、按命令表分发、help(由表生成)
 *   cli_xfer.c       数据块经 USB 送出(截屏 / 录音 / 抓取共用)
 *   cli_board.c      命令: 内存与任务、电池、RTC、按键、触摸、音频、亮度、显示直写、SD 卡
 *   cli_net.c        命令: 配网、页面、网络(链路 / 分段计时 / 下载测速)、扫描、登录态
 *   cli_service.c    命令: 歌单(ncm)、播放器(play)
 *   cli_capture.c    命令: 截屏、控件树、录混音器输出、抓压缩数据、注入触摸
 * 给装配层外部的入口只有 cli.h(cli_start)。
 *
 * 纪律(对每个命令文件都成立): 任何命令不得输出 cookie、WiFi 密码、带签名参数的播放地址。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==================== 命令表 ==================== */

/* 一条命令: 敲 name、后面跟参数 arg(命令行里名字之后的全部内容, 没有就是 NULL) → 调 fn(arg)。
 * help 的输出也来自这张表: 每条一行"名字 参数  说明" */
typedef struct {
    const char *name;      /* 命令名 */
    const char *args;      /* 参数写法(给 help 看的; NULL = 不带参数) */
    const char *help;      /* 说明。换行 "\n" 之后的续行由这一条自己带缩进(18 列) */
    void (*fn)(char *arg); /* 处理函数; NULL = 这一条只给 help 补充同一命令的子命令说明, 不参与分发 */
} cli_cmd_t;

/* 可执行的命令 */
#define CLI_CMD(n, a, h, f) { .name = (n), .args = (a), .help = (h), .fn = (f) }
/* 只给 help 用的补充条目: 同一个命令的某个子命令 / 用法(name 必须已在前面登记过可执行的一条) */
#define CLI_SUB(n, a, h)    { .name = (n), .args = (a), .help = (h), .fn = NULL }
/* 表的结尾 */
#define CLI_END             { 0 }
/* help 里续行的开头: 与第一行的说明对齐(2 格 + 16 列的名字区) */
#define CLI_CONT            "\n" "                  "

/* 各领域的命令表(都以上面的 CLI_END 结尾) */
extern const cli_cmd_t cli_board_cmds[];
extern const cli_cmd_t cli_net_cmds[];
extern const cli_cmd_t cli_service_cmds[];
extern const cli_cmd_t cli_capture_cmds[];

/* ==================== cli_board.c 提供的小工具 ==================== */

/* 任务栈高水位 → 文字: 0xFFFFFFFF = 这个任务还没动过("还没动过"), 否则 "<n> bytes" */
const char *cli_hw_text(unsigned hw, char *buf, size_t cap);

/* SD 卡读写自检(main/sd_bench.c; `sdtest [MB]`): 写 MB 级校验文件后分别读进内部内存与 PSRAM 核对
 * (缓冲前后带哨兵区), 用于实测 S31 SDMMC 的 DMA 越界风险 */
void sd_bench_run(int mb);

/* ==================== cli_xfer.c: 数据块经 USB 送出 ====================
 * 截屏 / 录音 / 抓取共用。调用顺序: cli_xfer_begin → cli_xfer_data(若干次) → cli_xfer_end。输出三部分:
 *   "<标签>-BEGIN <说明>"、base64 的数据行(每行自足, 中途夹进日志只丢那一小段)、"<标签>-END <校验和>"
 * (全部字节之和的低 16 位)。传输期间日志关掉(电脑端的 tools/s31pod_console.py 按这三部分收)。 */
void cli_xfer_begin(const char *tag, const char *info);
void cli_xfer_data(const void *p, size_t n);
void cli_xfer_end(const char *tag);
/* 这一次传输里没发出去的字节数(驱动的发送缓冲写不进; 0 = 全发出去了) */
uint32_t cli_xfer_lost(void);
/* 发送缓冲(PSRAM, 懒分配)拿得到吗: 传大块之前先问一句, 拿不到就能给调用方一句明白话 */
bool cli_xfer_ready(void);

/* ==================== cli_net.c: 下载测速 ====================
 * 下载一个地址, 只丢掉内容、不存不打, 分阶段计时。命令 `net get`(整段下载)与 `ncm speed`(只读前 256KB、
 * 15 秒上限)共用这一份测量, 各自只管怎么打印。不带任何登录信息。 */
typedef struct {
    const char *range;     /* Range 请求头的值; NULL = 不设(整段下载) */
    size_t     limit;      /* 读够这么多字节就停; 0 = 不限 */
    int        limit_ms;   /* 从开始建连算起最多花这么多毫秒(含建连); 0 = 不限 */
    int        rx_buf;     /* esp_http_client 的接收缓冲 */
    int        tx_buf;     /* ……发送缓冲; 0 = 库的默认值 */
    size_t     chunk;      /* 每次读多少 */
} cli_dl_cfg_t;

typedef struct {
    bool     init_failed;  /* esp_http_client_init 就失败了(下面的字段都没有意义) */
    esp_err_t err;         /* 建连或收响应头的结果 */
    int      status;       /* HTTP 状态码 */
    /* 各阶段耗时(毫秒)。前三个给 `net get` 的输出用, 后三个给 `ncm speed` 的输出用 */
    int      open_ms;      /* 建客户端 + 建连 */
    int      hdr_ms;       /* 等响应头 */
    int      body_ms;      /* 读响应体 */
    int      conn_ms;      /* 建连 + 等响应头(不含建客户端) */
    int      read_ms;      /* 从响应头到收拾完(读响应体 + 释放) */
    int      total_ms;     /* 从开始建连到收拾完 */
    size_t   got;          /* 读到多少字节 */
    bool     complete;     /* 服务器给的数据收全了 */
    bool     limit_hit;    /* 读够了 limit 字节 */
} cli_dl_t;

void cli_dl_run(const char *url, const cli_dl_cfg_t *cfg, cli_dl_t *out);

#ifdef __cplusplus
}
#endif
