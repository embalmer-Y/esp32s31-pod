/*
 * ncm_lib_api.c —— 网易云的歌单接口(接口说明见 ncm_lib_api.h; 2026-11-29 架构重构批次 C 从 app_ncm.c 拆出)
 *
 * 验证状态(如实): 四个接口 2026-11-28 在已登录的板上逐个验过(形态与解析一致), 见 docs/开发台账.md
 * 批次 M3。组件外没有人直接调它们: 歌单的载入在 ncm_library.c, 经 ncm 任务做。
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "cJSON.h"

#include "ncm_http.h"
#include "ncm_lib_api.h"

static const char *TAG = "ncm";

#define NCM_SHAPE_LINE      200         /* 形态描述分段打的段长(免得一行太长) */

/* 形态描述分段打(每段 NCM_SHAPE_LINE 字节以内) */
static void log_shape_lines(const char *shape)
{
    size_t len = strlen(shape);
    for (size_t off = 0; off < len; off += NCM_SHAPE_LINE) {
        ESP_LOGW(TAG, "  %.*s", (int)((len - off) < NCM_SHAPE_LINE ? (len - off) : NCM_SHAPE_LINE), shape + off);
    }
}

/* 歌单详情请求里的 n 是"带几首歌的详情回来"。api-enhanced 用 100000(全带), 我们只要全部歌曲 id
 * (trackIds), 详情另外分批取。2026-11-28 板上实测: n=100000 时 369 首的歌单响应读了几 MB 后停住
 * (超时, 见 ncm_post); 改用 n=1 后 trackIds 是否拿全由 `ncm probe 2` 核对。
 * (常量本身在 ncm_lib_api.h) */

/* 取播放地址要的码率(DESIGN.md §5.3): api-enhanced 用 999000, 那是"最高音质" —— 板上实测 VIP 账号
 * 拿到的是 FLAC(1081kbps), 播放器只解 MP3; 320000 拿到 320k 的 MP3 */

/* 每个接口上次成功的发法: 起初照 api-enhanced 的口径, 看不懂回应就换另一种, 之后直接用成功的那个
 * (下标是 ncm_api_kind_t)。只有栈不碰闪存的任务会调到这里, 不写 NVS */
static ncm_transport_t s_tr[] = {
    NCM_T_WEAPI,     /* user/playlist:            api-enhanced 用 weapi */
    NCM_T_PLAIN,     /* v6/playlist/detail:       默认(明文) */
    NCM_T_WEAPI,     /* v3/song/detail:           api-enhanced 用 weapi */
    NCM_T_PLAIN,     /* song/enhance/player/url:  默认(明文) */
    NCM_T_PLAIN,     /* song/like/get:            默认(明文) */
    NCM_T_WEAPI,     /* v3/discovery/recommend/songs: api-enhanced 用 weapi */
    NCM_T_WEAPI,     /* song/lyric:               api-enhanced 没指定(默认 weapi) */
};

ncm_transport_t ncm_api_transport(ncm_api_kind_t kind)
{
    return s_tr[kind];
}

/* 解析回调: 返回 NCM_RESP_*; 通过 ctx 拿参数、写结果 */
typedef int (*ncm_parse_fn)(const char *json, void *ctx);

/* 一次调用里解析失败时, 把响应的大概样子记下来(不含歌曲内容: 顶层 code + 形态) */
static void log_shape(const char *what, const char *json, int prc)
{
    int code = ncm_resp_code(json, 0);
    char *shape = malloc(NCM_SHAPE_LOG_MAX);
    if (shape == NULL) {
        ESP_LOGW(TAG, "%s: parse rc=%d, code=%d", what, prc, code);
        return;
    }
    ncm_resp_shape(json, 3, shape, NCM_SHAPE_LOG_MAX);
    ESP_LOGW(TAG, "%s: parse rc=%d, code=%d, shape:", what, prc, code);
    log_shape_lines(shape);
    free(shape);
}

/* 同一个接口的两种发法: 先用 want, 看不懂回应就换另一种。
 *   传输层出错(连不上 / HTTP 非 200 / 响应没收全): 不换发法, 直接报错 —— 换了也一样;
 *   回应看不懂(不是 JSON、形态不对): 换另一种发法再试一次。
 * 成功返回 ESP_OK, 并把用上的发法记进 s_tr[kind] */
static esp_err_t ncm_call(const char *path_plain, const char *path_weapi,
                         const char *form, const char *json_body,
                         ncm_api_kind_t kind, const char *cookie, size_t resp_max,
                         ncm_parse_fn parse, void *ctx)
{
    ncm_host_adapt();
    ncm_transport_t want = s_tr[kind];
    ncm_transport_t order[2] = { want, (want == NCM_T_PLAIN) ? NCM_T_WEAPI : NCM_T_PLAIN };
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < 2; i++) {
        ncm_transport_t t = order[i];
        ncm_set_cookies_t sc = {0};
        ncm_req_t req = { .cookie = cookie, .sc = &sc, .resp_max = resp_max,
                          .timeout_ms = NCM_LIB_TIMEOUT_MS };
        char *resp = NULL;
        err = ncm_post(t == NCM_T_PLAIN ? path_plain : path_weapi,
                       t == NCM_T_PLAIN ? form : json_body, t, &req, &resp);
        if (err != ESP_OK) {
            ncm_set_cookies_free(&sc);
            return err;
        }
        int prc = parse(resp, ctx);
        if (prc != NCM_RESP_OK) log_shape(t == NCM_T_PLAIN ? path_plain : path_weapi, resp, prc);
        /* 传输层出错(连不上 / HTTP 非 200 / 响应没收全)在 ncm_post 里就返回了: 不换发法, 直接报错 */
        free(resp);
        ncm_set_cookies_free(&sc);
        if (prc == NCM_RESP_OK) {
            s_tr[kind] = t;
            return ESP_OK;
        }
        err = ESP_ERR_INVALID_RESPONSE;
    }
    return err;
}

typedef struct { ncm_playlist_t *out; } ctx_playlist_t;
static int parse_playlist(const char *json, void *ctx)
{
    return ncm_resp_liked_playlist(json, ((ctx_playlist_t *)ctx)->out);
}

typedef struct { uint64_t *ids; size_t max; size_t *count; uint32_t *total; } ctx_ids_t;
static int parse_ids(const char *json, void *ctx)
{
    ctx_ids_t *c = ctx;
    return ncm_resp_playlist_track_ids(json, c->ids, c->max, c->count, c->total);
}

typedef struct { ncm_song_info_t *out; size_t max; size_t *count; size_t *skipped; } ctx_songs_t;
static int parse_songs(const char *json, void *ctx)
{
    ctx_songs_t *c = ctx;
    return ncm_resp_songs_detail(json, c->out, c->max, c->count, c->skipped);
}
static int parse_daily(const char *json, void *ctx)
{
    ctx_songs_t *c = ctx;
    return ncm_resp_daily_songs(json, c->out, c->max, c->count, c->skipped);
}

typedef struct { ncm_song_url_t *out; } ctx_url_t;
static int parse_url(const char *json, void *ctx)
{
    return ncm_resp_song_url(json, ((ctx_url_t *)ctx)->out);
}

esp_err_t ncm_api_liked_playlist(const char *cookie, uint64_t uid, ncm_playlist_t *out)
{
    if (cookie == NULL || out == NULL) return ESP_ERR_INVALID_ARG;
    char form[96], body[128];
    snprintf(form, sizeof(form), "uid=%llu&limit=30&offset=0&includeVideo=true", (unsigned long long)uid);
    snprintf(body, sizeof(body),
             "{\"uid\":%llu,\"limit\":30,\"offset\":0,\"includeVideo\":true,\"csrf_token\":\"\"}",
             (unsigned long long)uid);
    ctx_playlist_t ctx = { out };
    return ncm_call(NCM_PATH_PLAYLISTS, NCM_PATH_PLAYLISTS_W, form, body, NCM_API_PLAYLIST, cookie,
                    NCM_LIB_RESP_MAX, parse_playlist, &ctx);
}

/* "喜欢的音乐"的歌曲 id(主路径): 响应只有几 KB。limit 参数在这里也试过没有用(服务器照样回全部
 * 歌单), 所以下面"歌单列表 + 歌单详情"那条兜底路一上来就是 150KB */
typedef struct { uint64_t *ids; size_t max; size_t *count; } ctx_like_t;
static int parse_like(const char *json, void *ctx)
{
    ctx_like_t *c = ctx;
    return ncm_resp_like_ids(json, c->ids, c->max, c->count);
}

esp_err_t ncm_api_liked_ids(const char *cookie, uint64_t uid, uint64_t *ids, size_t max, size_t *count)
{
    if (cookie == NULL || ids == NULL || count == NULL) return ESP_ERR_INVALID_ARG;
    char form[64], body[64];
    snprintf(form, sizeof(form), "uid=%llu", (unsigned long long)uid);
    snprintf(body, sizeof(body), "{\"uid\":%llu,\"csrf_token\":\"\"}", (unsigned long long)uid);
    ctx_like_t ctx = { ids, max, count };
    return ncm_call(NCM_PATH_LIKELIST, NCM_PATH_LIKELIST_W, form, body, NCM_API_LIKELIST, cookie,
                    NCM_LIB_RESP_MAX, parse_like, &ctx);
}

esp_err_t ncm_api_track_ids_n(const char *cookie, uint64_t playlist_id, int n,
                            uint64_t *ids, size_t max, size_t *count, uint32_t *total)
{
    char form[96], body[128];
    snprintf(form, sizeof(form), "id=%llu&n=%d&s=0", (unsigned long long)playlist_id, n);
    snprintf(body, sizeof(body), "{\"id\":%llu,\"n\":%d,\"s\":0,\"csrf_token\":\"\"}",
             (unsigned long long)playlist_id, n);
    ctx_ids_t ctx = { ids, max, count, total };
    return ncm_call(NCM_PATH_TRACKIDS, NCM_PATH_TRACKIDS_W, form, body, NCM_API_TRACKIDS, cookie,
                    NCM_LIB_RESP_MAX, parse_ids, &ctx);
}

esp_err_t ncm_api_playlist_song_ids(const char *cookie, uint64_t playlist_id, uint64_t *ids,
                                   size_t max, size_t *count, uint32_t *total)
{
    if (cookie == NULL || ids == NULL || count == NULL) return ESP_ERR_INVALID_ARG;
    return ncm_api_track_ids_n(cookie, playlist_id, NCM_TRACKIDS_N, ids, max, count, total);
}

/* 批量歌曲详情的请求参数 c: '[{"id":1},{"id":2},…]' */
esp_err_t ncm_api_detail_bodies(const uint64_t *ids, size_t n, char **json_body, char **form)
{
    cJSON *arr = cJSON_CreateArray();
    if (arr == NULL) return ESP_ERR_NO_MEM;
    for (size_t i = 0; i < n; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON *v = cJSON_CreateNumber((double)ids[i]);
        if (it == NULL || v == NULL || !cJSON_AddItemToObject(it, "id", v) || !cJSON_AddItemToArray(arr, it)) {
            cJSON_Delete(arr);
            return ESP_ERR_NO_MEM;
        }
    }
    char *ctext = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (ctext == NULL) return ESP_ERR_NO_MEM;

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) { free(ctext); return ESP_ERR_NO_MEM; }
    cJSON_AddStringToObject(root, "c", ctext);
    cJSON_AddStringToObject(root, "csrf_token", "");
    *json_body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    size_t cap = strlen(ctext) * 3 + 8;
    *form = malloc(cap);
    if (*form != NULL) {
        char *p = *form;
        memcpy(p, "c=", 2);
        ncm_resp_url_encode(p + 2, cap - 2, ctext);
    }
    free(ctext);
    if (*json_body == NULL || *form == NULL) {
        free(*json_body);
        free(*form);
        *json_body = *form = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t ncm_api_songs_detail(const char *cookie, const uint64_t *ids, size_t n,
                              ncm_song_info_t *out, size_t max, size_t *count, size_t *skipped)
{
    if (cookie == NULL || ids == NULL || out == NULL || count == NULL || n == 0 || n > 1000) {
        return ESP_ERR_INVALID_ARG;
    }
    char *json_body = NULL, *form = NULL;
    esp_err_t err = ncm_api_detail_bodies(ids, n, &json_body, &form);
    if (err != ESP_OK) return err;
    ctx_songs_t ctx = { out, max, count, skipped };
    err = ncm_call(NCM_PATH_DETAIL, NCM_PATH_DETAIL_W, form, json_body, NCM_API_DETAIL, cookie,
                   NCM_LIB_RESP_MAX, parse_songs, &ctx);
    free(json_body);
    free(form);
    return err;
}

esp_err_t ncm_api_song_url(uint64_t song_id, const char *cookie, ncm_song_url_t *out)
{
    if (cookie == NULL || out == NULL || song_id == 0) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    out->code = -1;
    char form[96], body[128];
    snprintf(form, sizeof(form), "ids=%%5B%llu%%5D&br=%d", (unsigned long long)song_id, NCM_URL_BR);
    snprintf(body, sizeof(body), "{\"ids\":\"[%llu]\",\"br\":%d,\"csrf_token\":\"\"}",
             (unsigned long long)song_id, NCM_URL_BR);
    ctx_url_t ctx = { out };
    return ncm_call(NCM_PATH_SONGURL, NCM_PATH_SONGURL_W, form, body, NCM_API_URL, cookie,
                   NCM_LIB_RESP_MAX, parse_url, &ctx);
}

/* ==================== 2026-11-30 界面重新设计新增 ==================== */

esp_err_t ncm_api_daily_songs(const char *cookie, ncm_song_info_t *out, size_t max,
                              size_t *count, size_t *skipped)
{
    if (cookie == NULL || out == NULL || count == NULL) return ESP_ERR_INVALID_ARG;
    ctx_songs_t ctx = { out, max, count, skipped };
    /* 口径照 api-enhanced 的 recommend_songs: 只有一个可省的 afresh 参数。板上实测 weapi 发法一次通 */
    return ncm_call(NCM_PATH_RECOMMEND, NCM_PATH_RECOMMEND_W, "", "{\"csrf_token\":\"\"}", NCM_API_RECOMMEND,
                    cookie, NCM_LIB_RESP_MAX, parse_daily, &ctx);
}

typedef struct { ncm_lyric_resp_t *out; } ctx_lyric_t;
static int parse_lyric(const char *json, void *ctx)
{
    return ncm_resp_lyric(json, ((ctx_lyric_t *)ctx)->out);
}

esp_err_t ncm_api_lyric(uint64_t song_id, const char *cookie, ncm_lyric_resp_t *out)
{
    if (cookie == NULL || out == NULL || song_id == 0) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    char form[96], body[160];
    snprintf(form, sizeof(form), "id=%llu&lv=-1&kv=-1&tv=-1", (unsigned long long)song_id);
    snprintf(body, sizeof(body),
             "{\"id\":%llu,\"lv\":-1,\"kv\":-1,\"tv\":-1,\"_nmclfl\":1,\"csrf_token\":\"\"}",
             (unsigned long long)song_id);
    ctx_lyric_t ctx = { out };
    esp_err_t err = ncm_call(NCM_PATH_LYRIC, NCM_PATH_LYRIC_W, form, body, NCM_API_LYRIC, cookie,
                             NCM_LYRIC_RESP_MAX, parse_lyric, &ctx);
    if (err != ESP_OK) ncm_lyric_resp_free(out);      /* 换发法重试的那一次会覆盖, 别漏 */
    return err;
}
