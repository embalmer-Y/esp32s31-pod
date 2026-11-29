/*
 * prov_logic.c —— 网页配网的判定逻辑实现(规则说明见 prov_logic.h)
 */
#include "prov_logic.h"
#include "cube_util.h"      /* cube_utf8_seq_len: 热点名净化时的 UTF-8 校验 */

#include <stdio.h>
#include <string.h>

/* ==================== 状态机 ==================== */
void prov_logic_init(prov_logic_t *l)
{
    memset(l, 0, sizeof(*l));
}

void prov_logic_open(prov_logic_t *l)
{
    memset(l, 0, sizeof(*l));
    l->state = PROV_ST_WAIT_PHONE;
}

void prov_logic_close(prov_logic_t *l)
{
    l->state = PROV_ST_STOPPED;
    l->phone_cnt = 0;
    l->elapsed_ms = 0;
}

void prov_logic_phone(prov_logic_t *l, bool connected)
{
    if (connected) {
        if (l->phone_cnt < 100) l->phone_cnt++;
    } else if (l->phone_cnt > 0) {
        l->phone_cnt--;
    }
    /* 手机来/走, 只在这几个"等手机"的状态之间切换; 试连中不受影响 */
    if (l->phone_cnt > 0) {
        if (l->state == PROV_ST_WAIT_PHONE) {
            l->state = PROV_ST_PHONE_CONNECTED;
            l->elapsed_ms = 0;
        }
    } else {
        if (l->state == PROV_ST_PHONE_CONNECTED || l->state == PROV_ST_FAILED) {
            l->state = PROV_ST_WAIT_PHONE;     /* 手机走了: 失败提示不再有意义 */
            l->elapsed_ms = 0;
        }
    }
}

bool prov_logic_can_submit(const prov_logic_t *l)
{
    return l->state == PROV_ST_WAIT_PHONE || l->state == PROV_ST_PHONE_CONNECTED ||
           l->state == PROV_ST_FAILED;
}

void prov_logic_submit(prov_logic_t *l)
{
    if (!prov_logic_can_submit(l)) return;
    l->state = PROV_ST_CONNECTING;
    l->elapsed_ms = 0;
    l->ever_tried = true;
}

bool prov_logic_tick(prov_logic_t *l, uint32_t dt_ms, uint32_t connect_timeout_ms)
{
    if (l->state != PROV_ST_CONNECTING) {
        l->elapsed_ms = 0;
        return false;
    }
    if (l->elapsed_ms > 0xFFFFFFFFu - dt_ms) {
        l->elapsed_ms = 0xFFFFFFFFu;           /* 饱和 */
    } else {
        l->elapsed_ms += dt_ms;
    }
    if (l->elapsed_ms >= connect_timeout_ms) {
        l->state = PROV_ST_FAILED;
        l->fail_reason = 0;
        l->fail_timeout = true;
        l->elapsed_ms = 0;
        return true;
    }
    return false;
}

bool prov_logic_result_ip(prov_logic_t *l)
{
    if (l->state != PROV_ST_CONNECTING) return false;
    l->state = PROV_ST_SUCCESS;
    l->elapsed_ms = 0;
    return true;
}

bool prov_logic_result_disconnected(prov_logic_t *l, int reason)
{
    if (l->state != PROV_ST_CONNECTING) return false;
    l->state = PROV_ST_FAILED;
    l->fail_reason = reason;
    l->fail_timeout = false;
    l->elapsed_ms = 0;
    return true;
}

bool prov_logic_is_final(const prov_logic_t *l)
{
    return l->state == PROV_ST_SUCCESS || l->state == PROV_ST_FAILED;
}

/* ==================== 提交内容的校验 ==================== */
prov_check_t prov_check_ssid(const char *ssid)
{
    if (ssid == NULL) return PROV_CHK_NO_AP;
    size_t n = strlen(ssid);
    if (n == 0) return PROV_CHK_NO_AP;
    if (n > 32) return PROV_CHK_BAD_SSID;
    if (ssid[0] == ' ' || ssid[n - 1] == ' ') return PROV_CHK_BAD_SSID;   /* 多半是误输 */
    return PROV_OK;
}

prov_sec_t prov_sec_from_auth(uint8_t auth)
{
    switch (auth) {
        /* wifi_authmode_t 的数值(与 ESP-IDF 一致): 0 OPEN, 1 WEP, 2 WPA_PSK, 3 WPA2_PSK,
         * 4 WPA_WPA2_PSK, 5 ENTERPRISE, 6 WPA3_PSK, 7 WPA2_WPA3_PSK, 8 WAPI_PSK, 9 OWE */
        case 0:  return PROV_SEC_OPEN;
        case 2:
        case 3:
        case 4:
        case 6:
        case 7:
        case 8:  return PROV_SEC_PSK;
        default: return PROV_SEC_UNSUPPORTED;    /* WEP、企业版、OWE、DPP…首版不支持 */
    }
}

prov_check_t prov_check_sec(prov_sec_t sec)
{
    return (sec == PROV_SEC_UNSUPPORTED) ? PROV_CHK_SEC_UNSUPPORTED : PROV_OK;
}

prov_check_t prov_check_pass(prov_sec_t sec, const char *pass)
{
    size_t n = (pass != NULL) ? strlen(pass) : 0;
    if (sec == PROV_SEC_OPEN) return (n == 0) ? PROV_OK : PROV_CHK_PASS_NOT_NEEDED;
    if (n == 0) return PROV_CHK_PASS_REQUIRED;
    if (n < 8) return PROV_CHK_PASS_TOO_SHORT;
    if (n > 64) return PROV_CHK_PASS_TOO_LONG;
    if (n == 64) {
        /* 64 位只可能是"十六进制形式的密钥"(WPA2 规范), 否则超过了 63 位口令的上限 */
        for (size_t i = 0; i < n; i++) {
            char c = pass[i];
            bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            if (!hex) return PROV_CHK_PASS_TOO_LONG;
        }
    }
    return PROV_OK;
}

/* ==================== 文案 ==================== */
const char *prov_check_text(prov_check_t c)
{
    switch (c) {
    case PROV_OK:                 return "";
    case PROV_CHK_NO_AP:          return "请先选一个 WiFi";
    case PROV_CHK_BAD_SSID:       return "WiFi 名称长度应为 1 到 32 个字节";
    case PROV_CHK_NO_SUCH_AP:     return "选中的 WiFi 不在列表里了, 请重新扫描";
    case PROV_CHK_SEC_UNSUPPORTED:return "这个 WiFi 的加密方式设备不支持(WEP 或企业版)";
    case PROV_CHK_PASS_REQUIRED:  return "请填写 WiFi 密码";
    case PROV_CHK_PASS_TOO_SHORT: return "WiFi 密码至少 8 位";
    case PROV_CHK_PASS_TOO_LONG:  return "WiFi 密码最多 63 位";
    case PROV_CHK_PASS_NOT_NEEDED:return "这个 WiFi 不需要密码, 请把密码框留空";
    default:                      return "提交的内容不对";
    }
}

const char *prov_fail_text(int reason, bool timeout, char *buf, size_t cap)
{
    const char *s = NULL;
    if (timeout) {
        s = "连接超时, 没有收到路由器的答复";
    } else {
        switch (reason) {
        case 201: s = "找不到这个 WiFi, 请靠近路由器后重新扫描"; break;   /* NO_AP_FOUND */
        case 210: s = "这个 WiFi 的加密方式设备不支持"; break;           /* NO_AP_FOUND_W_COMPATIBLE_SECURITY */
        case 202:                                                         /* AUTH_FAIL */
        case 2:                                                          /* AUTH_EXPIRE */
        case 3:   s = "WiFi 密码错误"; break;                            /* AUTH_LEAVE */
        case 15:                                                         /* 4WAY_HANDSHAKE_TIMEOUT */
        case 204:                                                        /* HANDSHAKE_TIMEOUT */
        case 14:  s = "WiFi 密码错误, 或路由器拒绝了连接"; break;        /* MIC_FAILURE */
        case 203:                                                        /* ASSOC_FAIL */
        case 205: s = "连接被路由器拒绝"; break;                         /* CONNECTION_FAIL */
        case 200:                                                        /* BEACON_TIMEOUT */
        case 4:   s = "信号太弱, 连接中断"; break;                       /* DISASSOC_DUE_TO_INACTIVITY */
        case 5:   s = "路由器连接的设备太多, 暂时无法加入"; break;        /* ASSOC_TOOMANY */
        default:  break;
        }
    }
    if (s != NULL) {
        snprintf(buf, cap, "%s", s);
    } else {
        snprintf(buf, cap, "连接失败(代码 %d)", reason);
    }
    return buf;
}

const char *prov_fail_short(int reason, bool timeout, char *buf, size_t cap)
{
    const char *s = NULL;
    if (timeout) {
        s = "连接超时";
    } else {
        switch (reason) {
        case 201: s = "找不到这个 WiFi"; break;
        case 210: s = "加密方式不支持"; break;
        case 202:
        case 2:
        case 3:   s = "WiFi 密码错误"; break;
        case 15:
        case 204:
        case 14:  s = "密码错误或被拒绝"; break;
        case 203:
        case 205: s = "路由器拒绝连接"; break;
        case 200:
        case 4:   s = "信号太弱"; break;
        case 5:   s = "路由器设备已满"; break;
        default:  break;
        }
    }
    if (s != NULL) {
        snprintf(buf, cap, "%s", s);
    } else {
        snprintf(buf, cap, "连接失败(%d)", reason);
    }
    return buf;
}

const char *prov_state_text(prov_state_t st)
{
    switch (st) {
    /* 圆形屏一行放不下长句: 每条不超过 12 个汉字(y≈230 以外更窄, 页面已按此排版) */
    case PROV_ST_WAIT_PHONE:      return "请用手机连接热点";
    case PROV_ST_PHONE_CONNECTED: return "用手机浏览器打开下方地址";
    case PROV_ST_CONNECTING:      return "正在连接 WiFi…";
    case PROV_ST_FAILED:          return "连接失败, 请在手机上重试";
    case PROV_ST_SUCCESS:         return "已连上 WiFi";
    case PROV_ST_STOPPED:         return "";
    default:                      return "";
    }
}

const char *prov_state_word(prov_state_t st)
{
    switch (st) {
    case PROV_ST_WAIT_PHONE:      return "wait";
    case PROV_ST_PHONE_CONNECTED: return "phone";
    case PROV_ST_CONNECTING:      return "connecting";
    case PROV_ST_FAILED:          return "failed";
    case PROV_ST_SUCCESS:         return "success";
    case PROV_ST_STOPPED:         return "stopped";
    default:                      return "stopped";
    }
}

int prov_rssi_bars(int rssi)
{
    if (rssi >= -55) return 3;
    if (rssi >= -67) return 2;
    if (rssi >= -78) return 1;
    return 0;
}

/* ==================== 热点名显示 ==================== */

char *prov_sanitize_utf8(const char *src, size_t src_len, char *dst, size_t dst_cap)
{
    size_t o = 0;
    if (dst == NULL || dst_cap == 0) return dst;
    if (src != NULL) {
        for (size_t i = 0; i < src_len; ) {
            unsigned char c = (unsigned char)src[i];
            int n = cube_utf8_seq_len(src + i, src_len - i);
            bool ctrl = (n == 1 && (c < 0x20 || c == 0x7F));
            size_t need = (n > 0) ? (size_t)n : 3;   /* 合法序列原样拷; 非法字节 → U+FFFD */
            if (o + need >= dst_cap) break;   /* 放不下就停, 留 1 字节给 NUL */
            if (ctrl) {
                dst[o++] = '?';
                i++;
            } else if (n > 0) {
                memcpy(dst + o, src + i, need);
                o += need;
                i += need;
            } else {
                dst[o++] = (char)0xEF;
                dst[o++] = (char)0xBF;
                dst[o++] = (char)0xBD;
                i++;
            }
        }
    }
    dst[o] = 0;
    return dst;
}
