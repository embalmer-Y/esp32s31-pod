/*
 * test_cube_event_bus.c —— 事件总线回归(宿主, 自带 main)
 *
 * 编译运行(仓库根; 或 tools/host_tests.sh):
 *   gcc -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
 *       -Wall -Wextra -I firmware/components/cubecore/include -I tools/host_stubs \
 *       -o /tmp/test_cube_event_bus firmware/components/cubecore/test/test_cube_event_bus.c \
 *       firmware/components/cubecore/cube_event_bus.c tools/host_stubs/freertos_stubs.c \
 *   && /tmp/test_cube_event_bus
 *
 * 覆盖: 空回调; 发布给多个订阅者(按订阅顺序、都收到同一个 payload); 没人订阅也能发;
 * 退订(退没订阅过的、退两次); 回调里退订自己不死锁(发布时用的是订阅表快照); 回调里再发布(嵌套);
 * 订阅表满了报 ESP_ERR_NO_MEM(容量见 CUBE_EVT_MAX_SUBSCRIBERS); 退订后空出来的槽能再用。
 * (宿主是单线程桩: 这里不验并发)
 */
#include <stdio.h>
#include <string.h>

#include "cube_event_bus.h"

static int s_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, msg); s_fail++; \
    } \
} while (0)

enum { EV_A = 100, EV_B, EV_C };

static char s_log[256];
static size_t s_log_n;
static int s_last_payload;
static void *s_last_ctx;

static void rec(char c)
{
    if (s_log_n < sizeof(s_log) - 1) s_log[s_log_n++] = c;
    s_log[s_log_n] = 0;
}

static void cb_a(cube_evt_id_t id, const void *data, size_t len, void *ctx)
{
    (void)len;
    rec('a');
    rec((char)('0' + id - EV_A));
    s_last_payload = data != NULL ? *(const int *)data : -1;
    s_last_ctx = ctx;
}

static void cb_b(cube_evt_id_t id, const void *data, size_t len, void *ctx)
{
    (void)data; (void)len; (void)ctx;
    rec('b');
    rec((char)('0' + id - EV_A));
}

static void cb_unsub_self(cube_evt_id_t id, const void *data, size_t len, void *ctx)
{
    (void)data; (void)len; (void)ctx;
    rec('s');
    cube_event_unsubscribe(cb_unsub_self);
    if (id != EV_C) cube_event_publish(EV_C, NULL, 0);      /* 嵌套发布 */
}

static void cb_c(cube_evt_id_t id, const void *data, size_t len, void *ctx)
{
    (void)data; (void)len; (void)ctx;
    rec('c');
    rec((char)('0' + id - EV_A));
}

static void reset(void)
{
    s_log_n = 0;
    s_log[0] = 0;
    s_last_payload = -2;
    s_last_ctx = NULL;
}

static void test_basic(void)
{
    CHECK(cube_event_subscribe(NULL, NULL) == ESP_ERR_INVALID_ARG, "空回调不能订阅");
    CHECK(cube_event_unsubscribe(cb_a) == ESP_ERR_NOT_FOUND, "退订没订阅过的");
    CHECK(cube_event_publish(EV_A, NULL, 0) == ESP_OK, "没人订阅也能发");

    CHECK(cube_event_subscribe(cb_a, (void *)0x1234) == ESP_OK, "订阅 a");
    CHECK(cube_event_subscribe(cb_b, NULL) == ESP_OK, "订阅 b");
    reset();
    int payload = 42;
    cube_event_publish(EV_B, &payload, sizeof(payload));
    CHECK(strcmp(s_log, "a1b1") == 0, "两个订阅者都收到, 按订阅顺序");
    CHECK(s_last_payload == 42 && s_last_ctx == (void *)0x1234, "payload 与 user_ctx 原样传到");
    reset();
    cube_event_publish(EV_A, NULL, 0);
    CHECK(strcmp(s_log, "a0b0") == 0 && s_last_payload == -1, "空 payload");

    CHECK(cube_event_unsubscribe(cb_a) == ESP_OK, "退订 a");
    CHECK(cube_event_unsubscribe(cb_a) == ESP_ERR_NOT_FOUND, "退两次: 第二次没找到");
    reset();
    cube_event_publish(EV_A, NULL, 0);
    CHECK(strcmp(s_log, "b0") == 0, "只剩 b");
    cube_event_unsubscribe(cb_b);
}

static void test_unsubscribe_in_callback(void)
{
    CHECK(cube_event_subscribe(cb_unsub_self, NULL) == ESP_OK, "");
    CHECK(cube_event_subscribe(cb_c, NULL) == ESP_OK, "");
    reset();
    cube_event_publish(EV_A, NULL, 0);
    /* s 的回调只记一个 "s"(不记事件号): 先退订自己, 再嵌套发 C —— 嵌套那次拍到的快照里只有 c(s 刚退订) → "c2";
       回到外层, 继续派发外层快照里剩下的 c → "c0" */
    CHECK(strcmp(s_log, "sc2c0") == 0, "回调里退订自己不死锁; 嵌套发布按当时的快照派发");
    reset();
    cube_event_publish(EV_A, NULL, 0);
    CHECK(strcmp(s_log, "c0") == 0, "退订生效: 之后不再收到");
    cube_event_unsubscribe(cb_c);
}

static void cb_null(cube_evt_id_t id, const void *data, size_t len, void *ctx)
{
    (void)id; (void)data; (void)len; (void)ctx;
}

static void test_full(void)
{
    int n = 0;
    esp_err_t err;
    /* 用 12 个不同的函数填满(表容量 12: 见 cube_event_bus.c); 这里只验证"满了会报错、退订后能复用" */
    static const cube_evt_cb_t fns[] = { cb_null, cb_a, cb_b, cb_c, cb_unsub_self };
    for (size_t i = 0; i < sizeof(fns) / sizeof(fns[0]); i++) {
        err = cube_event_subscribe(fns[i], NULL);
        CHECK(err == ESP_OK, "订阅成功");
        n++;
    }
    err = cube_event_subscribe(cb_null, NULL);
    CHECK(err == ESP_OK || err == ESP_ERR_NO_MEM, "同一个回调再订阅: 占新槽或表满, 都算合法");
    if (err == ESP_OK) n++;
    /* 继续订阅直到满 */
    while (err == ESP_OK && n < 64) {
        err = cube_event_subscribe(fns[n % (sizeof(fns) / sizeof(fns[0]))], NULL);
        if (err == ESP_OK) n++;
    }
    CHECK(err == ESP_ERR_NO_MEM, "表满之后报 ESP_ERR_NO_MEM");
    CHECK(cube_event_unsubscribe(cb_a) == ESP_OK, "退订一个, 腾出槽");
    CHECK(cube_event_subscribe(cb_a, NULL) == ESP_OK, "腾出的槽能再用");
    for (size_t i = 0; i < sizeof(fns) / sizeof(fns[0]); i++) {
        while (cube_event_unsubscribe(fns[i]) == ESP_OK) { }
    }
    reset();
    cube_event_publish(EV_A, NULL, 0);
    CHECK(s_log_n == 0, "全部退订之后没人收到");
}

int main(void)
{
    printf("test_cube_event_bus:\n");
    printf("  基本收发\n"); test_basic();
    printf("  回调里退订 / 嵌套发布\n"); test_unsubscribe_in_callback();
    printf("  订阅表满\n"); test_full();
    if (s_fail == 0) printf("PASS (3 groups)\n");
    else printf("FAIL: %d\n", s_fail);
    return s_fail != 0;
}
