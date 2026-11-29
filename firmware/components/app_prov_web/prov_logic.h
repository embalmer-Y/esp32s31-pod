/*
 * prov_logic.h —— 网页配网的判定逻辑(纯 C, 无 IDF 依赖; 宿主可测)
 *
 * app_prov_web 只负责采样(收 HTTP 请求、收 WiFi 事件、计时)和派发, 规则全在本文件:
 *   - 窗口状态机: 等手机 → (手机连上) → 试连中 → 成功 / 失败(回到等手机重试); 试连超时判定;
 *   - 提交内容的校验: 选中热点的加密方式、密码长度、手输热点名的长度;
 *   - WiFi 断开原因码 → 给人看的原因; 状态 → 给人看的文案; 热点名显示前的 UTF-8 净化。
 * 文案是中文 UTF-8。原因码的数值与 ESP-IDF 的 wifi_err_reason_t(WIFI_REASON_*) 一致。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 热点加密方式分类(平台层把 wifi_authmode_t 映射进来) */
typedef enum {
    PROV_SEC_OPEN = 0,       /* 开放网络, 不需要密码 */
    PROV_SEC_PSK,            /* WPA / WPA2 / WPA3 个人版: 密码 8~63 字节, 或 64 位十六进制 */
    PROV_SEC_UNKNOWN,        /* 手输热点名: 加密方式未知, 按密码长度推 */
    PROV_SEC_UNSUPPORTED,    /* WEP / 企业版 / 其他: 首版不支持 */
} prov_sec_t;

/* 校验结果 */
typedef enum {
    PROV_OK = 0,
    PROV_CHK_NO_AP,          /* 没有选热点, 也没有手输名字 */
    PROV_CHK_BAD_SSID,       /* 热点名长度不对 */
    PROV_CHK_NO_SUCH_AP,     /* 选中的序号不在最近的扫描结果里 */
    PROV_CHK_SEC_UNSUPPORTED,/* 热点的加密方式设备不支持 */
    PROV_CHK_PASS_REQUIRED,  /* 这个热点需要密码 */
    PROV_CHK_PASS_TOO_SHORT, /* 密码太短 */
    PROV_CHK_PASS_TOO_LONG,  /* 密码太长 */
    PROV_CHK_PASS_NOT_NEEDED,/* 开放网络不要填密码 */
} prov_check_t;

/* 窗口状态(数值与 cube_prov_state_t 一致) */
typedef enum {
    PROV_ST_STOPPED = 0,
    PROV_ST_WAIT_PHONE,
    PROV_ST_PHONE_CONNECTED,
    PROV_ST_CONNECTING,
    PROV_ST_FAILED,
    PROV_ST_SUCCESS,
} prov_state_t;

typedef struct {
    prov_state_t state;
    int8_t     phone_cnt;      /* 当前连着热点的手机数 */
    uint32_t   elapsed_ms;     /* 当前状态已经持续的时间(试连超时用) */
    int        fail_reason;    /* 最近一次试连失败的原因码(0 = 没有原因码) */
    bool       fail_timeout;   /* 最近一次失败是超时(一直没等到结果) */
    bool       ever_tried;     /* 这个窗口里提交过至少一次 */
} prov_logic_t;

/* ==================== 状态机 ==================== */
void prov_logic_init(prov_logic_t *l);
void prov_logic_open(prov_logic_t *l);                      /* 开窗 → 等手机 */
void prov_logic_close(prov_logic_t *l);                     /* 关窗 → 已关闭 */
void prov_logic_phone(prov_logic_t *l, bool connected);     /* 有手机连上/离开热点 */
bool prov_logic_can_submit(const prov_logic_t *l);          /* 现在能不能接受一次提交 */
void prov_logic_submit(prov_logic_t *l);                    /* → 试连中 */
/* 周期调用(采样方每个周期喂一次): 试连中累计时间, 超过 connect_timeout_ms 判超时失败。
 * 返回 true = 这一次 tick 触发了超时失败(调用方据此让 WiFi 驱动放弃这次连接) */
bool prov_logic_tick(prov_logic_t *l, uint32_t dt_ms, uint32_t connect_timeout_ms);
/* 驱动的结果。返回 true = 状态变了 */
bool prov_logic_result_ip(prov_logic_t *l);                        /* 拿到 IP → 成功 */
bool prov_logic_result_disconnected(prov_logic_t *l, int reason);   /* 掉线 → 失败 */
/* 试连已出结果(成功或失败) */
bool prov_logic_is_final(const prov_logic_t *l);

/* ==================== 提交内容的校验 ==================== */
/* 手输的热点名: 1~32 字节, 不能含 NUL、首尾不能是空白 */
prov_check_t prov_check_ssid(const char *ssid);
/* 所选热点的加密方式设备支不支持 */
/* 扫描结果里的 wifi_authmode_t 数值 → 我们支持的类别(2026-11-29 从 prov_web.c 挪进来, 好做宿主测试) */
prov_sec_t prov_sec_from_auth(uint8_t auth);

prov_check_t prov_check_sec(prov_sec_t sec);
/* 密码: 开放网络必须为空; 其余 8~64 字节(63 以内是口令, 64 是十六进制形式的密钥), 不能含 NUL */
prov_check_t prov_check_pass(prov_sec_t sec, const char *pass);

/* ==================== 文案 ==================== */
const char *prov_check_text(prov_check_t c);
/* 试连失败的原因: 优先判超时(一直没等到结果), 否则按原因码翻译; 认不出的原因码写成
 * "连接失败(代码 N)"。结果写进 buf(NUL 结尾)并返回 buf */
const char *prov_fail_text(int reason, bool timeout, char *buf, size_t cap);
/* 屏幕用的短版失败原因(圆形屏一行放不下长句; 完整原因给手机看): 不超过 9 个汉字 */
const char *prov_fail_short(int reason, bool timeout, char *buf, size_t cap);
/* 状态给屏幕看的一句话 */
const char *prov_state_text(prov_state_t st);
/* 给网页的短状态词(wait / phone / connecting / failed / success) */
const char *prov_state_word(prov_state_t st);
/* 信号强度分 4 档: 3 很强 / 2 较强 / 1 一般 / 0 较弱 */
int prov_rssi_bars(int rssi);

/* ==================== 热点名显示 ==================== */
/* 把热点名拷给浏览器/屏幕显示前净化成合法 UTF-8: 非法字节序列逐字节换成 U+FFFD(�),
 * 控制字符换成 '?'。src 是原始字节(最长 32 字节, 不要求 NUL 结尾, 由 src_len 给出);
 * 输出写到 dst(NUL 结尾), 容量至少 src_len*3+1。返回 dst。
 * 注意: 净化后的名字【只用于显示】—— 提交时按序号用原始字节, 否则连不上 */
char *prov_sanitize_utf8(const char *src, size_t src_len, char *dst, size_t dst_cap);

#ifdef __cplusplus
}
#endif
