/*
 * app_session.h —— 网易云登录态(L3; DESIGN.md §5.2)
 *
 * 管一件事: 设备此刻有没有一份有效的网易云登录 cookie; 没有时怎样用二维码拿到它。
 *
 *   联网 → 存储里有登录态就先向服务器确认(有效 = 已登录); 没有就取二维码 key 画到屏上 →
 *   用户用网易云音乐 App 扫码 → 每 2 秒查一次 → 授权成功后用新 cookie 取昵称并确认有效 →
 *   交给 credstore 加密落盘 → 已登录。登录态失效(账号接口说未登录): 删掉它, 回到扫码。
 *
 * 判定逻辑在 session_logic.c(纯 C, 宿主可测); 本组件的任务按它的决定执行网络请求和落盘。
 * 状态变化经事件总线 CUBE_EVT_LOGIN 发出(在本组件的任务里派发, 订阅者回调须短小)。
 *
 * 凭据纪律(DESIGN.md §5.2/§6): cookie 明文只在本组件任务发请求、落盘的那一瞬间存在, 用完
 * 即清; 不进日志、不进事件。credstore 只由本组件的任务访问(闪存读写要求内部 RAM 的栈)。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 启动(创建登录态任务)。须在 NVS 与 app_net 就绪之后调用; 幂等 */
esp_err_t app_session_start(void);

/* ---- 只读快照(任意任务可调) ---- */
bool app_session_logged_in(void);           /* 已确认登录有效 */
bool app_session_has_cookie(void);          /* 存储里有一条登录态(可能还没确认过) */
const char *app_session_nickname(void);     /* 已登录时的昵称; 否则是空串 */
uint64_t app_session_uid(void);

/* 取登录 cookie("MUSIC_U=…")的副本到 buf —— 给其他组件发登录态请求用(M3 的歌单、播放地址
 * 接口)。读存储的动作在登录态任务里执行, 所以调用方的栈在哪块内存都行; 会阻塞到它完成
 * (登录态任务正卡在一次网络请求上时最多约 12 秒)。未登录返回 ESP_ERR_NOT_FOUND。
 * 调用方用完自行清零 */
esp_err_t app_session_cookie(char *buf, size_t cap);

/* 用户点了"刷新二维码" / 退出登录(异步, 由登录态任务执行) */
void app_session_refresh_qr(void);
void app_session_logout(void);

/* 当前二维码的位图, 给屏幕画(格式见 ui_model.h 的约定: 1 位/模块, 行优先, 1 = 黑)。
 * 没有二维码时 *bits = NULL。缓冲由本组件持有: 新码生成后旧缓冲至少再保留一代, 所以这里
 * 取到的指针在下一张码生成之前一直有效 */
void app_session_qr(const uint8_t **bits, uint8_t *size);

/* ---- 以下是快照读取(任意任务可调; 都不含 cookie)。屏幕后端在收不到事件时靠它们补齐 ---- */
uint8_t app_session_state(void);            /* cube_login_state_t */
bool app_session_can_refresh(void);         /* "刷新二维码"按钮该出现 */

/* ---- CLI 排障用(都不含 cookie) ---- */
const char *app_session_state_word(void);
void app_session_state_text(char *buf, size_t cap);
int app_session_cookie_version(void);       /* credstore 里那条登录态的版本号; 没有 = 0 */
bool app_session_store_ready(void);         /* credstore 初始化成功 */
unsigned app_session_stack_high_water(void);/* 登录态任务做各类动作时的最小栈高水位 */
const char *app_session_transport(void);    /* 登录接口走哪条路: weapi / 明文 api */

#ifdef __cplusplus
}
#endif
