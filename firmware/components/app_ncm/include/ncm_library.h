/*
 * ncm_library.h —— 网易云组件的歌单服务(L3; DESIGN.md §5.3)
 *
 * 一个常驻的 ncm 任务(栈在 PSRAM, 见 cube_tasks.h)是歌单数据的唯一主人:
 *   - 登录成功后自动载入"喜欢的音乐"(歌单列表 → 全部歌曲 id → 分批取详情, 边载入边对外可见);
 *   - 应答播放器"取一首歌的地址"的请求;
 *   - 控制台的排障命令(重新载入 / 丢掉 / 探测 / 填假歌)也丢给它做。
 * 别的任务只通过下面的只读接口拿数据、只往它的队列里丢请求(2026-11-29 之前"置灰"是跨任务直接写)。
 *
 * 登录 cookie 不在这里留存: 每次发请求前经 ncm_deps_t 取一份到栈上, 用完清零
 * (取的动作由登录态任务代做 —— 它的栈在内部 RAM, 可以读闪存; 本组件因此不依赖登录态组件)。
 *
 * 同一个组件里的登录接口在 app_ncm.h。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>
#include "freertos/FreeRTOS.h"      /* TickType_t */

#include "pod_events.h"            /* cube_lib_state_t */
#include "ncm_resp.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 登录态的来源(装配层负责接到 app_session 上 —— 本组件不反向依赖登录态组件) */
typedef struct {
    esp_err_t (*get_cookie)(char *buf, size_t cap);   /* app_session_cookie */
    uint64_t  (*get_uid)(void);                        /* app_session_uid */
    bool      (*logged_in)(void);                      /* app_session_logged_in */
} ncm_deps_t;

esp_err_t app_ncm_start(const ncm_deps_t *deps);   /* 创建 ncm 任务; 已登录则立即开始载入歌单 */
esp_err_t app_ncm_lib_reload(void);                /* 重新载入歌单 */
esp_err_t app_ncm_request_url(uint64_t song_id);  /* 请 ncm 任务去取一首歌的地址 */

/* 取地址的结果: err 是请求本身的结果(ESP_OK = 问到了结论); ok = 有可用的地址 */
typedef struct {
    uint64_t       song_id;
    esp_err_t      err;
    bool           ok;
    ncm_song_url_t url;
} ncm_url_result_t;

/* 领取一首歌的取地址结果(不等待): 领到返回 true 并清掉它; 还没回来返回 false —— 调用方按自己的节奏再来看。
 * 结果按歌的 id 各归各的: 2026-11-29 之前是一条大家共用的队列, 播放器和控制台会互相吃掉对方的结果 */
bool app_ncm_url_take(uint64_t song_id, ncm_url_result_t *out);

/* 播放器试过某一首: 取不到地址 → 记下来, 界面把这一行置灰(丢给 ncm 任务去做, 不等它) */
void app_ncm_lib_mark_unplayable(size_t index);

/* 只读快照(任意任务可调)。载入中(LOADING)count 是"已经拿到详情的首数", 取歌只对前面的序号有效;
 * NONE / ERROR 时 count 是 0、取歌返回 NULL。指针只在下一次载入开始之前有效: 载入一开始数组就换新,
 * 所以不要跨事件缓存它 */
cube_lib_state_t app_ncm_lib_state(void);
size_t app_ncm_lib_count(void);
const ncm_song_info_t *app_ncm_lib_song(size_t index);
/* 同上, 但是整首拷贝(给 LVGL 任务这类不能缓存指针的调用方); 拷贝期间数组不会被换掉 */
bool app_ncm_lib_song_copy(size_t index, ncm_song_info_t *out);
const ncm_playlist_t *app_ncm_lib_playlist(void);
const char *cube_lib_state_word(cube_lib_state_t st);
unsigned app_ncm_stack_high_water(void);                 /* ncm 任务的栈高水位(没动过 = 0xFFFFFFFF) */

/* 控制台排障: 往 ncm 任务丢一条命令并立刻返回(结果看日志)。cmd 用下面的值 */
enum {
    NCM_DEBUG_LOAD = 1,     /* 载入歌单 */
    NCM_DEBUG_UNLOAD = 2,   /* 丢掉歌单 */
    NCM_DEBUG_PROBE = 3,    /* 探测: arg = 0 全部 / 1 歌单列表 / 2 歌单详情(两种 n) / 3 歌曲详情 / 4 取址 / 5 喜欢列表 / 6 两种拿法的顺序对比 */
    NCM_DEBUG_FAKE = 4,     /* 往歌单里填 arg 首编造的歌(调界面用, 不用等网络; 下次真正载入会换掉) */
};
esp_err_t app_ncm_debug(int cmd, int64_t arg);

#ifdef __cplusplus
}
#endif
