/*
 * app_session.c —— 网易云登录态(契约见 include/app_session.h; 判定逻辑见 session_logic.h)
 *
 * 一个常驻任务: 按 session_logic 的决定执行网络请求和落盘, 把结果喂回去, 状态一变就发
 * CUBE_EVT_LOGIN。其他任务(界面、控制台、WiFi 事件)只能置请求标志 + 通知它。
 *
 * cookie 明文只出现在三个地方, 都在登录态任务里, 用完即清:
 *   s_pending(刚扫码拿到、还没落盘的那一份) / 栈上的临时缓冲 / 调用方经 app_session_cookie()
 *   交来的缓冲(本任务持锁往里写, 保证调用方超时返回后没人再碰它)。
 */
#include "app_session.h"

#include <stdio.h>
#include <string.h>
#include "sdkconfig.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "cubecore.h"
#include "credstore.h"
#include "trust.h"
#include "app_ncm.h"
#include "app_net.h"
#include "session_logic.h"

static const char *TAG = "session";

#define CRED_NAME        "ncm.cookie"
#define QR_BITS_SIZE     512           /* 10×10 版本的码最大 57×57 位 = 407 字节 */
#define CREQ_TIMEOUT_MS  15000         /* 等登录态任务办完一次读 cookie: 它可能正卡在一次请求里 */

/* 登录态与事件总线上的枚举是同一套数值(事件里直接传; 转 int 比较, 不同枚举类型不能直接比) */
#define SESS_SAME(a, b) ((int)(a) == (int)(b))
_Static_assert(SESS_SAME(SESSION_ST_OFFLINE, CUBE_LOGIN_OFFLINE) &&
               SESS_SAME(SESSION_ST_CHECKING, CUBE_LOGIN_CHECKING) &&
               SESS_SAME(SESSION_ST_LOGGED_IN, CUBE_LOGIN_LOGGED_IN) &&
               SESS_SAME(SESSION_ST_GETTING_QR, CUBE_LOGIN_GETTING_QR) &&
               SESS_SAME(SESSION_ST_WAIT_SCAN, CUBE_LOGIN_WAIT_SCAN) &&
               SESS_SAME(SESSION_ST_SCANNED, CUBE_LOGIN_SCANNED) &&
               SESS_SAME(SESSION_ST_EXPIRED, CUBE_LOGIN_EXPIRED) &&
               SESS_SAME(SESSION_ST_CONFIRMING, CUBE_LOGIN_CONFIRMING) &&
               SESS_SAME(SESSION_ST_ERROR, CUBE_LOGIN_ERROR) &&
               SESS_SAME(SESSION_ST_BLOCKED, CUBE_LOGIN_BLOCKED) &&
               SESS_SAME(SESSION_ST_COOKIE_BAD, CUBE_LOGIN_COOKIE_BAD),
               "session_state_t 与 cube_login_state_t 的数值必须一致");
#undef SESS_SAME

static session_logic_t s_logic;             /* 只在登录态任务里读写 */
static TaskHandle_t s_task;
static bool s_started;

/* 凭据存储(只在登录态任务里访问: 读写 NVS, 要求内部 RAM 的栈) */
static trust_ctx_t s_trust;
static credstore_t s_store;
static bool s_store_ready;
static int s_cookie_ver;                    /* credstore 里 ncm.cookie 的版本号; 0 = 没有 */

/* 二维码: 当前这张的 key(不进日志)与位图(PSRAM); 上一张的位图留到再下一张生成才释放,
 * 再下一张用一块新缓冲 */
static char s_key[NCM_UNIKEY_MAX];
static uint8_t *s_qr_bits;
static uint8_t *s_qr_prev;
static uint8_t *s_qr_next;
static uint8_t s_qr_size;

/* 刚扫码拿到、还没落盘的新 cookie: 只在确认 / 落盘那几步里有内容 */
static char s_pending[NCM_COOKIE_MAX];

/* 其他任务进来的请求: 只置标志 + 通知, 由登录态任务处理 */
static volatile bool s_req_net;             /* 网络状态变了(新状态在 s_net_up) */
static volatile bool s_net_up;
static volatile bool s_req_refresh;
static volatile bool s_req_logout;

/* 别的任务要一份 cookie: 一次一个。lock 既用来排队, 也用来保证调用方超时返回之后
 * 登录态任务不再碰它的缓冲(见 app_session_cookie) */
static struct {
    SemaphoreHandle_t lock;
    SemaphoreHandle_t done;
    bool     active;
    char    *buf;
    size_t   cap;
    esp_err_t res;
} s_creq;

/* 给别的任务读的快照: 临界区里只做定长拷贝 */
static portMUX_TYPE s_snap_mux = portMUX_INITIALIZER_UNLOCKED;
static struct {
    uint8_t  state;
    uint8_t  can_refresh;
    uint8_t  has_cookie;
    int32_t  cookie_ver;
    uint64_t uid;
    const uint8_t *qr;                     /* 当前二维码位图(与 qr_size 成对更新) */
    uint8_t  qr_size;
    char     nickname[SESSION_NICK_MAX];
    char     msg[48];
} s_snap;
static cube_login_evt_t s_last_evt;         /* 上一次发出的事件(去重用) */
static unsigned s_stack_hw = 0xFFFFFFFFu;   /* 做过动作后本任务的最小栈高水位 */

static void wipe(void *p, size_t n)
{
    volatile uint8_t *v = p;
    while (n--) *v++ = 0;
}

/* ==================== 凭据存储 ==================== */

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
    wipe(key, sizeof(key));
    if (!s_store_ready) ESP_LOGE(TAG, "credstore init failed");
}

/* 读出 cookie 到 out。0 = 读到; 1 = 没有(或已经解不开); -1 = 读取出错 */
static int cookie_load(char *out, size_t cap)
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

static bool cookie_save(const char *cookie)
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

static bool cookie_delete(void)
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

/* ==================== 二维码 ==================== */

/* 新码用一块新缓冲: 屏幕可能还在画旧的(位图指针也是界面判断"换码了"的依据) */
static bool qr_buf_ready(void)
{
    if (s_qr_next != NULL) return true;
    s_qr_next = heap_caps_calloc(1, QR_BITS_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_qr_next == NULL) ESP_LOGE(TAG, "login QR: no memory");
    return s_qr_next != NULL;
}

/* 把 key 编成登录二维码的位图(模块位图, 1 位/模块, 格式见 ui_model.h) */
static bool make_qr(const char *key)
{
    char text[sizeof(NCM_LOGIN_QR_URL) + NCM_UNIKEY_MAX];
    uint8_t n = 0;
    bool ok = false;
    if (qr_buf_ready()) {
        snprintf(text, sizeof(text), NCM_LOGIN_QR_URL "%s", key);
        ok = cube_qr_encode(text, s_qr_next, QR_BITS_SIZE, &n);
        wipe(text, sizeof(text));
    }
    if (!ok) {
        ESP_LOGE(TAG, "login QR encode failed");
        return false;
    }
    free(s_qr_prev);                       /* 上一张的上一张: 屏幕早就画完了 */
    s_qr_prev = s_qr_bits;
    s_qr_bits = s_qr_next;
    s_qr_next = NULL;
    s_qr_size = n;
    ESP_LOGI(TAG, "login QR: %dx%d modules", n, n);
    return true;
}

/* ==================== 事件与快照 ==================== */

static void publish(void)
{
    cube_login_evt_t evt;
    char msg[48];
    memset(&evt, 0, sizeof(evt));
    session_state_text(&s_logic, msg, sizeof(msg));
    evt.state = (uint8_t)s_logic.state;
    evt.can_refresh = session_logic_can_refresh(&s_logic) ? 1 : 0;
    snprintf(evt.msg, sizeof(evt.msg), "%s", msg);
    snprintf(evt.nickname, sizeof(evt.nickname), "%s", s_logic.nickname);
    evt.uid = s_logic.uid;

    taskENTER_CRITICAL(&s_snap_mux);
    s_snap.state = evt.state;
    s_snap.can_refresh = evt.can_refresh;
    s_snap.has_cookie = s_logic.has_cookie ? 1 : 0;
    s_snap.cookie_ver = s_cookie_ver;
    s_snap.uid = s_logic.uid;
    s_snap.qr = s_qr_bits;                 /* 新码在 run_action 里生成, 这里一并记下 */
    s_snap.qr_size = s_qr_size;
    memcpy(s_snap.nickname, s_logic.nickname, sizeof(s_snap.nickname));
    memcpy(s_snap.msg, msg, sizeof(s_snap.msg));
    taskEXIT_CRITICAL(&s_snap_mux);

    if (memcmp(&evt, &s_last_evt, sizeof(evt)) == 0) return;   /* 没变就不发 */
    s_last_evt = evt;
    ESP_LOGI(TAG, "login: %s | %s", session_state_word(s_logic.state), msg);
    cube_event_publish(CUBE_EVT_LOGIN, &evt, sizeof(evt));
}

/* ==================== 执行动作 ==================== */

static void run_action(session_action_t act)
{
    switch (act) {
    case SESSION_ACT_FETCH_QR: {
        char key[NCM_UNIKEY_MAX] = "";
        bool ok = app_ncm_qr_unikey(key, sizeof(key)) == ESP_OK;
        if (ok) ok = make_qr(key);
        if (ok) memcpy(s_key, key, sizeof(s_key));
        wipe(key, sizeof(key));
        session_logic_key_result(&s_logic, ok);
        break;
    }
    case SESSION_ACT_POLL_QR: {
        ncm_qr_code_t code = NCM_QR_OTHER;
        /* 登录 cookie 直接读进暂存区(不另外在栈上过一遍); 没用上就在本函数末尾清掉 */
        s_pending[0] = 0;
        esp_err_t err = app_ncm_qr_poll(s_key, &code, s_pending, sizeof(s_pending));
        if (err != ESP_OK) {
            session_logic_poll_result(&s_logic, false, NCM_QR_OTHER);
        } else if (code == NCM_QR_AUTHED && s_pending[0] == 0) {
            /* 803 却一个 cookie 都没收到: 当作这次查询失败, 重试同一个 key */
            ESP_LOGW(TAG, "authed response carries no usable cookie");
            session_logic_poll_result(&s_logic, true, NCM_QR_OTHER);
        } else {
            session_logic_poll_result(&s_logic, true, code);
        }
        break;
    }
    case SESSION_ACT_CHECK_ACCOUNT: {
        ncm_account_resp_t acc = {0};
        if (s_logic.pending_new) {
            /* 刚扫码拿到的 cookie 罐: 逐个组合问服务器, 哪一步它说"已登录"就停 ——
             *   ① 明文: 账号信息
             *   ② 明文: 登录刷新 → 账号信息
             *   ③ weapi: 登录刷新 → 账号信息
             *   ④ weapi: 账号信息
             * 2026-11-28 实测: 新流程扫码后下发的不是 MUSIC_U 而是 MUSIC_R_U 等 12 个 cookie,
             * 它们怎么才能当登录态用还没弄清, 所以每一步的结果都写进日志(不含 cookie 的值) */
            esp_err_t err = app_ncm_account_t(s_pending, NCM_T_PLAIN, &acc);
            bool ok = (err == ESP_OK);
            bool more = ok && !acc.logged_in;
            if (more) {
                ESP_LOGI(TAG, "fresh jar: not a login yet (plain account) -> step 2: refresh(plain)");
                (void)app_ncm_login_refresh_t(s_pending, sizeof(s_pending), NCM_T_PLAIN);
                err = app_ncm_account_t(s_pending, NCM_T_PLAIN, &acc);
                ok = (err == ESP_OK);
                more = ok && !acc.logged_in;
            }
            if (more) {
                ESP_LOGI(TAG, "fresh jar: still not a login -> step 3: refresh(weapi) + account(weapi)");
                (void)app_ncm_login_refresh_t(s_pending, sizeof(s_pending), NCM_T_WEAPI);
                err = app_ncm_account_t(s_pending, NCM_T_WEAPI, &acc);
                ok = (err == ESP_OK);
                more = ok && !acc.logged_in;
            }
            if (more) {
                ESP_LOGI(TAG, "fresh jar: still not a login -> step 4: account(weapi) without refresh");
                err = app_ncm_account_t(s_pending, NCM_T_WEAPI, &acc);
                ok = (err == ESP_OK);
            }
            session_logic_check_result(&s_logic, ok, acc.logged_in, acc.nickname, acc.uid);
        } else {
            char cookie[NCM_COOKIE_MAX] = "";
            int lc = cookie_load(cookie, sizeof(cookie));
            if (lc == 0) {
                esp_err_t err = app_ncm_account(cookie, &acc);
                session_logic_check_result(&s_logic, err == ESP_OK, acc.logged_in, acc.nickname,
                                           acc.uid);
            } else if (lc == 1) {
                /* 存储里其实没有(或已经解不开): 当作登录态失效 */
                session_logic_check_result(&s_logic, true, false, NULL, 0);
            } else {
                session_logic_check_result(&s_logic, false, false, NULL, 0);
            }
            wipe(cookie, sizeof(cookie));
        }
        break;
    }
    case SESSION_ACT_SAVE_COOKIE:
        session_logic_save_result(&s_logic, cookie_save(s_pending));
        if (s_logic.state == SESSION_ST_LOGGED_IN) {
            wipe(s_pending, sizeof(s_pending));
            s_key[0] = 0;
        }
        break;
    case SESSION_ACT_CLEAR_COOKIE:
        session_logic_clear_result(&s_logic, cookie_delete());
        break;
    default:
        break;
    }
    if (!s_logic.pending_new) wipe(s_pending, sizeof(s_pending));   /* 没拿着新 cookie 就不留明文 */
    unsigned hw = (unsigned)uxTaskGetStackHighWaterMark(NULL);
    if (hw < s_stack_hw) s_stack_hw = hw;
}

/* ==================== 请求 ==================== */

static void cookie_request_serve(void)
{
    /* 持锁期间写调用方的缓冲: 调用方超时放弃时会先等这把锁, 保证它返回后没人再碰它的缓冲 */
    xSemaphoreTake(s_creq.lock, portMAX_DELAY);
    int lc = cookie_load(s_creq.buf, s_creq.cap);
    s_creq.res = (lc == 0) ? ESP_OK : (lc == 1 ? ESP_ERR_NOT_FOUND : ESP_FAIL);
    s_creq.active = false;
    xSemaphoreGive(s_creq.done);
    xSemaphoreGive(s_creq.lock);
}

static void handle_requests(void)
{
    if (s_req_net) {
        s_req_net = false;
        session_logic_net(&s_logic, s_net_up);
    }
    if (s_req_refresh) {
        s_req_refresh = false;
        (void)session_logic_refresh(&s_logic);
    }
    if (s_req_logout) {
        s_req_logout = false;
        ESP_LOGI(TAG, "logout: %s", cookie_delete() ? "cookie deleted" : "cookie delete failed");
        session_logic_forget(&s_logic);
        wipe(s_pending, sizeof(s_pending));
        s_key[0] = 0;
    }
    if (s_creq.active) cookie_request_serve();
}

static void on_net_evt(cube_evt_id_t id, const void *data, size_t len, void *ctx)
{
    (void)data; (void)len; (void)ctx;
    if (id != CUBE_EVT_WIFI_CONNECTED && id != CUBE_EVT_WIFI_DISCONNECTED) return;
    s_net_up = (id == CUBE_EVT_WIFI_CONNECTED);
    s_req_net = true;
    if (s_task != NULL) xTaskNotifyGive(s_task);
}

/* ==================== 任务 ==================== */

static void session_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "login state task up (transport: %s)", app_ncm_login_transport());
    store_init();
    s_cookie_ver = s_store_ready ? credstore_version(&s_store, CRED_NAME) : -1;
    if (s_cookie_ver < 0) s_cookie_ver = 0;

    session_logic_init(&s_logic, s_cookie_ver > 0);
    s_req_net = false;
    session_logic_net(&s_logic, s_net_up);
    publish();

    int64_t last_us = esp_timer_get_time();
    for (;;) {
        bool runnable = !s_logic.busy && s_logic.online && s_logic.wait_ms == 0 &&
                        s_logic.next != SESSION_ACT_NONE;
        TickType_t ticks = runnable ? 0
                         : (s_logic.wait_ms > 0 ? pdMS_TO_TICKS(s_logic.wait_ms) : portMAX_DELAY);
        (void)ulTaskNotifyTake(pdTRUE, ticks);

        int64_t now = esp_timer_get_time();
        session_logic_tick(&s_logic, (uint32_t)((now - last_us) / 1000));
        last_us = now;

        handle_requests();
        publish();

        session_action_t act = session_logic_next_action(&s_logic);
        if (act == SESSION_ACT_NONE) continue;
        publish();                          /* 进入"忙"先让屏幕知道 */
        run_action(act);
        publish();
        last_us = esp_timer_get_time();
    }
}

/* ==================== 对外接口 ==================== */

esp_err_t app_session_start(void)
{
    if (s_task != NULL) return ESP_OK;
    s_creq.lock = xSemaphoreCreateMutex();
    s_creq.done = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_creq.lock != NULL && s_creq.done != NULL, ESP_ERR_NO_MEM, TAG, "locks");
    s_net_up = app_net_is_up();
    ESP_RETURN_ON_ERROR(cube_event_subscribe(on_net_evt, NULL), TAG, "subscribe");
    /* 栈在内部 RAM: 本任务写 NVS(IDF 6.1 的 pvPortMalloc 只从内部 RAM 分配, 见 cube_tasks.h) */
    if (xTaskCreatePinnedToCore(session_task, CUBE_TASK_SESSION_NAME, CUBE_TASK_SESSION_STACK, NULL,
                                CUBE_TASK_SESSION_PRIO, &s_task, CUBE_TASK_SESSION_CORE) != pdPASS) {
        cube_event_unsubscribe(on_net_evt);
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    return ESP_OK;
}

bool app_session_logged_in(void)
{
    return s_snap.state == SESSION_ST_LOGGED_IN;
}

bool app_session_has_cookie(void)
{
    return s_snap.has_cookie != 0;
}

uint64_t app_session_uid(void)
{
    return s_snap.uid;
}

const char *app_session_nickname(void)
{
    static char buf[SESSION_NICK_MAX];
    taskENTER_CRITICAL(&s_snap_mux);
    memcpy(buf, s_snap.nickname, sizeof(buf));
    taskEXIT_CRITICAL(&s_snap_mux);
    return buf;                            /* 到下一次调用之前有效 */
}

esp_err_t app_session_cookie(char *buf, size_t cap)
{
    if (buf == NULL || cap == 0) return ESP_ERR_INVALID_ARG;
    if (!s_started || s_creq.lock == NULL) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_creq.lock, pdMS_TO_TICKS(CREQ_TIMEOUT_MS)) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (s_creq.active) {                   /* 上一个请求还没办完 */
        xSemaphoreGive(s_creq.lock);
        return ESP_ERR_INVALID_STATE;
    }
    while (xSemaphoreTake(s_creq.done, 0) == pdTRUE) {   /* 倒掉上一次超时留下的完成信号 */
    }
    s_creq.buf = buf;
    s_creq.cap = cap;
    s_creq.res = ESP_FAIL;
    s_creq.active = true;
    xSemaphoreGive(s_creq.lock);           /* 登录态任务要拿这把锁办事 */
    xTaskNotifyGive(s_task);
    if (xSemaphoreTake(s_creq.done, pdMS_TO_TICKS(CREQ_TIMEOUT_MS)) != pdTRUE) {
        /* 等不下去了: 先等登录态任务放手(它可能正往 buf 里写), 再告诉调用方失败 */
        xSemaphoreTake(s_creq.lock, portMAX_DELAY);
        xSemaphoreGive(s_creq.lock);
        return ESP_ERR_TIMEOUT;
    }
    return s_creq.res;
}

void app_session_refresh_qr(void)
{
    s_req_refresh = true;
    if (s_task != NULL) xTaskNotifyGive(s_task);
}

void app_session_logout(void)
{
    s_req_logout = true;
    if (s_task != NULL) xTaskNotifyGive(s_task);
}

void app_session_qr(const uint8_t **bits, uint8_t *size)
{
    taskENTER_CRITICAL(&s_snap_mux);
    if (bits != NULL) *bits = s_snap.qr;
    if (size != NULL) *size = s_snap.qr_size;
    taskEXIT_CRITICAL(&s_snap_mux);
}

uint8_t app_session_state(void)
{
    return s_snap.state;                   /* 单字节读 */
}

bool app_session_can_refresh(void)
{
    return s_snap.can_refresh != 0;
}

const char *app_session_state_word(void)
{
    taskENTER_CRITICAL(&s_snap_mux);
    session_state_t st = (session_state_t)s_snap.state;
    taskEXIT_CRITICAL(&s_snap_mux);
    return session_state_word(st);
}

void app_session_state_text(char *buf, size_t cap)
{
    if (buf == NULL || cap == 0) return;
    taskENTER_CRITICAL(&s_snap_mux);
    const char *src = s_snap.msg;
    size_t n = strnlen(src, sizeof(s_snap.msg) - 1);
    if (n >= cap) n = cap - 1;
    memcpy(buf, src, n);
    buf[n] = 0;
    taskEXIT_CRITICAL(&s_snap_mux);
}

int app_session_cookie_version(void)
{
    return s_snap.cookie_ver;
}

bool app_session_store_ready(void)
{
    return s_store_ready;
}

unsigned app_session_stack_high_water(void)
{
    return s_stack_hw;
}
