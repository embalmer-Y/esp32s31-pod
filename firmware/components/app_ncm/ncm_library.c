/*
 * ncm_library.c —— 歌单缓存 + ncm 任务 + 应答取地址(公开接口见 ncm_library.h;
 * 2026-11-29 架构重构批次 C 从 app_ncm.c 拆出)
 *
 * 验证状态(如实): 载入、边载入边显示、应答取地址是 2026-11-28 起板上一直在用的路径(docs/开发台账.md
 * 批次 M3、M3-续)。2026-11-29 拆分时改了三处接口行为, 都记在台账里: 取地址的结果按歌的 id 领取、
 * 置灰改由 ncm 任务做、每批取多少首与选域名的规则挪进 ncm_resp.c(有宿主测试)。
 *
 * 2026-11-30 界面重新设计: 歌单从一份变成"每个歌单源一份"(我喜欢的音乐 / 每日推荐 / 热门歌曲 = 平台的热歌榜),
 * 歌单事件里带上是哪个源; 新增歌词 —— ncm 任务只缓存最近问过的那一首, 界面按行号来要。
 * 每日推荐、歌词两个新接口的口径是 2026-11-30 在已登录的板上探测后定的(`ncm probe 7` / `8`); 热歌榜走的是
 * "歌单的全部歌曲 id → 歌曲详情"这两个已有接口(`ncm probe 9`)。
 *
 * 纪律: 日志不打 cookie、不打播放地址、不打歌词内容。
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"    /* xTaskCreatePinnedToCoreWithCaps(PSRAM 栈) */
#include "freertos/queue.h"
#include "freertos/task.h"

#include "cubecore.h"               /* 事件总线、cube_wipe、任务表 */
#include "pod_events.h"
#include "ncm_library.h"
#include "ncm_http.h"
#include "ncm_lib_api.h"
#include "ncm_probe.h"

static const char *TAG = "ncm";

/* ==================== M3: 歌单缓存 + ncm 任务 ====================
 * ncm 任务(栈在 PSRAM, 见 cube_tasks.h)是歌单数据的唯一主人: 载入歌单、应答播放器的取地址请求。
 * 别的任务只通过下面的只读接口拿数据。登录 cookie 不在这里留存: 每次发请求前经 s_deps
 * 取一份到栈上, 用完清零(取的动作由登录态任务代做 —— 它的栈在内部 RAM, 可以读闪存)。 */

#define NCM_LIB_RETRY       3           /* 载入失败自动重试几次(间隔 3 / 6 秒) */

enum { NCM_Q_LOAD = 1, NCM_Q_UNLOAD, NCM_Q_URL, NCM_Q_MARK, NCM_Q_PROBE, NCM_Q_FAKE, NCM_Q_LOAD_SRC, NCM_Q_LYRIC };
typedef struct {
    uint8_t  cmd;
    uint8_t  src;          /* NCM_Q_LOAD_SRC: 歌单源(ncm_source_t) */
    uint64_t song_id;      /* NCM_Q_URL / NCM_Q_LYRIC: 歌的 id; NCM_Q_MARK: 歌单里的序号 */
    int32_t  arg;
} ncm_qmsg_t;

typedef struct {
    ncm_playlist_t     pl;         /* "喜欢的音乐"歌单 */
    ncm_song_info_t   *songs;      /* 歌曲(PSRAM); 载入一开始就换上, 之后只往里填 */
    size_t             count;      /* 已经拿到详情的首数(载入中逐批增加) */
    uint32_t           total;      /* 歌单里的歌曲数 */
    volatile cube_lib_state_t state;
    /* 换新数组时界面可能还在读旧的: 旧的那一代留到下一次载入才释放 */
    ncm_song_info_t *older;        /* 上上代(这次载入时释放) */
    ncm_song_info_t *prev;         /* 上一代 */
    ncm_source_t     src;          /* 这是哪个歌单源的(发事件时带上) */
} ncm_lib_t;

static ncm_lib_t s_lib;                    /* "我喜欢的音乐"。写: 只在 ncm 任务; 读: 任意任务(标量和指针) */
static ncm_lib_t s_daily;                  /* 每日推荐: 一次请求全拿到(30 首左右), 没有分批 */
static ncm_lib_t s_hot;                    /* 热门歌曲: 平台的热歌榜(一个歌单, 实测 200 首; 用户 2026-11-30 定) */
#define NCM_DAILY_MAX   200                /* 每日推荐最多收多少首(实测 30) */
#define NCM_HOT_MAX     1000               /* 热歌榜最多收多少首(实测 200; 歌曲详情一次最多 1000 首) */

/* 歌词: 只缓存最近问过的那一首。行数组在 PSRAM(300 行约 40KB), 第一次用到才分配, 之后常驻。
 * 写: 只在 ncm 任务(serve_lyric); 读: 别的任务经 app_ncm_lyric_*, 在 s_lib_lock 里拷 */
typedef struct {
    uint64_t           song_id;            /* 缓存的是哪一首的结论; 0 = 还没有(或者上次没取到, 下次还会去取) */
    cube_lyric_state_t state;
    bool               timed;              /* 带时间戳 */
    size_t             count;              /* 行数 */
    ncm_lyric_line_t  *lines;
} ncm_lyric_t;
static ncm_lyric_t s_lyric;
static SemaphoreHandle_t s_lib_lock;       /* 换数组 / 释放旧数组 与 别的任务整首拷贝 / 置灰 互斥(只锁一小段) */
static QueueHandle_t s_q;                  /* 命令队列 */
static TaskHandle_t s_ncm_task;
static ncm_deps_t s_deps;
static unsigned s_ncm_stack_hw = 0xFFFFFFFFu;

/* ---- 取地址的结果: 按歌的 id 各归各的 ----
 * 2026-11-29 之前是一条 4 格的队列、大家共用: 播放器取之前要先把队列清空, 控制台的 `ncm url` 和播放器
 * 会互相吃掉对方的结果(留账里的已知问题)。现在每个结果带 song_id 放进一个槽, 谁请求的谁来领。
 * 写: 只在 ncm 任务(serve_url); 读 / 清: 领取者(播放器任务 / 控制台任务)。一张小表加临界区。
 * 表在 PSRAM 里(一项 600 多字节, 不占内部 RAM); app_ncm_start(内部 RAM 栈)时分配 */
#define NCM_URL_SLOTS 4
typedef struct { bool used; ncm_url_result_t r; } url_slot_t;
static url_slot_t *s_url;
static portMUX_TYPE s_url_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_url_next;                     /* 槽都占着时轮转着覆盖 */

/* ncm 任务: 放结果。同一首歌的旧结果被新的覆盖; 都不一样时覆盖轮到的那一个 */
static void url_result_put(const ncm_url_result_t *r)
{
    if (s_url == NULL) return;
    portENTER_CRITICAL(&s_url_mux);
    int i = -1;
    for (int k = 0; k < NCM_URL_SLOTS && i < 0; k++) {
        if (s_url[k].used && s_url[k].r.song_id == r->song_id) i = k;
    }
    for (int k = 0; k < NCM_URL_SLOTS && i < 0; k++) {
        if (!s_url[k].used) i = k;
    }
    if (i < 0) {
        i = s_url_next;
        s_url_next = (s_url_next + 1) % NCM_URL_SLOTS;
    }
    s_url[i].r = *r;
    s_url[i].used = true;
    portEXIT_CRITICAL(&s_url_mux);
}

static ncm_lib_t *lib_of(ncm_source_t src)
{
    if (src == NCM_SRC_DAILY) return &s_daily;
    if (src == NCM_SRC_HOT) return &s_hot;
    return &s_lib;
}

/* 日志里的名字: "library" 一直是"我喜欢的音乐"那一份(排障脚本认这个词), 每日推荐叫 "daily", 热歌榜叫 "hot" */
static const char *lib_name(const ncm_lib_t *L)
{
    return (L->src == NCM_SRC_DAILY) ? "daily" : (L->src == NCM_SRC_HOT) ? "hot" : "library";
}

static void lib_publish(ncm_lib_t *L)
{
    cube_library_evt_t evt = { .source = (uint8_t)L->src, .state = (uint8_t)L->state,
                               .count = (uint32_t)((L->state == CUBE_LIB_READY || L->state == CUBE_LIB_LOADING)
                                                       ? L->count : 0),
                               .total = L->total };
    cube_event_publish(CUBE_EVT_LIBRARY, &evt, sizeof(evt));
}

static void set_lib_state(ncm_lib_t *L, cube_lib_state_t st)
{
    if (L->state == st) return;
    L->state = st;
    ESP_LOGI(TAG, "%s: %s (%u / %u songs)", lib_name(L), cube_lib_state_word(st), (unsigned)L->count,
             (unsigned)(st == CUBE_LIB_READY ? L->total : 0));
    lib_publish(L);
}

static void lib_unload(ncm_lib_t *L)
{
    L->count = 0;                          /* 先对外不可读, 再动数组 */
    xSemaphoreTake(s_lib_lock, portMAX_DELAY);
    free(L->older);
    L->older = L->prev;
    L->prev = L->songs;
    L->songs = NULL;
    xSemaphoreGive(s_lib_lock);
    L->total = 0;
    memset(&L->pl, 0, sizeof(L->pl));
    set_lib_state(L, CUBE_LIB_NONE);
}

static void serve_url(uint64_t song_id);
static void lib_mark(ncm_lib_t *L, size_t index);
static void serve_lyric(uint64_t song_id);

/* 载入歌单的各步之间调: 队首要是"短命令"(取地址 / 置灰)就先办。列表是边载入边能点的, 不能让点歌
 * 等到整次载入完(慢路径上那是好几分钟); 置灰也一样 —— 它不用等网络, 不该排在一次网络请求后面。
 * 只看队首: 队首要是载入 / 探测这类长命令, 就等这一批做完回来再说 */
static void serve_short_cmds(void)
{
    ncm_qmsg_t m;
    while (xQueuePeek(s_q, &m, 0) == pdTRUE &&
           (m.cmd == NCM_Q_URL || m.cmd == NCM_Q_MARK || m.cmd == NCM_Q_LYRIC)) {
        if (xQueueReceive(s_q, &m, 0) != pdTRUE) break;
        if (m.cmd == NCM_Q_URL) serve_url(m.song_id);
        else if (m.cmd == NCM_Q_LYRIC) serve_lyric(m.song_id);
        else lib_mark(lib_of((ncm_source_t)m.src), (size_t)m.song_id);
    }
}

/* 下一批取多少首详情: 规则在 ncm_resp_batch_size(有宿主测试), 速度取当前域名的吞吐 */
static size_t next_batch_size(void)
{
    return ncm_resp_batch_size(s_lib.count, ncm_http_kbps());
}

static void lib_publish_progress(void)
{
    cube_library_evt_t evt = { .source = NCM_SRC_LIKED, .state = CUBE_LIB_LOADING, .count = (uint32_t)s_lib.count,
                               .total = s_lib.total };
    cube_event_publish(CUBE_EVT_LIBRARY, &evt, sizeof(evt));
}

/* 载入一次: 找到"喜欢的音乐"歌单 → 全部歌曲 id → 分批取详情(每批一到就对外可见)。
 * 成功返回 ESP_OK(READY 或 EMPTY); ESP_ERR_NOT_FOUND = 没有登录态; 其他 = 失败 */
static esp_err_t lib_load_once(char *cookie)
{
    esp_err_t err = s_deps.get_cookie(cookie, NCM_COOKIE_MAX);
    if (err != ESP_OK) {
        return (err == ESP_ERR_NOT_FOUND) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    uint64_t uid = s_deps.get_uid();
    ncm_playlist_t pl;
    memset(&pl, 0, sizeof(pl));

    uint64_t *ids = heap_caps_malloc(NCM_LIB_SONG_MAX * sizeof(uint64_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ids == NULL) {
        err = ESP_ERR_NO_MEM;
        goto out;
    }
    size_t nids = 0;
    uint32_t total = 0;
    /* 主路径: 用户歌单列表 → "喜欢的音乐"歌单 → 它的全部歌曲 id。顺序就是 App 里看到的顺序
     * (2026-11-28 板上对比: "喜欢的歌曲"列表接口给的是同一批歌, 顺序却完全不同 —— 369 首里
     * 只有 1 首位置相同, 所以那边只留作兜底) */
    err = ncm_api_liked_playlist(cookie, uid, &pl);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "library: liked playlist id=%llu name=\"%s\" tracks=%u specialType %d",
                 (unsigned long long)pl.id, pl.name, (unsigned)pl.track_count, pl.special_type);
        err = ncm_api_playlist_song_ids(cookie, pl.id, ids, NCM_LIB_SONG_MAX, &nids, &total);
        if (err != ESP_OK) ESP_LOGW(TAG, "library: track ids failed: %s", esp_err_to_name(err));
    }
    if (err != ESP_OK) {
        /* 兜底: "喜欢的歌曲"列表(响应只有几 KB, 但顺序和 App 不一样) */
        ESP_LOGW(TAG, "library: playlist route failed (%s); falling back to the liked-song list",
                 esp_err_to_name(err));
        memset(&pl, 0, sizeof(pl));
        err = ncm_api_liked_ids(cookie, uid, ids, NCM_LIB_SONG_MAX, &nids);
        if (err == ESP_OK) {
            ESP_LOGW(TAG, "library: liked-song list used; order differs from the app");
            total = (uint32_t)nids;
            snprintf(pl.name, sizeof(pl.name), "我喜欢的音乐");
            pl.special_type = 5;
        }
        if (err != ESP_OK) {
            free(ids);
            goto out;
        }
    }
    if (total == 0) total = (uint32_t)nids;
    ESP_LOGI(TAG, "library: %u song ids loaded (total %u%s)", (unsigned)nids, (unsigned)total,
             (nids < total) ? ", NOT all of them" : "");
    if (pl.name[0] == 0) {
        snprintf(pl.name, sizeof(pl.name), "我喜欢的音乐");
        pl.special_type = 5;
    }
    pl.track_count = total;
    serve_short_cmds();

    /* 从这里起对外可见: 新数组换上, 已载入的首数从 0 涨起。上一代数组留到下一次载入才释放
     * (界面可能还在读它) */
    ncm_song_info_t *songs = NULL;
    if (nids != 0) {
        songs = heap_caps_calloc(nids, sizeof(ncm_song_info_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (songs == NULL) {
            free(ids);
            err = ESP_ERR_NO_MEM;
            goto out;
        }
    }
    s_lib.count = 0;                       /* 先对外不可读, 再动数组 */
    xSemaphoreTake(s_lib_lock, portMAX_DELAY);
    free(s_lib.older);
    s_lib.older = s_lib.prev;
    s_lib.prev = s_lib.songs;
    s_lib.songs = songs;
    xSemaphoreGive(s_lib_lock);
    s_lib.total = total;
    s_lib.pl = pl;
    lib_publish_progress();                 /* 重新载入时: 告诉界面旧的那一份作废了 */

    size_t filled = 0;
    for (size_t off = 0; off < nids;) {
        serve_short_cmds();
        size_t want = next_batch_size();
        size_t n = (nids - off < want) ? (nids - off) : want;
        size_t got = 0, skipped = 0;
        err = ncm_api_songs_detail(cookie, ids + off, n, songs + filled, nids - filled, &got, &skipped);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "library: songs detail batch at %u failed: %s", (unsigned)off, esp_err_to_name(err));
            if (filled == 0) {               /* 一首都没拿到: 整次载入按失败算(由上层重试) */
                free(ids);
                goto out;
            }
            break;                           /* 已经有一部分: 就用这些 */
        }
        if (skipped != 0) ESP_LOGW(TAG, "library: batch at %u: %u songs skipped", (unsigned)off, (unsigned)skipped);
        filled += got;
        s_lib.count = filled;
        off += n;
        ESP_LOGI(TAG, "library: detail %u / %u", (unsigned)filled, (unsigned)nids);
        lib_publish_progress();
    }
    free(ids);
    ESP_LOGI(TAG, "library: %u songs loaded", (unsigned)filled);
    set_lib_state(&s_lib, filled != 0 ? CUBE_LIB_READY : CUBE_LIB_EMPTY);
    err = ESP_OK;
out:
    cube_wipe(cookie, NCM_COOKIE_MAX);
    return err;
}

static void lib_load(void)
{
    ncm_host_pick_if_stale();
    s_lib.count = 0;                        /* 旧的那一份从现在起不可读(内存还留着, 下一次载入才释放) */
    set_lib_state(&s_lib, CUBE_LIB_LOADING);
    char cookie[NCM_COOKIE_MAX];
    for (int attempt = 1; attempt <= NCM_LIB_RETRY; attempt++) {
        esp_err_t err = lib_load_once(cookie);
        if (err == ESP_OK) return;
        if (err == ESP_ERR_NOT_FOUND) {          /* 没有登录态: 不重试 */
            set_lib_state(&s_lib, CUBE_LIB_NONE);
            return;
        }
        if (attempt < NCM_LIB_RETRY) vTaskDelay(pdMS_TO_TICKS(3000 * attempt));
    }
    set_lib_state(&s_lib, CUBE_LIB_ERROR);
}

/* 一次请求把某个源的歌全部拿齐的载入(每日推荐 / 热歌榜共用重试与换数组; 取数各走各的 fetch)。
 * 不是主流程: 失败只把这个源标成出错, 不影响"我喜欢的音乐"
 *
 * fetch 自己分配歌曲数组并交出来(失败时 *out 置 NULL): 调用方事先不知道会有多少首,
 * 按上限先分配会白占 PSRAM(1000 个槽 = 208KB, 而实测每日推荐只有 30 首、热歌榜 200 首) */
typedef esp_err_t (*lib_fetch_fn)(const char *cookie, ncm_song_info_t **out, size_t *n);

/* 把数组缩到实际用到的首数(白占的槽还回去; 缩不动就保留原来的) */
static ncm_song_info_t *shrink_songs(ncm_song_info_t *buf, size_t used, size_t cap)
{
    if (buf == NULL || used == 0 || used >= cap) return buf;
    ncm_song_info_t *exact = heap_caps_calloc(used, sizeof(ncm_song_info_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (exact == NULL) return buf;                 /* 缩不动就留着原来那份 */
    memcpy(exact, buf, used * sizeof(ncm_song_info_t));
    free(buf);
    return exact;
}

static void simple_load(ncm_lib_t *L, lib_fetch_fn fetch)
{
    ncm_host_pick_if_stale();
    L->count = 0;
    set_lib_state(L, CUBE_LIB_LOADING);
    char cookie[NCM_COOKIE_MAX];
    esp_err_t err = ESP_FAIL;
    for (int attempt = 1; attempt <= NCM_LIB_RETRY; attempt++) {
        ncm_song_info_t *fresh = NULL;
        size_t n = 0;
        err = s_deps.get_cookie(cookie, NCM_COOKIE_MAX);
        if (err == ESP_OK) {
            err = fetch(cookie, &fresh, &n);
            if (err == ESP_OK) {
                xSemaphoreTake(s_lib_lock, portMAX_DELAY);     /* 换数组: 与整首拷贝互斥 */
                free(L->older);
                L->older = L->prev;
                L->prev = L->songs;
                L->songs = fresh;
                xSemaphoreGive(s_lib_lock);
                L->count = n;
                L->total = (uint32_t)n;
                ESP_LOGI(TAG, "%s: %u songs loaded", lib_name(L), (unsigned)n);
                cube_wipe(cookie, NCM_COOKIE_MAX);
                set_lib_state(L, n != 0 ? CUBE_LIB_READY : CUBE_LIB_EMPTY);
                return;
            }
            free(fresh);                          /* 这一轮没成, 释放它自己分配的数组 */
        }
        if (err == ESP_ERR_NOT_FOUND) break;                  /* 没有登录态: 不重试 */
        ESP_LOGW(TAG, "%s: attempt %d failed: %s", lib_name(L), attempt, esp_err_to_name(err));
        if (attempt < NCM_LIB_RETRY) vTaskDelay(pdMS_TO_TICKS(3000 * attempt));
    }
    cube_wipe(cookie, NCM_COOKIE_MAX);
    set_lib_state(L, (err == ESP_ERR_NOT_FOUND) ? CUBE_LIB_NONE : CUBE_LIB_ERROR);
}

/* 每日推荐歌曲: 一个请求(实测 30 首约 70KB, 好网络 1 秒上下)。响应不带可播性 */
static esp_err_t daily_fetch(const char *cookie, ncm_song_info_t **out, size_t *n)
{
    *out = NULL;
    ncm_song_info_t *buf = heap_caps_calloc(NCM_DAILY_MAX, sizeof(ncm_song_info_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) return ESP_ERR_NO_MEM;
    size_t got = 0, skipped = 0;
    esp_err_t err = ncm_api_daily_songs(cookie, buf, NCM_DAILY_MAX, &got, &skipped);
    if (err != ESP_OK) {
        free(buf);
        return err;
    }
    if (skipped != 0) ESP_LOGW(TAG, "daily: %u songs had no id", (unsigned)skipped);
    snprintf(s_daily.pl.name, sizeof(s_daily.pl.name), "每日推荐");
    s_daily.pl.track_count = (uint32_t)got;
    *out = shrink_songs(buf, got, NCM_DAILY_MAX);
    *n = got;
    return ESP_OK;
}

/* 热门歌曲 = 平台的热歌榜(用户 2026-11-30 定): 它就是一个歌单(id 见 NCM_HOT_PLAYLIST_ID), 走"歌单的全部歌曲 id →
 * 歌曲详情"两步(与"我喜欢的音乐"同两个接口; 实测 200 首, 约 2 秒)。
 * 先取 id 才知道有多少首, 歌曲数组按这个数分配(不用上限 1000) */
static esp_err_t hot_fetch(const char *cookie, ncm_song_info_t **out, size_t *n)
{
    *out = NULL;
    uint64_t *ids = heap_caps_malloc(NCM_HOT_MAX * sizeof(uint64_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ids == NULL) return ESP_ERR_NO_MEM;
    size_t nids = 0;
    uint32_t total = 0;
    esp_err_t err = ncm_api_track_ids_n(cookie, NCM_HOT_PLAYLIST_ID, NCM_TRACKIDS_N, ids, NCM_HOT_MAX, &nids, &total);
    if (err != ESP_OK) {
        free(ids);
        return err;
    }
    size_t cap = nids ? nids : 1;
    ncm_song_info_t *buf = heap_caps_calloc(cap, sizeof(ncm_song_info_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        free(ids);
        return ESP_ERR_NO_MEM;
    }
    size_t got = 0, skipped = 0;
    err = ncm_api_songs_detail(cookie, ids, nids, buf, cap, &got, &skipped);
    free(ids);
    if (err != ESP_OK) {
        free(buf);
        return err;
    }
    snprintf(s_hot.pl.name, sizeof(s_hot.pl.name), "热门歌曲");
    s_hot.pl.track_count = (uint32_t)got;
    if (total != got) ESP_LOGI(TAG, "hot: %u of %u songs (trackCount %u)", (unsigned)got, (unsigned)nids,
                               (unsigned)total);
    *out = shrink_songs(buf, got, cap);
    *n = got;
    return ESP_OK;
}

static void daily_load(void)
{
    simple_load(&s_daily, daily_fetch);
}

static void hot_load(void)
{
    simple_load(&s_hot, hot_fetch);
}

static const char *lyric_state_word(cube_lyric_state_t st)
{
    switch (st) {
    case CUBE_LYRIC_IDLE:     return "idle";
    case CUBE_LYRIC_LOADING:  return "loading";
    case CUBE_LYRIC_READY:    return "ready";
    case CUBE_LYRIC_UNSYNCED: return "unsynced";
    case CUBE_LYRIC_NONE:     return "none";
    default:                  return "?";
    }
}

/* 播放器 / 界面要某一首的歌词。缓存里已经是这一首的结论就只重发事件; 否则去取。
 * "服务器说没有歌词"是结论, 会缓存; "请求本身失败"不是结论(缓存清空), 下次再问还会去取 */
static void serve_lyric(uint64_t song_id)
{
    if (song_id == 0) return;
    if (s_lyric.song_id == song_id && s_lyric.state != CUBE_LYRIC_IDLE) {
        cube_lyric_evt_t evt = { .state = (uint8_t)s_lyric.state, .song_id = song_id,
                                 .line_count = (uint16_t)s_lyric.count };
        cube_event_publish(CUBE_EVT_LYRIC, &evt, sizeof(evt));
        return;
    }
    ncm_host_pick_if_stale();
    s_lyric.song_id = 0;
    s_lyric.state = CUBE_LYRIC_LOADING;
    cube_lyric_evt_t evt = { .state = CUBE_LYRIC_LOADING, .song_id = song_id, .line_count = 0 };
    cube_event_publish(CUBE_EVT_LYRIC, &evt, sizeof(evt));

    ncm_lyric_resp_t resp;
    char cookie[NCM_COOKIE_MAX];
    esp_err_t err = s_deps.get_cookie(cookie, NCM_COOKIE_MAX);
    if (err == ESP_OK) err = ncm_api_lyric(song_id, cookie, &resp);
    cube_wipe(cookie, NCM_COOKIE_MAX);
    cube_lyric_state_t st = CUBE_LYRIC_NONE;
    size_t n = 0;
    bool timed = false;
    if (err == ESP_OK && resp.has_lyric) {
        if (s_lyric.lines == NULL) {
            s_lyric.lines = heap_caps_calloc(NCM_LYRIC_LINES_MAX, sizeof(ncm_lyric_line_t),
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
        if (s_lyric.lines == NULL) {
            err = ESP_ERR_NO_MEM;                            /* 没地方放: 当没取到, 不记成结论 */
        }
    }
    xSemaphoreTake(s_lib_lock, portMAX_DELAY);               /* 写行数组与别人的整行拷贝互斥 */
    if (err == ESP_OK && resp.has_lyric) {
        (void)ncm_resp_lrc_parse(resp.lrc, s_lyric.lines, NCM_LYRIC_LINES_MAX, &n, &timed);
        st = (n != 0) ? (timed ? CUBE_LYRIC_READY : CUBE_LYRIC_UNSYNCED) : CUBE_LYRIC_NONE;
    }
    s_lyric.count = n;
    s_lyric.timed = timed;
    s_lyric.song_id = (err == ESP_OK) ? song_id : 0;         /* 请求失败: 不缓存, 下次再问还会取 */
    s_lyric.state = (err == ESP_OK) ? st : CUBE_LYRIC_NONE;
    xSemaphoreGive(s_lib_lock);
    ncm_lyric_resp_free(&resp);
    ESP_LOGI(TAG, "lyric for song %llu: %s (%u lines)", (unsigned long long)song_id,
             err == ESP_OK ? lyric_state_word(st) : esp_err_to_name(err), (unsigned)n);
    evt.state = (uint8_t)st;
    evt.line_count = (uint16_t)n;
    cube_event_publish(CUBE_EVT_LYRIC, &evt, sizeof(evt));
}

/* 播放器要一首歌的地址: 结果放进结果队列(带不带地址都是一种结果) */
static void serve_url(uint64_t song_id)
{
    ncm_host_pick_if_stale();
    ncm_url_result_t r = { .song_id = song_id, .err = ESP_FAIL, .ok = false };
    r.url.code = -1;
    char cookie[NCM_COOKIE_MAX];
    esp_err_t err = s_deps.get_cookie(cookie, NCM_COOKIE_MAX);
    if (err == ESP_OK) {
        err = ncm_api_song_url(song_id, cookie, &r.url);
    }
    cube_wipe(cookie, NCM_COOKIE_MAX);
    r.err = err;
    if (err == ESP_OK) {
        r.ok = r.url.ok;
        ESP_LOGI(TAG, "url for song %llu: %s (code %d, type %s, level %s, br %d, %u bytes, %s, expi %d s)",
                 (unsigned long long)song_id, r.ok ? "ok" : "NOT playable", r.url.code, r.url.type,
                 r.url.level, r.url.br, (unsigned)r.url.size, r.url.trial ? "trial only" : "full",
                 (int)r.url.expi_s);
    } else {
        ESP_LOGW(TAG, "url for song %llu: request failed: %s", (unsigned long long)song_id,
                 esp_err_to_name(err));
    }
    url_result_put(&r);
}

/* 播放器试过某一首: 取不到地址。记下来, 界面把这一行置灰(只在 ncm 任务里做, 与换数组 / 整首拷贝互斥) */
static void lib_mark(ncm_lib_t *L, size_t index)
{
    if (L->state != CUBE_LIB_READY || index >= L->count || s_lib_lock == NULL) return;
    if (xSemaphoreTake(s_lib_lock, pdMS_TO_TICKS(200)) != pdTRUE) return;
    L->songs[index].playable = false;
    L->songs[index].priv_known = true;
    xSemaphoreGive(s_lib_lock);
    ESP_LOGI(TAG, "%s: song %u marked unplayable", lib_name(L), (unsigned)index);   /* 2026-11-29 加: 让"置灰"在日志里看得见 */
}

/* 调试: 往歌单里填 n 首编造的歌(调界面用, 不用等网络)。歌名 / 歌手是各种形态: 中文、英文、
 * 日文假名、俄文、超长(看省略号); 每 7 首有一首不可播。下一次真正载入会把它们换掉 */
static void lib_fake(int n)
{
    static const char *const names[] = {
        "测试歌曲", "Test Song", "テストソング", "Песня", "うた～テスト～",
        "这是一首名字特别特别长的歌，用来看省略号（现场版 2024 重制）",
        "ｗ 半角ｶﾅ", "Song ♪ with Symbols", "第二首", "Lied №3", "星の歌", "最后一首",
        /* 字库覆盖的样本(2026-11-30 换字库时加的): 谚文 / 繁体 / 生僻汉字 / 拉丁扩展 /
         * 越南语带声调 —— 以前这些会显示成方框, 现在要看得出是字 */
        "가나다라마바사 사랑", "熱門推薦 繁體中文 測試", "兮妤燚龘靐 稀罕字",
        "Tiếng Việt Hát Yêu", "Ærøskøbing Café",
    };
    static const char *const artists[] = {
        "某人", "Test Artist", "テスト歌手", "Группа", "ずーっと長い名前のアーティストです", "组合",
        "歌手乙", "A & B",
        "가수", "어 Artists", "熱門歌手", "稀罕藝人", "Ca sĩ", "Café",
    };
    if (n < 1) n = 1;
    if (n > 500) n = 500;
    ncm_song_info_t *songs = heap_caps_calloc((size_t)n, sizeof(ncm_song_info_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (songs == NULL) {
        ESP_LOGW(TAG, "fake: no memory");
        return;
    }
    for (int i = 0; i < n; i++) {
        ncm_song_info_t *s = &songs[i];
        s->id = 1000000 + (uint64_t)i;
        snprintf(s->name, sizeof(s->name), "%s", names[i % (int)(sizeof(names) / sizeof(names[0]))]);
        snprintf(s->artist, sizeof(s->artist), "%s", artists[i % (int)(sizeof(artists) / sizeof(artists[0]))]);
        s->duration_ms = (uint32_t)(60000 + (i * 7919) % 300000);
        s->fee = (int8_t)(i % 3);
        s->priv_known = true;
        s->playable = (i % 7) != 6;
    }
    s_lib.count = 0;
    xSemaphoreTake(s_lib_lock, portMAX_DELAY);
    free(s_lib.older);
    s_lib.older = s_lib.prev;
    s_lib.prev = s_lib.songs;
    s_lib.songs = songs;
    xSemaphoreGive(s_lib_lock);
    s_lib.count = (size_t)n;
    s_lib.total = (uint32_t)n;
    memset(&s_lib.pl, 0, sizeof(s_lib.pl));
    snprintf(s_lib.pl.name, sizeof(s_lib.pl.name), "我喜欢的音乐");
    s_lib.pl.track_count = (uint32_t)n;
    s_lib.state = CUBE_LIB_NONE;            /* 强制发一次事件(哪怕原来就是 READY): 界面要重新取数据 */
    set_lib_state(&s_lib, CUBE_LIB_READY);
    ESP_LOGW(TAG, "library: %d FAKE songs injected (debug only)", n);
}

static void ncm_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "ncm task up (stack %d in PSRAM)", CUBE_TASK_NCM_STACK);
    ncm_qmsg_t m;
    for (;;) {
        if (xQueueReceive(s_q, &m, portMAX_DELAY) != pdTRUE) continue;
        switch (m.cmd) {
        case NCM_Q_LOAD:
            lib_load();
            /* "我喜欢的音乐"之后顺带把每日推荐、热歌榜也备好(不是主流程, 失败不影响上面那份) */
            if (s_daily.state != CUBE_LIB_READY && s_daily.state != CUBE_LIB_LOADING) daily_load();
            if (s_hot.state != CUBE_LIB_READY && s_hot.state != CUBE_LIB_LOADING) hot_load();
            break;
        case NCM_Q_LOAD_SRC:
            if (m.src == NCM_SRC_DAILY) daily_load();
            else if (m.src == NCM_SRC_HOT) hot_load();
            else if (m.src == NCM_SRC_LIKED) lib_load();
            else ESP_LOGW(TAG, "source %d: unknown", (int)m.src);
            break;
        case NCM_Q_UNLOAD:
            lib_unload(&s_lib);             /* 退出登录: 三份都丢掉 */
            lib_unload(&s_daily);
            lib_unload(&s_hot);
            break;
        case NCM_Q_URL:    serve_url(m.song_id); break;
        case NCM_Q_LYRIC:  serve_lyric(m.song_id); break;
        case NCM_Q_MARK:   lib_mark(lib_of((ncm_source_t)m.src), (size_t)m.song_id); break;
        case NCM_Q_PROBE: {
            /* 探测"歌曲详情"要用库里的前 3 首: 在本任务里(歌单的主人)先抄出 id 再交给探测 */
            uint64_t first[3];
            size_t n = 0;
            if (s_lib.count != 0) {
                n = s_lib.count < 3 ? s_lib.count : 3;
                for (size_t i = 0; i < n; i++) first[i] = s_lib.songs[i].id;
            }
            ncm_probe_run((int)m.arg, &s_deps, first, n);
            break;
        }
        case NCM_Q_FAKE:   lib_fake(m.arg); break;
        default: break;
        }
        unsigned hw = (unsigned)uxTaskGetStackHighWaterMark(NULL);
        if (hw < s_ncm_stack_hw) s_ncm_stack_hw = hw;
    }
}

/* 登录态的变化 → 要不要载入歌单(回调在登录态任务的栈上: 只往队列里丢一条消息) */
static void ncm_login_evt(cube_evt_id_t id, const void *data, size_t len, void *ctx)
{
    (void)ctx;
    if (id != CUBE_EVT_LOGIN || data == NULL || len != sizeof(cube_login_evt_t)) return;
    const cube_login_evt_t *e = data;
    ncm_qmsg_t m = { .cmd = NCM_Q_UNLOAD };
    if (e->state == CUBE_LOGIN_LOGGED_IN) {
        if (s_lib.state == CUBE_LIB_READY || s_lib.state == CUBE_LIB_LOADING) return;   /* 已有了 */
        m.cmd = NCM_Q_LOAD;
    } else if (e->state != CUBE_LOGIN_COOKIE_BAD && e->state != CUBE_LOGIN_BLOCKED) {
        return;
    }
    (void)xQueueSend(s_q, &m, 0);
}

/* ==================== M3 对外接口 ==================== */

const char *cube_lib_state_word(cube_lib_state_t st)
{
    switch (st) {
    case CUBE_LIB_NONE:    return "none";
    case CUBE_LIB_LOADING: return "loading";
    case CUBE_LIB_READY:   return "ready";
    case CUBE_LIB_EMPTY:   return "empty";
    case CUBE_LIB_ERROR:   return "error";
    case CUBE_LIB_UNAVAILABLE: return "unavailable";
    default:               return "?";
    }
}

esp_err_t app_ncm_start(const ncm_deps_t *deps)
{
    if (s_ncm_task != NULL) return ESP_OK;
    if (deps == NULL || deps->get_cookie == NULL || deps->get_uid == NULL || deps->logged_in == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    s_deps = *deps;
    s_lib.src = NCM_SRC_LIKED;
    s_daily.src = NCM_SRC_DAILY;
    s_daily.state = CUBE_LIB_NONE;
    s_hot.src = NCM_SRC_HOT;
    s_hot.state = CUBE_LIB_NONE;
    s_q = xQueueCreate(8, sizeof(ncm_qmsg_t));
    s_lib_lock = xSemaphoreCreateMutex();
    s_url = heap_caps_calloc(NCM_URL_SLOTS, sizeof(url_slot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_q == NULL || s_lib_lock == NULL || s_url == NULL) return ESP_ERR_NO_MEM;
    if (cube_event_subscribe(ncm_login_evt, NULL) != ESP_OK) return ESP_ERR_NO_MEM;
    /* 栈在 PSRAM(见 cube_tasks.h): 这个任务只做网络读写和解析, 不碰闪存。设备 id 第一次要从
     * NVS 读, 趁现在还在调用者(内部 RAM 栈)的上下文里先读出来 */
    ncm_http_warmup();
    if (xTaskCreatePinnedToCoreWithCaps(ncm_task, CUBE_TASK_NCM_NAME, CUBE_TASK_NCM_STACK, NULL,
                                        CUBE_TASK_NCM_PRIO, &s_ncm_task, CUBE_TASK_NCM_CORE,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_ncm_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    /* 已经登录着(开机恢复登录态在先): 直接载入 */
    if (s_deps.logged_in()) {
        ncm_qmsg_t m = { .cmd = NCM_Q_LOAD };
        (void)xQueueSend(s_q, &m, 0);
    }
    return ESP_OK;
}

esp_err_t app_ncm_lib_reload(void)
{
    if (s_ncm_task == NULL) return ESP_ERR_INVALID_STATE;
    ncm_qmsg_t m = { .cmd = NCM_Q_LOAD };
    return (xQueueSend(s_q, &m, 0) == pdTRUE) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t app_ncm_request_url(uint64_t song_id)
{
    if (s_ncm_task == NULL || song_id == 0) return ESP_ERR_INVALID_STATE;
    ncm_qmsg_t m = { .cmd = NCM_Q_URL, .song_id = song_id };
    return (xQueueSend(s_q, &m, 0) == pdTRUE) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

bool app_ncm_url_take(uint64_t song_id, ncm_url_result_t *out)
{
    if (out == NULL || s_url == NULL) return false;
    bool got = false;
    portENTER_CRITICAL(&s_url_mux);
    for (int k = 0; k < NCM_URL_SLOTS && !got; k++) {
        if (s_url[k].used && s_url[k].r.song_id == song_id) {
            *out = s_url[k].r;
            s_url[k].used = false;
            got = true;
        }
    }
    portEXIT_CRITICAL(&s_url_mux);
    return got;
}

/* ==================== 2026-11-30: 按歌单源取 / 歌词 ==================== */

esp_err_t app_ncm_load_source(ncm_source_t src)
{
    if (s_ncm_task == NULL || src >= NCM_SRC_COUNT) return ESP_ERR_INVALID_ARG;
    ncm_lib_t *L = lib_of(src);
    cube_lib_state_t st = L->state;
    if (st == CUBE_LIB_READY || st == CUBE_LIB_LOADING) return ESP_OK;      /* 已经有了 */
    ncm_qmsg_t m = { .cmd = NCM_Q_LOAD_SRC, .src = (uint8_t)src };
    return (xQueueSend(s_q, &m, 0) == pdTRUE) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

cube_lib_state_t app_ncm_src_state(ncm_source_t src)
{
    if (src >= NCM_SRC_COUNT) return CUBE_LIB_NONE;
    return lib_of(src)->state;
}

size_t app_ncm_src_count(ncm_source_t src)
{
    if (src >= NCM_SRC_COUNT) return 0;
    const ncm_lib_t *L = lib_of(src);
    return (L->state == CUBE_LIB_READY || L->state == CUBE_LIB_LOADING) ? L->count : 0;
}

const ncm_song_info_t *app_ncm_src_song(ncm_source_t src, size_t index)
{
    if (src >= NCM_SRC_COUNT) return NULL;
    const ncm_lib_t *L = lib_of(src);
    if ((L->state != CUBE_LIB_READY && L->state != CUBE_LIB_LOADING) || index >= L->count) return NULL;
    return &L->songs[index];
}

const ncm_playlist_t *app_ncm_src_playlist(ncm_source_t src)
{
    if (src >= NCM_SRC_COUNT) return NULL;
    const ncm_lib_t *L = lib_of(src);
    return (L->state == CUBE_LIB_READY || L->state == CUBE_LIB_LOADING) ? &L->pl : NULL;
}

bool app_ncm_src_song_copy(ncm_source_t src, size_t index, ncm_song_info_t *out)
{
    if (out == NULL || s_lib_lock == NULL || src >= NCM_SRC_COUNT) return false;
    if (xSemaphoreTake(s_lib_lock, pdMS_TO_TICKS(200)) != pdTRUE) return false;
    const ncm_lib_t *L = lib_of(src);
    bool ok = (L->state == CUBE_LIB_READY || L->state == CUBE_LIB_LOADING) &&
              index < L->count && L->songs != NULL;
    if (ok) *out = L->songs[index];
    xSemaphoreGive(s_lib_lock);
    return ok;
}

void app_ncm_src_mark_unplayable(ncm_source_t src, size_t index)
{
    if (s_ncm_task == NULL || src >= NCM_SRC_COUNT) return;
    const ncm_lib_t *L = lib_of(src);
    if (L->state != CUBE_LIB_READY || index >= L->count) return;
    ncm_qmsg_t m = { .cmd = NCM_Q_MARK, .src = (uint8_t)src, .song_id = (uint64_t)index };
    (void)xQueueSend(s_q, &m, 0);
}

esp_err_t app_ncm_request_lyric(uint64_t song_id)
{
    if (s_ncm_task == NULL || song_id == 0) return ESP_ERR_INVALID_STATE;
    ncm_qmsg_t m = { .cmd = NCM_Q_LYRIC, .song_id = song_id };
    return (xQueueSend(s_q, &m, 0) == pdTRUE) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

void app_ncm_lyric_info(ncm_lyric_info_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (s_lib_lock == NULL) return;
    if (xSemaphoreTake(s_lib_lock, pdMS_TO_TICKS(50)) != pdTRUE) return;    /* 拿不到锁就报"还没有" */
    out->state = (uint8_t)s_lyric.state;
    out->song_id = s_lyric.song_id;
    out->line_count = (uint16_t)s_lyric.count;
    out->timed = s_lyric.timed;
    xSemaphoreGive(s_lib_lock);
}

uint16_t app_ncm_lyric_copy_times(uint64_t song_id, uint32_t *out, uint16_t cap)
{
    uint16_t n = 0;
    if (out == NULL || cap == 0 || s_lib_lock == NULL) return 0;
    if (xSemaphoreTake(s_lib_lock, pdMS_TO_TICKS(100)) != pdTRUE) return 0;
    if (s_lyric.song_id == song_id && s_lyric.timed && s_lyric.lines != NULL) {
        n = (s_lyric.count < cap) ? (uint16_t)s_lyric.count : cap;
        for (uint16_t i = 0; i < n; i++) out[i] = s_lyric.lines[i].time_ms;
    }
    xSemaphoreGive(s_lib_lock);
    return n;
}

bool app_ncm_lyric_line(uint64_t song_id, uint16_t idx, ncm_lyric_line_t *out)
{
    if (out == NULL || s_lib_lock == NULL) return false;
    if (xSemaphoreTake(s_lib_lock, pdMS_TO_TICKS(100)) != pdTRUE) return false;
    bool ok = (s_lyric.song_id == song_id && s_lyric.lines != NULL && idx < s_lyric.count);
    if (ok) *out = s_lyric.lines[idx];
    xSemaphoreGive(s_lib_lock);
    return ok;
}

/* ==================== 老接口: 只对"我喜欢的音乐" ==================== */

cube_lib_state_t app_ncm_lib_state(void)
{
    return s_lib.state;
}

/* 已载入的首数: 载入中(LOADING)也在涨, 界面可以边到边显示; 载入完(READY)是全部 */
size_t app_ncm_lib_count(void)
{
    return (s_lib.state == CUBE_LIB_READY || s_lib.state == CUBE_LIB_LOADING) ? s_lib.count : 0;
}

const ncm_song_info_t *app_ncm_lib_song(size_t index)
{
    if ((s_lib.state != CUBE_LIB_READY && s_lib.state != CUBE_LIB_LOADING) || index >= s_lib.count) {
        return NULL;
    }
    return &s_lib.songs[index];
}

const ncm_playlist_t *app_ncm_lib_playlist(void)
{
    return (s_lib.state == CUBE_LIB_READY || s_lib.state == CUBE_LIB_LOADING) ? &s_lib.pl : NULL;
}

/* 整首拷给别的任务(界面在 LVGL 任务里读): 拷贝期间数组不会被换掉 / 释放 */
bool app_ncm_lib_song_copy(size_t index, ncm_song_info_t *out)
{
    if (out == NULL || s_lib_lock == NULL) return false;
    if (xSemaphoreTake(s_lib_lock, pdMS_TO_TICKS(200)) != pdTRUE) return false;
    bool ok = (s_lib.state == CUBE_LIB_READY || s_lib.state == CUBE_LIB_LOADING) &&
              index < s_lib.count && s_lib.songs != NULL;
    if (ok) *out = s_lib.songs[index];
    xSemaphoreGive(s_lib_lock);
    return ok;
}

/* 播放器试过某一首: 取不到地址。丢给 ncm 任务去做(它现在多半闲着; 正在载入歌单的话, 这一批的
 * 请求一回来就办), 不在这里等 —— 播放器要接着去找下一首 */
void app_ncm_lib_mark_unplayable(size_t index)
{
    app_ncm_src_mark_unplayable(NCM_SRC_LIKED, index);
}

esp_err_t app_ncm_debug(int cmd, int64_t arg)
{
    if (s_ncm_task == NULL) return ESP_ERR_INVALID_STATE;
    uint8_t qcmd;
    switch (cmd) {
    case NCM_DEBUG_LOAD:   qcmd = NCM_Q_LOAD;   break;
    case NCM_DEBUG_UNLOAD: qcmd = NCM_Q_UNLOAD; break;
    case NCM_DEBUG_PROBE:  qcmd = NCM_Q_PROBE;  break;
    case NCM_DEBUG_FAKE:   qcmd = NCM_Q_FAKE;   break;
    default: return ESP_ERR_INVALID_ARG;        /* 取地址不走这里(播放中会乱) */
    }
    ncm_qmsg_t m = { .cmd = qcmd, .arg = (int32_t)arg };
    return (xQueueSend(s_q, &m, 0) == pdTRUE) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

unsigned app_ncm_stack_high_water(void)
{
    return s_ncm_stack_hw;
}
