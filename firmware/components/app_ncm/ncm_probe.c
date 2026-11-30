/*
 * ncm_probe.c —— 控制台的探测命令(CLI `ncm probe <0-6>`; 2026-11-29 架构重构批次 C 从 app_ncm.c 拆出)
 *
 * 纯调试: 逐个接口发一次, 记响应的大小、顶层 code、形态(不含歌曲内容)。2026-11-28 定歌单几个接口的
 * 返回形态时用的就是它。跑在 ncm 任务里(由 ncm_library.c 的任务循环调), 要登录态。
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "cubecore.h"               /* cube_wipe */
#include "ncm_http.h"
#include "ncm_lib_api.h"
#include "ncm_probe.h"

static const char *TAG = "ncm";

/* 逐个接口发一次, 记响应的大小、顶层 code、形态(不含歌曲内容) */
static void probe_one(const char *name, const char *path_plain, const char *path_weapi,
                      const char *form, const char *json_body, ncm_transport_t want, const char *cookie,
                      char *shape_out, size_t shape_cap)
{
    ncm_transport_t order[2] = { want, (want == NCM_T_PLAIN) ? NCM_T_WEAPI : NCM_T_PLAIN };
    for (int i = 0; i < 2; i++) {
        ncm_transport_t t = order[i];
        ncm_set_cookies_t sc = {0};
        ncm_req_t req = { .cookie = cookie, .sc = &sc, .resp_max = NCM_LIB_RESP_MAX,
                          .timeout_ms = NCM_LIB_TIMEOUT_MS };
        char *resp = NULL;
        int64_t t0 = esp_timer_get_time();
        esp_err_t err = ncm_post(t == NCM_T_PLAIN ? path_plain : path_weapi,
                                 t == NCM_T_PLAIN ? form : json_body, t, &req, &resp);
        ncm_set_cookies_free(&sc);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "probe %s via %s: %s", name, t == NCM_T_PLAIN ? "plain" : "weapi",
                     esp_err_to_name(err));
            continue;
        }
        int code = ncm_resp_code(resp, 0);
        ESP_LOGI(TAG, "probe %s via %s: %u bytes, code %d, %d ms", name,
                 t == NCM_T_PLAIN ? "plain" : "weapi", (unsigned)strlen(resp), code,
                 (int)((esp_timer_get_time() - t0) / 1000));
        ncm_resp_shape(resp, 4, shape_out, shape_cap);
        size_t len = strlen(shape_out);
        for (size_t off = 0; off < len; off += 200) {
            ESP_LOGI(TAG, "  %.*s", (int)((len - off) < 200 ? (len - off) : 200), shape_out + off);
        }
        free(resp);
        if (code == 200) return;                /* 通了就不再试另一种发法 */
    }
}

void ncm_probe_run(int step, const ncm_deps_t *deps, const uint64_t *first_ids, size_t n_first)
{
    char cookie[NCM_COOKIE_MAX];
    esp_err_t err = deps->get_cookie(cookie, NCM_COOKIE_MAX);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "probe %d: no login cookie (%s)", step, esp_err_to_name(err));
        return;
    }
    char *shape = malloc(NCM_SHAPE_LOG_MAX);
    if (shape == NULL) return;
    ncm_playlist_t pl;
    uint64_t uid = deps->get_uid();
    char form[96], body[128];
    if (step == 1 || step == 0) {
        snprintf(form, sizeof(form), "uid=%llu&limit=30&offset=0&includeVideo=true", (unsigned long long)uid);
        snprintf(body, sizeof(body),
                 "{\"uid\":%llu,\"limit\":30,\"offset\":0,\"includeVideo\":true,\"csrf_token\":\"\"}",
                 (unsigned long long)uid);
        probe_one("user/playlist", NCM_PATH_PLAYLISTS, NCM_PATH_PLAYLISTS_W, form, body,
                  ncm_api_transport(NCM_API_PLAYLIST), cookie, shape, NCM_SHAPE_LOG_MAX);
    }
    if (step == 2 || step == 0) {
        if (ncm_api_liked_playlist(cookie, uid, &pl) != ESP_OK) {
            ESP_LOGW(TAG, "probe: liked playlist not found");
        } else {
            /* 歌单详情: 先试 n=1(响应里只有歌曲 id, 不带每首的详情); 拿不全再试 n=100000
             * (api-enhanced 的口径; 大歌单的响应有上 MB) */
            uint64_t *ids = heap_caps_malloc(NCM_LIB_SONG_MAX * sizeof(uint64_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (ids != NULL) {
                const int ns[] = { 1, NCM_DETAIL_N };
                bool complete = false;
                for (size_t k = 0; k < 2 && !complete; k++) {
                    snprintf(form, sizeof(form), "id=%llu&n=%d&s=0", (unsigned long long)pl.id, ns[k]);
                    snprintf(body, sizeof(body), "{\"id\":%llu,\"n\":%d,\"s\":0,\"csrf_token\":\"\"}",
                             (unsigned long long)pl.id, ns[k]);
                    char name[32];
                    snprintf(name, sizeof(name), "playlist/detail n=%d", ns[k]);
                    probe_one(name, NCM_PATH_TRACKIDS, NCM_PATH_TRACKIDS_W, form, body, ncm_api_transport(NCM_API_TRACKIDS),
                              cookie, shape, NCM_SHAPE_LOG_MAX);
                    size_t count = 0;
                    uint32_t total = 0;
                    if (ncm_api_track_ids_n(cookie, pl.id, ns[k], ids, NCM_LIB_SONG_MAX, &count, &total) == ESP_OK) {
                        ESP_LOGI(TAG, "  -> parsed: %u ids (max %u), trackCount %u", (unsigned)count,
                                 (unsigned)NCM_LIB_SONG_MAX, (unsigned)total);
                        complete = (uint32_t)count >= total;
                    }
                }
                free(ids);
            }
        }
    }
    if (step == 3 || step == 0) {
        /* 歌曲详情: 当前库里的前 3 首(库里没有就先不出; id 由调用方 —— 歌单的主人 —— 抄好了传进来) */
        if (n_first == 0) {
            ESP_LOGW(TAG, "probe: library empty, load it first (`ncm load`)");
        } else {
            char *jb = NULL, *fm = NULL;
            if (ncm_api_detail_bodies(first_ids, n_first, &jb, &fm) == ESP_OK) {
                probe_one("song/detail", NCM_PATH_DETAIL, NCM_PATH_DETAIL_W, fm, jb,
                          ncm_api_transport(NCM_API_DETAIL), cookie, shape, NCM_SHAPE_LOG_MAX);
                free(jb);
                free(fm);
            }
        }
    }
    if (step == 6) {
        /* 顺序对比: 喜欢列表 vs 歌单详情的 trackIds(两种拿法给出的顺序是不是同一条、是不是相反) */
        uint64_t *a = heap_caps_malloc(NCM_LIB_SONG_MAX * sizeof(uint64_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        uint64_t *b = heap_caps_malloc(NCM_LIB_SONG_MAX * sizeof(uint64_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        size_t na = 0, nb = 0;
        uint32_t total = 0;
        if (a == NULL || b == NULL ||
            ncm_api_liked_ids(cookie, uid, a, NCM_LIB_SONG_MAX, &na) != ESP_OK ||
            ncm_api_liked_playlist(cookie, uid, &pl) != ESP_OK ||
            ncm_api_playlist_song_ids(cookie, pl.id, b, NCM_LIB_SONG_MAX, &nb, &total) != ESP_OK) {
            ESP_LOGW(TAG, "order: request failed");
        } else {
            size_t same = 0, rev = 0, common = 0;
            for (size_t i = 0; i < na && i < nb; i++) {
                if (a[i] == b[i]) same++;
                if (a[i] == b[nb - 1 - i]) rev++;
            }
            for (size_t i = 0; i < na; i++) {
                for (size_t j = 0; j < nb; j++) {
                    if (a[i] == b[j]) { common++; break; }
                }
            }
            ESP_LOGI(TAG, "order: liked %u, playlist %u, common %u; same position %u, reversed position %u",
                     (unsigned)na, (unsigned)nb, (unsigned)common, (unsigned)same, (unsigned)rev);
            for (int k = 0; k < 5; k++) {
                ESP_LOGI(TAG, "order: [%d] liked %llu  playlist %llu  playlist-rev %llu", k,
                         (unsigned long long)(k < (int)na ? a[k] : 0), (unsigned long long)(k < (int)nb ? b[k] : 0),
                         (unsigned long long)(k < (int)nb ? b[nb - 1 - (size_t)k] : 0));
            }
        }
        free(a);
        free(b);
    }
    if (step == 7) {
        /* 每日推荐歌曲(2026-11-30 界面重新设计): api-enhanced 的 recommend_songs —— 只带一个 afresh(可省) */
        probe_one("discovery/recommend/songs", NCM_PATH_RECOMMEND, NCM_PATH_RECOMMEND_W, "",
                  "{\"csrf_token\":\"\"}", ncm_api_transport(NCM_API_RECOMMEND), cookie, shape, NCM_SHAPE_LOG_MAX);
    }
    if (step == 8) {
        /* 歌词: 库里的第 0 首。响应里有歌词正文, 日志只打结构(ncm_resp_shape 不打字符串的值) */
        if (n_first == 0) {
            ESP_LOGW(TAG, "probe: library empty, load it first (`ncm load`)");
        } else {
            uint64_t id = first_ids[0];
            snprintf(form, sizeof(form), "id=%llu&lv=-1&kv=-1&tv=-1", (unsigned long long)id);
            snprintf(body, sizeof(body), "{\"id\":%llu,\"lv\":-1,\"kv\":-1,\"tv\":-1,\"_nmclfl\":1,\"csrf_token\":\"\"}",
                     (unsigned long long)id);
            probe_one("song/lyric", NCM_PATH_LYRIC, NCM_PATH_LYRIC_W, form, body,
                      ncm_api_transport(NCM_API_LYRIC), cookie, shape, NCM_SHAPE_LOG_MAX);
        }
    }
    if (step == 9) {
        /* 热歌榜(用户 2026-11-30 定: "热门歌曲" = 平台的热门歌曲): 网易云的热歌榜是一个歌单(id 3778678), 走"歌单详情 → 歌曲详情" */
        uint64_t *ids = heap_caps_malloc(NCM_LIB_SONG_MAX * sizeof(uint64_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        ncm_song_info_t *songs = heap_caps_calloc(1000, sizeof(ncm_song_info_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        size_t n = 0, got = 0, skipped = 0;
        uint32_t total = 0;
        esp_err_t err = ESP_ERR_NO_MEM;
        if (ids != NULL && songs != NULL) {
            snprintf(form, sizeof(form), "id=%llu&n=%d&s=0", NCM_HOT_PLAYLIST_ID, NCM_TRACKIDS_N);
            snprintf(body, sizeof(body), "{\"id\":%llu,\"n\":%d,\"s\":0,\"csrf_token\":\"\"}",
                     NCM_HOT_PLAYLIST_ID, NCM_TRACKIDS_N);
            probe_one("hot toplist (playlist/detail)", NCM_PATH_TRACKIDS, NCM_PATH_TRACKIDS_W, form, body,
                      ncm_api_transport(NCM_API_TRACKIDS), cookie, shape, NCM_SHAPE_LOG_MAX);
            err = ncm_api_track_ids_n(cookie, NCM_HOT_PLAYLIST_ID, NCM_TRACKIDS_N, ids, NCM_LIB_SONG_MAX, &n, &total);
            if (err == ESP_OK) {
                ESP_LOGI(TAG, "  -> hot: %u ids (trackCount %u)", (unsigned)n, (unsigned)total);
                err = ncm_api_songs_detail(cookie, ids, n > 1000 ? 1000 : n, songs, 1000, &got, &skipped);
                if (err == ESP_OK) {
                    ESP_LOGI(TAG, "  -> hot: %u songs with details (%u skipped); first: playable_hint %d, %u ms",
                             (unsigned)got, (unsigned)skipped, (int)songs[0].playable, (unsigned)songs[0].duration_ms);
                }
            }
        }
        if (err != ESP_OK) ESP_LOGW(TAG, "probe 9: hot list failed: %s", esp_err_to_name(err));
        free(ids);
        free(songs);
    }
    if (step == 5 || step == 0) {
        snprintf(form, sizeof(form), "uid=%llu", (unsigned long long)uid);
        snprintf(body, sizeof(body), "{\"uid\":%llu,\"csrf_token\":\"\"}", (unsigned long long)uid);
        probe_one("song/like/get", NCM_PATH_LIKELIST, NCM_PATH_LIKELIST_W, form, body,
                  ncm_api_transport(NCM_API_LIKELIST), cookie,
                  shape, NCM_SHAPE_LOG_MAX);
    }
    if (step == 4 || step == 0) {
        if (n_first == 0) {
            ESP_LOGW(TAG, "probe: library empty, load it first (`ncm load`)");
        } else {
            uint64_t id = first_ids[0];
            snprintf(form, sizeof(form), "ids=%%5B%llu%%5D&br=%d", (unsigned long long)id, NCM_URL_BR);
            snprintf(body, sizeof(body), "{\"ids\":\"[%llu]\",\"br\":%d,\"csrf_token\":\"\"}",
                     (unsigned long long)id, NCM_URL_BR);
            probe_one("song/url", NCM_PATH_SONGURL, NCM_PATH_SONGURL_W, form, body,
                      ncm_api_transport(NCM_API_URL), cookie,
                      shape, NCM_SHAPE_LOG_MAX);
        }
    }
    free(shape);
    cube_wipe(cookie, NCM_COOKIE_MAX);
    ESP_LOGI(TAG, "probe %d done (ncm stack high-water %u bytes)", step,
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
}
