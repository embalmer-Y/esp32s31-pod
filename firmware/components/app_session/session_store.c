/*
 * session_store.c —— 登录 cookie 的存取(接口见 session_store.h; 2026-11-29 架构重构批次 E 从 app_session.c 拆出)
 *
 * 凭据经 credstore 的加密容器(EPSCV2)存进 NVS, 设备密钥由信任区在首次使用时生成。
 * 验证状态(如实): 2026-11-28 在 Pod 上实测落盘后重启能读回(docs/开发台账.md 批次 M2-上板)。
 * 拆出来的四个函数函数体没变, 只换了名字。
 */
#include "session_store.h"

#include <stdbool.h>
#include <stdint.h>

#include "esp_log.h"
#include "esp_random.h"

#include "cubecore.h"              /* cube_wipe */
#include "credstore.h"
#include "trust.h"

static const char *TAG = "session";

#define CRED_NAME        "ncm.cookie"

/* 只在登录态任务里访问: 读写 NVS, 要求内部 RAM 的栈 */
static trust_ctx_t s_trust;
static credstore_t s_store;
static bool s_store_ready;
static int s_cookie_ver;                    /* credstore 里 ncm.cookie 的版本号; 0 = 没有 */

static int rng_cb(void *ud, uint8_t *out, size_t len)
{
    (void)ud;
    esp_fill_random(out, len);
    return 0;
}

static void store_init(void)
{
    static const trust_rng_t rng = { .rng = rng_cb, .ud = NULL };
    uint8_t key[32];
    /* 首次开机这里会生成设备密钥并写 NVS —— 所以本任务的栈必须在内部 RAM */
    if (trust_init(&s_trust, &rng) != 0 || trust_dev_key(&s_trust, key) != 0) {
        ESP_LOGE(TAG, "device key unavailable: login state cannot be stored");
        return;
    }
    s_store_ready = credstore_init(&s_store, key) == CRED_RES_OK;
    cube_wipe(key, sizeof(key));
    if (!s_store_ready) ESP_LOGE(TAG, "credstore init failed");
}

/* 读出 cookie 到 out。0 = 读到; 1 = 没有(或已经解不开); -1 = 读取出错 */
int session_store_cookie_load(char *out, size_t cap)
{
    if (!s_store_ready) return -1;
    size_t len = 0;
    int rc = credstore_get(&s_store, CRED_NAME, out, cap, &len);
    if (rc == CRED_RES_NOTFND) {
        s_cookie_ver = 0;
        return 1;
    }
    return rc == CRED_RES_OK ? 0 : -1;
}

bool session_store_cookie_save(const char *cookie)
{
    if (!s_store_ready) return false;
    uint32_t ver = 0;
    int rc = credstore_set(&s_store, CRED_NAME, cookie, (uint32_t)s_cookie_ver, &ver);
    if (rc == CRED_RES_CONFLICT) {
        /* 版本号对不上: 按存储里现在的版本再写一次 */
        int cur = credstore_version(&s_store, CRED_NAME);
        rc = credstore_set(&s_store, CRED_NAME, cookie, cur > 0 ? (uint32_t)cur : 0, &ver);
    }
    if (rc != CRED_RES_OK) {
        ESP_LOGE(TAG, "cookie save failed: %d", rc);
        return false;
    }
    s_cookie_ver = (int)ver;
    return true;
}

bool session_store_cookie_delete(void)
{
    if (!s_store_ready) return false;
    int cur = credstore_version(&s_store, CRED_NAME);
    if (cur < 0) {
        s_cookie_ver = 0;
        return true;
    }
    uint32_t ver = 0;
    int rc = credstore_delete(&s_store, CRED_NAME, (uint32_t)cur, &ver);
    if (rc == CRED_RES_NOTFND) {
        s_cookie_ver = 0;
        return true;
    }
    if (rc != CRED_RES_OK) {
        ESP_LOGE(TAG, "cookie delete failed: %d", rc);
        return false;
    }
    s_cookie_ver = 0;
    return true;
}

void session_store_init(void)
{
    store_init();
    /* 存储里那条登录态的版本号(原来在任务启动处算, 现在一并在初始化里): 0 = 没有 */
    s_cookie_ver = s_store_ready ? credstore_version(&s_store, CRED_NAME) : -1;
    if (s_cookie_ver < 0) s_cookie_ver = 0;
}

int session_store_version(void)
{
    return s_cookie_ver;
}

bool session_store_ready(void)
{
    return s_store_ready;
}
