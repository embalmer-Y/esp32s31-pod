/*
 * cli_service.c —— 控制台命令: 歌单(ncm)与播放器(play)(约定见 cli_internal.h)
 *
 * 函数体 2026-11-29 从 cli.c 原样搬来(架构重构批次 F), 两处例外:
 *  - 处理函数的签名统一成 void f(char *arg), 不带参数的在开头 (void)arg;
 *  - `ncm speed` 的测量部分与 `net get` 合成 cli_dl_run(在 cli_net.c), 这里只剩打印。
 * 纪律: 取地址的结果只打印结论, 地址本身不打印(带签名参数的播放地址不进日志)。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "cubecore.h"            /* cube_lib_state_word */
#include "ncm_library.h"       /* 歌单服务: 歌单快照、取地址、排障命令 */
#include "app_player.h"

#include "cli_internal.h"

/* ==================== 歌单 / 取播放地址(M3) ==================== */

static void print_songs(size_t first, size_t n)
{
    size_t count = app_ncm_lib_count();
    if (first >= count) {
        printf("  (没有第 %u 首; 库里 %u 首)\n", (unsigned)first, (unsigned)count);
        return;
    }
    if (n > count - first) n = count - first;
    for (size_t i = 0; i < n; i++) {
        const ncm_song_info_t *s = app_ncm_lib_song(first + i);
        if (s == NULL) break;              /* 载入期间数组被换掉了 */
        printf("  %4u  id %llu  %us  fee %d  %s  \"%s\" - %s\n", (unsigned)(first + i),
               (unsigned long long)s->id, (unsigned)(s->duration_ms / 1000), s->fee,
               s->playable ? "可播" : "不可播", s->name, s->artist);
    }
}

/* 向 ncm 任务要一首歌的地址并等结果(最多 wait 个 tick)。结果按歌的 id 领取: 播放器请求的结果不会被
 * 这里拿走, 反过来也不会(2026-11-29 之前是一条共用的队列)。地址本身不打印 */
static bool ask_song_url(uint64_t song_id, ncm_url_result_t *out, TickType_t wait)
{
    if (app_ncm_request_url(song_id) != ESP_OK) return false;
    TickType_t deadline = xTaskGetTickCount() + wait;
    for (;;) {
        TickType_t now = xTaskGetTickCount();
        if ((int32_t)(deadline - now) <= 0) return false;
        if (app_ncm_url_take(song_id, out)) return true;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/* 播放流走的 CDN 好不好: 取这首歌地址的前 256KB, 最多读 15 秒, 报速度 */
static void song_speed_test(const ncm_url_result_t *r)
{
    enum { WANT = 256 * 1024, LIMIT_MS = 15000 };
    static const cli_dl_cfg_t CFG = {
        .range = "bytes=0-" "262143", .limit = WANT, .limit_ms = LIMIT_MS, .rx_buf = 4096, .chunk = 8192,
    };
    cli_dl_t d;
    cli_dl_run(r->url.url, &CFG, &d);
    if (d.init_failed) {
        printf("  ncm speed: init 失败\n");
        return;
    }
    char host[48];
    const char *hp = strstr(r->url.url, "://");
    hp = (hp != NULL) ? hp + 3 : r->url.url;
    snprintf(host, sizeof(host), "%.40s", hp);
    char *slash = strchr(host, '/');
    if (slash != NULL) *slash = 0;
    printf("  ncm speed %s: %s | http %d | 建连 %d ms | 读 %u 字节用 %d ms",
           host, esp_err_to_name(d.err), d.status, d.conn_ms, (unsigned)d.got, d.read_ms);
    if (d.read_ms > 0) printf(" = %d KB/s", (int)((uint64_t)d.got * 1000 / 1024 / (unsigned)d.read_ms));
    printf("%s\n", d.got >= WANT ? " (256KB 读满)" : (d.total_ms >= LIMIT_MS ? " (到时间上限)" : " (提前结束)"));
}

static void cmd_ncm(char *arg)
{
    char hwbuf[24];
    if (arg == NULL) {
        const ncm_playlist_t *pl = app_ncm_lib_playlist();
        printf("  ncm: 歌单 %s | %u / %u 首 | 任务栈高水位 %s\n", cube_lib_state_word(app_ncm_lib_state()),
               (unsigned)app_ncm_lib_count(), pl != NULL ? (unsigned)pl->track_count : 0u,
               cli_hw_text(app_ncm_stack_high_water(), hwbuf, sizeof(hwbuf)));
        if (pl != NULL) {
            printf("  ncm: \"%s\"(id %llu)\n", pl->name, (unsigned long long)pl->id);
        }
        if (app_ncm_lib_count() != 0) print_songs(0, 5);
        printf("  用法: ncm list <起点> | ncm load | ncm unload | ncm probe <0-4> | ncm url <序号> | ncm speed <序号>\n");
    } else if (strncmp(arg, "speed", 5) == 0) {
        size_t idx = (arg[5] == ' ') ? (size_t)atoi(arg + 6) : 0;
        const ncm_song_info_t *s = app_ncm_lib_song(idx);
        if (s == NULL) {
            printf("  ncm speed: 库里没有第 %u 首\n", (unsigned)idx);
            return;
        }
        ncm_url_result_t r;
        if (!ask_song_url(s->id, &r, pdMS_TO_TICKS(60000))) {
            printf("  ncm speed: 60 秒内没有地址\n");
            return;
        }
        if (r.err != ESP_OK || !r.ok) {
            printf("  ncm speed #%u: 取不到地址(%s, code %d)\n", (unsigned)idx, esp_err_to_name(r.err),
                   r.url.code);
            return;
        }
        song_speed_test(&r);
    } else if (strcmp(arg, "load") == 0) {
        printf("  ncm load: %s\n", esp_err_to_name(app_ncm_debug(NCM_DEBUG_LOAD, 0)));
    } else if (strcmp(arg, "unload") == 0) {
        printf("  ncm unload: %s\n", esp_err_to_name(app_ncm_debug(NCM_DEBUG_UNLOAD, 0)));
    } else if (strncmp(arg, "probe", 5) == 0) {
        int step = (arg[5] == ' ') ? atoi(arg + 6) : 0;
        if (step < 0 || step > 6) {
            printf("  ncm probe: 步骤 0-6\n");
            return;
        }
        /* 探测在 ncm 任务里做, 结果看日志(tag ncm) */
        printf("  ncm probe %d: %s\n", step, esp_err_to_name(app_ncm_debug(NCM_DEBUG_PROBE, step)));
    } else if (strncmp(arg, "url", 3) == 0) {
        /* 取一首歌的地址: 结果里只有结论, 地址本身不打印(带签名参数的播放地址不进日志) */
        size_t idx = (arg[3] == ' ') ? (size_t)atoi(arg + 4) : 0;
        const ncm_song_info_t *s = app_ncm_lib_song(idx);
        if (s == NULL) {
            printf("  ncm url: 库里没有第 %u 首\n", (unsigned)idx);
            return;
        }
        ncm_url_result_t r;
        if (!ask_song_url(s->id, &r, pdMS_TO_TICKS(60000))) {
            printf("  ncm url: 60 秒内没有结果\n");
            return;
        }
        char host[48];
        const char *hp = strstr(r.url.url, "://");
        hp = (hp != NULL) ? hp + 3 : r.url.url;
        snprintf(host, sizeof(host), "%.40s", hp);
        char *slash = strchr(host, '/');
        if (slash != NULL) *slash = 0;
        printf("  ncm url #%u (id %llu): 请求 %s | %s | code %d | %s %s br %d | %u 字节 | %s | 主机 %s\n",
               (unsigned)idx, (unsigned long long)r.song_id, esp_err_to_name(r.err),
               r.ok ? "可播" : "播不了", r.url.code, r.url.type, r.url.level, r.url.br,
               (unsigned)r.url.size, r.url.trial ? "只是试听片段" : "完整", r.ok ? host : "-");
    } else if (strncmp(arg, "list", 4) == 0) {
        print_songs((arg[4] == ' ') ? (size_t)atoi(arg + 5) : 0, 20);
    } else if (strncmp(arg, "fake", 4) == 0) {
        int n = (arg[4] == ' ') ? atoi(arg + 5) : 30;
        printf("  ncm fake %d: %s(编造的歌, 调界面用)\n", n, esp_err_to_name(app_ncm_debug(NCM_DEBUG_FAKE, n)));
    } else {
        printf("  ncm: 不认识(%s)\n", arg);
    }
}

/* ==================== 播放器(M3) ==================== */

static void cmd_play(char *arg)
{
    if (arg == NULL) {
        static const char *const st[] = { "停着", "取地址 / 连接中", "播放中", "暂停" };
        cube_player_state_t s = app_player_state();
        unsigned hw = app_player_stack_high_water();
        char hwbuf[24];
        printf("  play: %s | 当前第 %d 首, %lu / %lu 毫秒 | 任务栈高水位 %s\n",
               (unsigned)s < 4 ? st[s] : "?", (int)app_player_index(), (unsigned long)app_player_position_ms(),
               (unsigned long)app_player_duration_ms(), cli_hw_text(hw, hwbuf, sizeof(hwbuf)));
        {
            app_player_diag_t d;
            app_player_diag(&d);
            printf("  play 诊断: 混音器断粮 %lu 次 | 本首认不出的帧 %lu 处", (unsigned long)d.underruns,
                   (unsigned long)d.bad_frames);
            for (int i = 0; i < d.bad_pos_n && i < 8; i++) printf(" @%llu", (unsigned long long)d.bad_pos[i]);
            printf("\n");
            printf("  play 诊断: 码流 %ld Hz%s | 本首已收 %lu 字节, 解到第 %llu 字节 | 混音器里 %lu ms\n",
                   (long)d.rate_hz, d.resampled ? "(线性插值重采样到 48k)" : "", (unsigned long)d.rx_bytes,
                   (unsigned long long)d.dec_bytes,
                   (unsigned long)d.mixer_ms);
            printf("  play 诊断: 网络环里 %lu 字节(当前首 %lu) | 读取 %lu 次(一次 %lu ~ %lu 字节)\n",
                   (unsigned long)d.ring_bytes, (unsigned long)d.ring_cur_bytes, (unsigned long)d.reads,
                   (unsigned long)d.read_min, (unsigned long)d.read_max);
            {
                static const char *const pf[] = { "没有", "取地址", "地址到手", "下载中", "收完" };
                printf("  play 诊断: 这一首 %lu 字节%s, 估计还剩 %ld ms | 淡出增益 %d/32767 | 下一首: %s",
                       (unsigned long)d.file_size, d.file_size != 0 ? "" : "(服务器没给大小)",
                       (long)d.rem_ms, (int)d.fade_q15,
                       d.pf_state < 5 ? pf[d.pf_state] : "?");
                if (d.pf_state != 0 && d.pf_index >= 0) {
                    printf("(第 %ld 首, 已收 %lu 字节)", (long)d.pf_index, (unsigned long)d.pf_rx);
                }
                printf("\n");
            }
            if (d.bad_frames != 0) {
                app_player_bad_evt_t ev[APP_PLAYER_BAD_EVT_MAX];
                int n = app_player_bad_events(ev, APP_PLAYER_BAD_EVT_MAX);
                printf("  play 诊断: 失败现场(共 %d 条):\n", n);
                for (int i = 0; i < n; i++) {
                    printf("    #%d 文件位置 %lu: rc %ld, 消耗 %lu, 帧长 %ld, 比特池 %ld→%ld, 交给解码器 %lu 字节, 环里 %lu, 帧头 %02x%02x%02x%02x 其后 %02x%02x%02x%02x\n",
                           i, (unsigned long)ev[i].file_pos, (long)ev[i].rc, (unsigned long)ev[i].consumed,
                           (long)ev[i].frame_bytes, (long)ev[i].reserv_before, (long)ev[i].reserv_after,
                           (unsigned long)ev[i].pending_len, (unsigned long)ev[i].ring_used,
                           ev[i].hdr[0], ev[i].hdr[1], ev[i].hdr[2], ev[i].hdr[3],
                           ev[i].next[0], ev[i].next[1], ev[i].next[2], ev[i].next[3]);
                }
            }
        }
        printf("  用法: play <序号> 从这一首开始播 | play pause / next / prev / stop | play drop 模拟断线\n");
        printf("        play predict on|off   off = 假装算不出还剩多久(不预取、不做长淡出, 走原来的切歌路)\n");
        printf("        play rec on|off       on = 每次淡出开始时自动录 10 秒混音器的输出(之后用 rec get 取)\n");
    } else if (strcmp(arg, "pause") == 0) {
        app_player_toggle();
        printf("  play pause: 已请求(播放中 → 暂停; 暂停中 → 续播)\n");
    } else if (strcmp(arg, "next") == 0) {
        app_player_next();
        printf("  play next: 已请求\n");
    } else if (strcmp(arg, "prev") == 0) {
        app_player_prev();
        printf("  play prev: 已请求\n");
    } else if (strcmp(arg, "stop") == 0) {
        app_player_stop();
        printf("  play stop: 已请求\n");
    } else if (strcmp(arg, "drop") == 0) {
        app_player_debug(APP_PLAYER_DEBUG_DROP, 0);
        printf("  play drop: 下一圈循环假装断线(验证续播, 看日志)\n");
    } else if (strcmp(arg, "predict on") == 0 || strcmp(arg, "predict off") == 0) {
        int on = (arg[8] == 'o' && arg[9] == 'n');
        app_player_debug(APP_PLAYER_DEBUG_NO_PREDICT, on ? 0 : 1);
        printf("  play predict %s: %s\n", on ? "on" : "off",
               on ? "又按'还剩多久'预取下一首、淡出了" : "假装算不出还剩多久: 不预取、不做长淡出");
    } else if (strcmp(arg, "rec on") == 0 || strcmp(arg, "rec off") == 0) {
        int on = (arg[4] == 'o' && arg[5] == 'n');
        app_player_debug(APP_PLAYER_DEBUG_FADE_REC, on ? 1 : 0);
        printf("  play rec %s: %s\n", on ? "on" : "off",
               on ? "每次淡出开始时自动录 10 秒(录完用 rec get 取回)" : "关了");
    } else if (strcmp(arg, "grab on") == 0 || strcmp(arg, "grab off") == 0) {
        int on = (arg[5] == 'o' && arg[6] == 'n');
        app_player_debug(APP_PLAYER_DEBUG_GRAB, on ? 1 : 0);
        printf("  play grab %s: %s\n", on ? "on" : "off",
               on ? "之后每一首开始下载时留下开头的 96KB(用 pgrab 取回; 不用的时候不占内存)" : "关了");
    } else {
        char *end = NULL;
        long idx = strtol(arg, &end, 10);
        if (end == NULL || *end != 0 || idx < 0) {
            printf("  play: 不认识(%s)\n", arg);
            return;
        }
        printf("  play %ld: %s\n", idx, esp_err_to_name(app_player_play((int32_t)idx)));
    }
}

/* ==================== 命令表 ==================== */

const cli_cmd_t cli_service_cmds[] = {
    CLI_CMD("ncm", NULL, "喜欢的音乐: 状态与前 5 首", cmd_ncm),
    CLI_SUB("ncm", "list <起点>", "再列 20 首"),
    CLI_SUB("ncm", "load | unload", "重载 / 丢掉"),
    CLI_SUB("ncm", "probe <0-6>",
            "探测接口形态(0 全部 / 1 歌单列表 / 2 歌单详情 / 3 歌曲详情 / 4 取址 / 5 喜欢列表), 看日志" CLI_CONT
            "| probe 6 喜欢列表与歌单详情两种拿法的顺序对比"),
    CLI_SUB("ncm", "url <序号>", "取这一首的播放地址(只打印结论, 不打印地址)"),
    CLI_SUB("ncm", "speed <序号>", "读前 256KB 测播放流速度"),
    CLI_CMD("play", NULL, "播放器状态与诊断", cmd_play),
    CLI_SUB("play", "<序号>", "从这一首开始播"),
    CLI_SUB("play", "pause | next | prev | stop", "暂停 / 续播; 下一首; 上一首; 停"),
    CLI_SUB("play", "drop", "模拟断线(验证续播, 看日志)"),
    CLI_SUB("play", "predict on|off", "off = 不预取、不做长淡出(走原来的切歌路)"),
    CLI_SUB("play", "rec on|off", "on = 每次淡出开始时自动录 10 秒混音器的输出(之后用 rec get 取)"),
    CLI_SUB("play", "grab on|off", "打开排障抓取: 每首开头留 96KB, 用 pgrab 取"),
    CLI_END
};
