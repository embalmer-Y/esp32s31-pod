/*
 * app_board.c —— 板级服务实现(职责边界见 app_board.h, 判定规则见 board_logic.c)
 *
 * 搬自 esp-cube 工作区 app_board.c(2026-11-28): 去掉 IMU 采样/运动事件, 加入 RTC 时间桥
 * (原在 app_assist.c)。
 *
 * 验证状态(如实; esp-cube 首板 2026-11-28): 电池轮询读数正常、任务栈高水位余 ~3.2KB、
 * 下电状态机无关。按键事件(底部短/长按、电源键短/长按 → KEY 日志)【没有人手实测过】。
 */
#include "app_board.h"
#include "board_pins.h"           /* 先于 #if: 板级能力宏决定本文件是否参与编译 */

#if BOARD_HAS_PMIC_AXP2101

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include <unistd.h>
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "cube_event_bus.h"
#include "cube_log.h"
#include "cube_tasks.h"
#include "pod_events.h"
#include "drv_board.h"
#include "board_logic.h"

#define TICK_MS            20
#define IRQ_POLL_MS        2000       /* 中断状态寄存器慢轮询(边沿丢失/线被拉低兜底) */
#define BATT_POLL_MS       5000
#define ERR_LOG_MS         10000      /* 同类错误日志限频 */
#define BOARD_SVC_STACK_LOG_MS  60000 /* 栈水位日志间隔(首板校准期常开; 稳定后可调大/置 0) */

/* 墙钟有效下限 2024-01-01T00:00:00Z: 系统时间小于它 = 未校时(上电默认 1970) */
#define BOARD_EPOCH_MIN 1704067200LL
/* 回写 RTC 的时机窗口: 系统时间刚过秒边界不超过这么多微秒时写(下一拍 20ms 后再看) */
#define RTC_WRITE_WINDOW_US 60000

static const char *TAG = "app_board";

static TaskHandle_t s_task;
static volatile bool s_key_down[2];
static SemaphoreHandle_t s_batt_lock;
static cube_battery_t s_batt;
static bool s_batt_have;
static uint32_t s_err_last_ms[2];    /* 限频槽: 0=pmu 状态读 1=pmu 中断读 */

static volatile bool s_time_synced;  /* 时间可信(本次上电内校过, 或采用了 RTC) */
static volatile bool s_rtc_req;      /* 要把系统时间回写 RTC */
static int s_time_source;            /* app_board_time_source() */

/* 同类错误日志限频: 每个槽 ERR_LOG_MS 内最多打一次 */
static void log_throttle(int slot, uint32_t now_ms, const char *what, esp_err_t err)
{
    if (cube_log_elapsed_ms(&s_err_last_ms[slot], now_ms, ERR_LOG_MS)) {
        ESP_LOGW(TAG, "%s failed: %s", what, esp_err_to_name(err));
    }
}

static void IRAM_ATTR pmu_isr(void *arg)
{
    (void)arg;
    BaseType_t woken = pdFALSE;
    if (s_task != NULL) vTaskNotifyGiveFromISR(s_task, &woken);
    if (woken) portYIELD_FROM_ISR();
}

static void publish_key(uint8_t key, uint8_t act)
{
    cube_key_evt_t e = { .key = key, .act = act };
    ESP_LOGI(TAG, "KEY %s %s", key == CUBE_KEY_POWER ? "power" : "bottom",
             act == CUBE_KEY_LONG_PRESS ? "long-press" : "click");
    cube_event_publish(CUBE_EVT_KEY, &e, sizeof(e));
}

/* ==================== RTC 时间桥 ==================== */

/* 开机时的可信时间源 → 已校时。返回 0=无, 1=只有系统时钟可信(RTC 芯片无效), 2=采用了 RTC。
 *
 * 【RTC 芯片有效就一律以它为准】(2026-11-28 首板实测后的修正): esp-cube 的做法是"系统时钟
 * ≥ 2024 就认为可信、不去读 RTC"。但系统时间跨复位恢复时要靠 RTC 慢速计数器重新对基准, 本板
 * 的慢速时钟是内部 RC 振荡器(CONFIG_RTC_CLK_SRC_INT_RC, 主控没接 32kHz 晶振), RC 的累积误差
 * 会全部带进恢复出来的时间 —— 首板实测: 硬复位后系统时间比 RTC 芯片慢 142 秒(RTC 芯片对主机
 * 时间误差 <1 秒)。运行期间的时间增量由主晶振计时, 是准的; 只有"跨复位恢复"这一步不准。
 * RTC 芯片(PCF85063)有独立晶振, 且每次校时都回写, 所以优先采用它; 精度是整秒。
 * RTC 芯片无效时(首次上电/停振/没焊)才退回"系统时钟看起来可信就沿用"(软复位场景)。 */
static int time_source_adopt(void)
{
    struct tm tm_rtc;
    bool valid = false;
    if (drv_board_rtc_read(&tm_rtc, &valid) == ESP_OK && valid) {
        struct timeval tv = { .tv_sec = (time_t)mktime(&tm_rtc), .tv_usec = 0 };
        if ((int64_t)tv.tv_sec >= BOARD_EPOCH_MIN) {
            settimeofday(&tv, NULL);
            return 2;
        }
    }

    /* 没有 RTC 芯片可用: 系统时钟 ≥ 有效下限 = 本次上电内校过时(RTC 计数器跨复位保持) */
    struct timeval now;
    gettimeofday(&now, NULL);
    if ((int64_t)now.tv_sec >= BOARD_EPOCH_MIN) return 1;
    return 0;
}

/* 系统时间 → RTC(阻塞版, 仅手动校时用): 离秒边界远时等到边界再写(写入值 +1),
 * 芯片秒沿与系统对齐到 ~10ms */
static void rtc_store_blocking(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    if ((int64_t)tv.tv_sec < BOARD_EPOCH_MIN) return;    /* 系统时间未校, 不写 */

    time_t sec = tv.tv_sec;
    if (tv.tv_usec >= 150000) {
        usleep((useconds_t)(1000000 - tv.tv_usec + 5000));
        sec += 1;
    }
    struct tm tmv;
    localtime_r(&sec, &tmv);                              /* TZ=CST-8: RTC 存本地墙钟 */
    esp_err_t err = drv_board_rtc_write(&tmv);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "rtc write %s", esp_err_to_name(err));
    }
}

/* 节拍版(监测任务里调用, 不睡眠): 有回写请求时, 等系统时间刚过秒边界再写,
 * 写成功才清请求; 离边界远就下一拍再看 */
static void rtc_tick(void)
{
    if (!s_rtc_req) return;
    struct timeval tv;
    gettimeofday(&tv, NULL);
    if ((int64_t)tv.tv_sec < BOARD_EPOCH_MIN) {
        s_rtc_req = false;                    /* 时间又不可信了: 无可写 */
        return;
    }
    if (tv.tv_usec > RTC_WRITE_WINDOW_US) return;
    struct tm tmv;
    localtime_r(&tv.tv_sec, &tmv);
    esp_err_t err = drv_board_rtc_write(&tmv);
    if (err == ESP_OK) {
        s_rtc_req = false;
        ESP_LOGI(TAG, "rtc updated from system time");
    } else if (err == ESP_ERR_INVALID_STATE) {
        s_rtc_req = false;                    /* 本板没有 RTC */
    }
}

static void board_evt_cb(cube_evt_id_t id, const void *data, size_t len, void *ctx)
{
    (void)data; (void)len; (void)ctx;
    if (id == CUBE_EVT_TIME_SYNCED) {
        s_rtc_req = true;                     /* 回写收口到监测任务(发布者可能是 lwIP 线程) */
    }
}

/* ==================== 电池 / PMU ==================== */

/* PMU 状态寄存器 → 电池状态 */
static uint8_t batt_state_of(const drv_board_batt_t *b)
{
    if (b->bat_dir == DRV_BOARD_BAT_DISCHARGE) return CUBE_BATT_DISCHARGING;
    switch (b->chg) {
        case DRV_BOARD_CHG_DONE:     return CUBE_BATT_FULL;
        case DRV_BOARD_CHG_NOT:      return CUBE_BATT_NOT_CHARGING;
        case DRV_BOARD_CHG_TRICKLE:
        case DRV_BOARD_CHG_PRECHARGE:
        case DRV_BOARD_CHG_CC:
        case DRV_BOARD_CHG_CV:       return CUBE_BATT_CHARGING;
        default: break;               /* 保留值: 按电流方向 */
    }
    return b->bat_dir == DRV_BOARD_BAT_CHARGE ? CUBE_BATT_CHARGING : CUBE_BATT_DISCHARGING;
}

static void batt_refresh(uint32_t now_ms)
{
    drv_board_batt_t b;
    esp_err_t err = drv_board_pmu_read(&b);
    if (err != ESP_OK) {
        log_throttle(0, now_ms, "pmu read", err);
        return;
    }
    /* 清零后再填(结构体含填充字节) */
    cube_battery_t e;
    memset(&e, 0, sizeof(e));
    e.percent = b.percent;
    e.state = batt_state_of(&b);
    e.vbus_present = b.vbus_good;
    e.vbat_mv = b.vbat_mv;
    e.vbus_mv = b.vbus_mv;
    /* 只看语义字段: 电压的 mV 级抖动只刷新快照, 不触发事件(否则每次轮询都发) */
    bool changed = false;
    if (xSemaphoreTake(s_batt_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        changed = !s_batt_have || s_batt.percent != e.percent || s_batt.state != e.state ||
                  s_batt.vbus_present != e.vbus_present;
        s_batt = e;
        s_batt_have = true;
        xSemaphoreGive(s_batt_lock);
    }
    if (changed) {
        static const char *const st_name[] = { "discharging", "charging", "full", "not-charging" };
        char pct[6];
        if (e.percent == 0xFF) {
            snprintf(pct, sizeof(pct), "?");
        } else {
            snprintf(pct, sizeof(pct), "%u", e.percent);
        }
        ESP_LOGI(TAG, "battery %s%% %s vbat=%umV vbus=%umV",
                 pct, st_name[e.state < 4 ? e.state : 0], e.vbat_mv, e.vbus_mv);
        cube_event_publish(CUBE_EVT_BATTERY, &e, sizeof(e));
    }
}

/* 中断服务: 读状态(读即清) → 电源键事件 / 触发电池刷新 */
static void pmu_irq_service(uint32_t now_ms)
{
    drv_board_pmu_irq_t st;
    esp_err_t err = drv_board_pmu_irq_read_clear(&st);
    if (err != ESP_OK) {
        log_throttle(1, now_ms, "pmu irq read", err);
        return;
    }
    const uint8_t s1 = st.st[1], s2 = st.st[2];
    if (s1 & (DRV_BOARD_IRQ1_PON_SHORT | DRV_BOARD_IRQ1_PON_LONG)) {
        /* 长按在 IRQLEVEL 时报一次(本板 1.5s); 关机由 PMIC 硬件在约 4s 执行。
         * 松开时不再补短按。两位同置以长按为准 */
        publish_key(CUBE_KEY_POWER,
                    (s1 & DRV_BOARD_IRQ1_PON_LONG) ? CUBE_KEY_LONG_PRESS : CUBE_KEY_CLICK);
    }
    if (s1 & (DRV_BOARD_IRQ1_VBUS_INSERT | DRV_BOARD_IRQ1_VBUS_REMOVE |
              DRV_BOARD_IRQ1_BAT_INSERT | DRV_BOARD_IRQ1_BAT_REMOVE) ||
        s2 & (DRV_BOARD_IRQ2_CHG_DONE | DRV_BOARD_IRQ2_CHG_START) ||
        st.st[0] & DRV_BOARD_IRQ0_SOC_WARN) {
        batt_refresh(now_ms);
    }
    if (s2 & (DRV_BOARD_IRQ2_WDT_EXPIRE | DRV_BOARD_IRQ2_LDO_OC | DRV_BOARD_IRQ2_DIE_OT1 |
              DRV_BOARD_IRQ2_CHG_TIMER | DRV_BOARD_IRQ2_BAT_OVP) ||
        (st.st[0] & DRV_BOARD_IRQ0_BAT_TEMP_MASK)) {
        ESP_LOGW(TAG, "pmu alert irq st=%02x %02x %02x", st.st[0], s1, s2);
    }
}

static void key_service(board_key_t *k)
{
    switch (board_key_feed(k, drv_board_btn_pressed(), TICK_MS)) {
        case BOARD_KEY_EVT_DOWN:  s_key_down[CUBE_KEY_BOTTOM] = true;  break;
        case BOARD_KEY_EVT_UP:    s_key_down[CUBE_KEY_BOTTOM] = false; break;
        /* 短按松开(CLICK)同样是"没按住"。原来只认长按之后的 UP, 短按过一次 `key` 命令就一直报按住
         * (2026-12-01 查触摸问题时被它误导过一阵) */
        case BOARD_KEY_EVT_CLICK:
            s_key_down[CUBE_KEY_BOTTOM] = false;
            publish_key(CUBE_KEY_BOTTOM, CUBE_KEY_CLICK);
            break;
        case BOARD_KEY_EVT_LONG:  publish_key(CUBE_KEY_BOTTOM, CUBE_KEY_LONG_PRESS); break;
        default: break;
    }
}

static void board_task(void *arg)
{
    (void)arg;
    uint32_t now_ms = 0;
    uint32_t irq_poll_ms = 0;
    uint32_t batt_poll_ms = 0;
#if BOARD_SVC_STACK_LOG_MS > 0
    uint32_t hwm_ms = 0;
#endif
    board_key_t key;
    board_key_init(&key, BOARD_BTN_LONG_MS, drv_board_btn_pressed());
    batt_refresh(now_ms);

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
        now_ms += TICK_MS;
        bool irq = ulTaskNotifyTake(pdTRUE, 0) > 0;
        if (irq || now_ms - irq_poll_ms >= IRQ_POLL_MS) {
            irq_poll_ms = now_ms;
            pmu_irq_service(now_ms);
        }
        key_service(&key);
        rtc_tick();
        if (now_ms - batt_poll_ms >= BATT_POLL_MS) {
            batt_poll_ms = now_ms;
            batt_refresh(now_ms);
        }
#if BOARD_SVC_STACK_LOG_MS > 0
        /* 栈水位留证: 核对 4KB 是否够用(事件订阅者回调在本栈上运行) */
        if (now_ms - hwm_ms >= BOARD_SVC_STACK_LOG_MS) {
            hwm_ms = now_ms;
            ESP_LOGI(TAG, "stack high-water %u bytes", (unsigned)uxTaskGetStackHighWaterMark(NULL));
        }
#endif
    }
}

/* ---- 对外 ---- */
esp_err_t app_board_start(void)
{
    if (s_task != NULL) return ESP_OK;
    if (!drv_board_has_pmic()) return ESP_ERR_INVALID_STATE;   /* drv_board 未就绪 */

    /* 可信时间源兜底: 须在一切时间使用者之前(系统时钟已可信或 RTC 有效 → 直接视为已校时) */
    s_time_source = time_source_adopt();
    if (s_time_source != 0) {
        s_time_synced = true;
        static const char *const src_name[] = { "none", "system clock kept across reset (no valid RTC)",
                                                "RTC chip" };
        ESP_LOGI(TAG, "time adopted from %s", src_name[s_time_source < 3 ? s_time_source : 0]);
    }

    static StaticSemaphore_t batt_mtx;
    s_batt_lock = xSemaphoreCreateMutexStatic(&batt_mtx);

    esp_err_t err = cube_event_subscribe(board_evt_cb, NULL);
    if (err != ESP_OK) return err;

    /* PMU IRQ 脚: 开漏低有效, 内部上拉兜底 + 下降沿触发 */
    gpio_config_t icfg = {
        .pin_bit_mask = 1ULL << BOARD_PIN_PMU_INT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    err = gpio_config(&icfg);
    if (err == ESP_OK) {
        /* GPIO ISR 服务可能已被 esp_lcd_touch 装过: INVALID_STATE 属正常 */
        err = gpio_install_isr_service(0);
        if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
            err = gpio_isr_handler_add(BOARD_PIN_PMU_INT, pmu_isr, NULL);
        }
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PMU IRQ on GPIO%d unavailable(%s): falling back to %dms polling",
                 BOARD_PIN_PMU_INT, esp_err_to_name(err), IRQ_POLL_MS);
    }

    /* 栈预分配: 内部静态, 链接期占位(docs/内存预算表) */
    static StaticTask_t s_board_tcb;
    static StackType_t s_board_stack[CUBE_TASK_BOARD_STACK / sizeof(StackType_t)];
    s_task = xTaskCreateStatic(board_task, CUBE_TASK_BOARD_NAME, CUBE_TASK_BOARD_STACK, NULL,
                               CUBE_TASK_BOARD_PRIO, s_board_stack, &s_board_tcb);
    if (s_task == NULL) return ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "board monitor up: pmic=%d rtc=%d (tick %dms)", drv_board_has_pmic(),
             drv_board_has_rtc(), TICK_MS);
    return ESP_OK;
}

int app_board_time_source(void)
{
    return s_time_source;
}

bool app_board_time_synced(void)
{
    return s_time_synced;
}

esp_err_t app_board_set_time(int64_t unix_sec)
{
    if (unix_sec < BOARD_EPOCH_MIN || unix_sec > 4102444799LL) {   /* 2024-01-01 ~ 2099-12-31 */
        return ESP_ERR_INVALID_ARG;
    }
    struct timeval tv = { .tv_sec = (time_t)unix_sec, .tv_usec = 0 };
    settimeofday(&tv, NULL);
    s_time_synced = true;             /* 手动校时 = 可信时间源 */
    rtc_store_blocking();
    cube_event_publish(CUBE_EVT_TIME_SYNCED, NULL, 0);
    s_rtc_req = false;                /* 刚写过, 不必再回写 */
    return ESP_OK;
}

bool app_board_battery(cube_battery_t *out)
{
    if (out == NULL || !s_batt_have) return false;
    bool ok = false;
    if (xSemaphoreTake(s_batt_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        *out = s_batt;
        ok = true;
        xSemaphoreGive(s_batt_lock);
    }
    return ok;
}

bool app_board_key_down(int key)
{
    return key >= 0 && key < 2 ? s_key_down[key] : false;
}

#else /* 板级能力宏关掉: 空实现 */

esp_err_t app_board_start(void) { return ESP_ERR_NOT_SUPPORTED; }
int app_board_time_source(void) { return 0; }
bool app_board_time_synced(void) { return false; }
esp_err_t app_board_set_time(int64_t unix_sec) { (void)unix_sec; return ESP_ERR_NOT_SUPPORTED; }
bool app_board_battery(cube_battery_t *out) { (void)out; return false; }
bool app_board_key_down(int key) { (void)key; return false; }

#endif /* BOARD_HAS_PMIC_AXP2101 */
