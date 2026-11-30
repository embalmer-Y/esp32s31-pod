/*
 * ncm_lib_api.h —— 网易云的歌单接口: 用户歌单列表、歌单的全部歌曲 id、歌曲详情(分批)、每日推荐、取播放地址、歌词、
 * "喜欢的歌曲"列表(组件私有: 只在 app_ncm 内用; 2026-11-29 架构重构批次 C 从 app_ncm.c 拆出)
 *
 * 接口口径照 api-enhanced 的 module_user_playlist / playlist_detail / song_detail / song_url
 * (路径、参数、各自的加密方式), 见 DESIGN.md §5.3 的表。都要登录态(cookie 罐); 真实返回形态是
 * 2026-11-28 在已登录的板上探测后定下来的(docs/开发台账.md 批次 M3)。
 *
 * 发法: 每个接口起初照 api-enhanced 的口径, 回应看不懂就换另一种发法再试一次, 之后记住成功的那个。
 * 全部同步阻塞, 只在栈不碰闪存的任务里调(ncm 任务 / 播放器任务 / 控制台任务)。
 *
 * 纪律: 日志不打播放地址(带签名参数), 只有返回码、格式、码率、大小、有效期。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>

#include "app_ncm.h"         /* ncm_transport_t */
#include "ncm_resp.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NCM_TRACKIDS_N      1           /* 歌单详情请求里的 n: 只要 id, 详情另取(DESIGN.md §5.3 的表) */
#define NCM_DETAIL_N        100000      /* 只给探测用: 与 n=1 对比 */
#define NCM_LIB_TIMEOUT_MS  30000       /* 歌单请求的收发超时: 丢包路径上一次停顿可能超过 12 秒 */
#define NCM_URL_BR          320000      /* 取播放地址要的码率: 999000 给 VIP 账号的是 FLAC, 播放器只解 MP3 */
#define NCM_LIB_RESP_MAX    (4 * 1024 * 1024)
#define NCM_LIB_SONG_MAX    10000       /* 最多载入多少首(歌单再大也只取这些) */
#define NCM_LYRIC_RESP_MAX  (64 * 1024)  /* 歌词响应的上限(实测 4KB, 带翻译的长歌也就十几 KB) */
#define NCM_HOT_PLAYLIST_ID 3778678ULL  /* 网易云"热歌榜"的歌单 id(榜单就是一个歌单; 2026-11-30 板上探测) */

#define NCM_PATH_PLAYLISTS   "/api/user/playlist"
#define NCM_PATH_PLAYLISTS_W "/weapi/user/playlist"
#define NCM_PATH_TRACKIDS    "/api/v6/playlist/detail"
#define NCM_PATH_TRACKIDS_W  "/weapi/v6/playlist/detail"
#define NCM_PATH_DETAIL      "/api/v3/song/detail"
#define NCM_PATH_DETAIL_W    "/weapi/v3/song/detail"
#define NCM_PATH_SONGURL     "/api/song/enhance/player/url"
#define NCM_PATH_SONGURL_W   "/weapi/song/enhance/player/url"
#define NCM_PATH_LIKELIST     "/api/song/like/get"
#define NCM_PATH_LIKELIST_W   "/weapi/song/like/get"
/* 2026-11-30 界面重新设计新增: 口径照 api-enhanced 的 recommend_songs / lyric, 真机验证见 ncm_probe.c 的 7 / 8 两步 */
#define NCM_PATH_RECOMMEND    "/api/v3/discovery/recommend/songs"
#define NCM_PATH_RECOMMEND_W  "/weapi/v3/discovery/recommend/songs"
#define NCM_PATH_LYRIC        "/api/song/lyric"
#define NCM_PATH_LYRIC_W      "/weapi/song/lyric"

/* 取"喜欢的音乐"歌单: 用户歌单列表里 specialType == 5 的那个。响应大小看用户有几个歌单
 * (2026-11-28 板上实测 44 个歌单 91KB; limit 参数服务器不理) */
esp_err_t ncm_api_liked_playlist(const char *cookie, uint64_t uid, ncm_playlist_t *out);

/* "喜欢的歌曲"列表(响应只有几 KB, 但顺序和 App 里的歌单不一样 —— 2026-11-28 板上对比: 369 首里只有
 * 1 首位置相同), 只作歌单那条路不通时的兜底。*count = 写入的个数 */
esp_err_t ncm_api_liked_ids(const char *cookie, uint64_t uid, uint64_t *ids, size_t max, size_t *count);

/* 歌单的全部歌曲 id(一次请求; 主路径, 顺序就是 App 里的顺序)。n=1 时响应里只有 id, 不带每首的
 * 详情(2026-11-28 板上实测: 369 首拿全, 64KB)。*total 是歌单里的歌曲数; *total 大于 *count = 没拿全 */
esp_err_t ncm_api_playlist_song_ids(const char *cookie, uint64_t playlist_id, uint64_t *ids,
                                    size_t max, size_t *count, uint32_t *total);
/* 同上, n 由调用方定(探测用) */
esp_err_t ncm_api_track_ids_n(const char *cookie, uint64_t playlist_id, int n,
                              uint64_t *ids, size_t max, size_t *count, uint32_t *total);

/* 分批取歌曲详情(n 最多 1000): 名字、第一位歌手、时长、可播性提示 */
esp_err_t ncm_api_songs_detail(const char *cookie, const uint64_t *ids, size_t n,
                               ncm_song_info_t *out, size_t max, size_t *count, size_t *skipped);
/* 歌曲详情的请求参数 c: '[{"id":1},{"id":2},…]'。*json_body / *form malloc, 调用方 free(探测用) */
esp_err_t ncm_api_detail_bodies(const uint64_t *ids, size_t n, char **json_body, char **form);

/* 取一首歌的播放地址(DESIGN.md §5.4: 旧接口, 带登录态)。返回 ESP_OK = 问到了结论, 能不能播看
 * out->ok; ESP_ERR_* 是请求本身失败(网络)。地址已剥离 query */
esp_err_t ncm_api_song_url(uint64_t song_id, const char *cookie, ncm_song_url_t *out);

/* 每日推荐歌曲(2026-11-30 板上实测: 30 首, 约 70KB, weapi)。可播性不知道(响应不带 privileges) */
esp_err_t ncm_api_daily_songs(const char *cookie, ncm_song_info_t *out, size_t max,
                              size_t *count, size_t *skipped);

/* 一首歌的歌词。ESP_OK = 问到了结论(有没有歌词看 out->no_lyric / out->has_lyric)。*out 里的正文是 malloc 的,
 * 用 ncm_lyric_resp_free 释放 */
esp_err_t ncm_api_lyric(uint64_t song_id, const char *cookie, ncm_lyric_resp_t *out);

/* ---- 探测用(CLI `ncm probe`): 每个接口上次成功的发法 ---- */
typedef enum {
    NCM_API_PLAYLIST = 0,      /* user/playlist:            api-enhanced 用 weapi */
    NCM_API_TRACKIDS,          /* v6/playlist/detail:       默认(明文) */
    NCM_API_DETAIL,            /* v3/song/detail:           api-enhanced 用 weapi */
    NCM_API_URL,               /* song/enhance/player/url:  默认(明文) */
    NCM_API_LIKELIST,          /* song/like/get:            默认(明文) */
    NCM_API_RECOMMEND,         /* v3/discovery/recommend/songs: api-enhanced 用 weapi */
    NCM_API_LYRIC,             /* song/lyric:               api-enhanced 没指定(默认 weapi) */
} ncm_api_kind_t;

ncm_transport_t ncm_api_transport(ncm_api_kind_t kind);

#define NCM_SHAPE_LOG_MAX   1400        /* 响应"长什么样"的描述上限(解析失败 / 探测时打日志用) */

#ifdef __cplusplus
}
#endif
