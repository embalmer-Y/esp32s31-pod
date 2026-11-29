/*
 * app_storage.c —— SD 卡存储服务实现(SDMMC 4-bit + FATFS)
 *
 * 搬自 esp-cube 工作区 app_storage/app_storage.c(2026-11-28)。保留: SDMMC slot0 4-bit 挂载、
 * 原子写、追加、读整文件(PSRAM 优先)。改动:
 *   - 开机即挂: init 起后台任务(内部栈, 瞬态), 不再等 WiFi 就绪事件;
 *   - 去掉 SDSPI 回退(P4C5 专用)与 EPSCV2 透明加密(凭据不落卡);
 *   - 目录骨架换成 esp-pod 的 cache/ 与 logs/。
 *
 * 验证状态(如实; esp-cube 首板 2026-11-28): 16GB 卡 SDMMC 4-bit 挂载成功、读写自检
 * 通过(写 1052 KB/s、内部内存读回 1439 KB/s、PSRAM 读回 1086 KB/s、哨兵完好、堆完整);
 * 上游"SDMMC DMA 越界写坏堆"(esp-idf #18976)在本板本卡上未复现。
 * 【后台任务开机即挂】是 esp-pod 的新路径: 2026-11-28 在 Pod 首板上验证通过(开机即挂成功,
 * 挂载任务的栈高水位见 docs/内存预算表.md §4)。
 */
#include "app_storage.h"

#include <stdio.h>
#include <errno.h>
#include "esp_heap_caps.h"
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_log.h"
#include "cubecore.h"
#include "pod_events.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include "driver/sdmmc_host.h"
#include "driver/gpio.h"
#include "sdmmc_cmd.h"
#include "esp_vfs_fat.h"
#include "board_pins.h"

static const char *TAG = "storage";

#define SD_MOUNT_POINT  "/sdcard"
#define SD_MAX_FILES    8

static sdmmc_card_t *s_card;
static bool s_ok;

/* ⚠ 必须带 /sdcard 前缀: esp-cube 教训 —— 初版 mkdir("/mem") 建到了 VFS 根(flash)而非
 * SD 卡, 挂载成功但所有子目录路径 fopen 全失败, 写入静默丢失 */
static const char *s_dirs[] = {
    SD_MOUNT_POINT "/cache",
    SD_MOUNT_POINT "/logs",
};

static SemaphoreHandle_t s_mount_lock;

/* esp-pod 只有 SDMMC slot0 4-bit(IOMUX 固定脚, 厂商硬件说明 §8 口径) */
static esp_err_t mount_sdmmc(void)
{
    esp_vfs_fat_sdmmc_mount_config_t mcfg = {
        .format_if_mount_failed = false,        /* 绝不格式化用户卡 */
        .max_files = SD_MAX_FILES,
        .allocation_unit_size = 16 * 1024,
    };
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = BOARD_SD_SDMMC_FREQ_KHZ;   /* S31 Pod: 厂商口径 40MHz, 不开 UHS */
    sdmmc_slot_config_t slot = {
        .clk = BOARD_PIN_TF_CLK,
        .cmd = BOARD_PIN_TF_CMD,
        .d0 = BOARD_PIN_TF_D0,
        .d1 = BOARD_PIN_TF_D1,
        .d2 = BOARD_PIN_TF_D2,
        .d3 = BOARD_PIN_TF_D3,
        .cd = SDMMC_SLOT_NO_CD,
        .wp = SDMMC_SLOT_NO_WP,
    };
    esp_err_t err = esp_vfs_fat_sdmmc_mount(SD_MOUNT_POINT, &host, &slot,
                                      &mcfg, &s_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "sd mount failed: %s(无卡/接触不良? 插拔后 sdretry 重试)",
                 esp_err_to_name(err));
        return err;
    }
    /* 目录骨架(存在即跳过) */
    for (unsigned i = 0; i < sizeof(s_dirs) / sizeof(s_dirs[0]); i++) {
        mkdir(s_dirs[i], 0775);
    }
    uint64_t cap_mb = ((uint64_t)s_card->csd.capacity) *
                      s_card->csd.sector_size / (1024 * 1024);
    ESP_LOGI(TAG, "sd up: %s %lluMB %s",
             s_card->cid.name, (unsigned long long)cap_mb,
             s_card->is_sdio ? "sdio" : "sd");
    s_ok = true;
    cube_event_publish(CUBE_EVT_SD_READY, NULL, 0);
    return ESP_OK;
}

/* 后台挂载任务(瞬态): 挂完打印自己的栈高水位后退出 —— 拿到数据后再决定要不要收紧 */
static void sd_mount_task(void *arg)
{
    (void)arg;
    esp_err_t err = app_storage_mount();
    ESP_LOGI(TAG, "boot mount: %s (sdmount stack high-water %u bytes)",
             esp_err_to_name(err), (unsigned)uxTaskGetStackHighWaterMark(NULL));
    vTaskDeleteWithCaps(NULL);
}

esp_err_t app_storage_init(void)
{
    if (s_mount_lock == NULL) {
        s_mount_lock = xSemaphoreCreateMutex();
        if (s_mount_lock == NULL) return ESP_ERR_NO_MEM;
    }
    /* 栈明确放内部 RAM 并一次占满: 挂载链路(FATFS + SDMMC 驱动)的落点与用量可预期 */
    BaseType_t rc = xTaskCreateWithCaps(sd_mount_task, CUBE_TASK_SDMOUNT_NAME,
                                        CUBE_TASK_SDMOUNT_STACK, NULL,
                                        CUBE_TASK_SDMOUNT_PRIO, NULL,
                                        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return rc == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t app_storage_mount(void)
{
    if (s_ok) return ESP_OK;
    if (s_mount_lock == NULL) {
        s_mount_lock = xSemaphoreCreateMutex();
        if (s_mount_lock == NULL) return ESP_ERR_NO_MEM;
    }
    esp_err_t err;
    if (xSemaphoreTake(s_mount_lock, pdMS_TO_TICKS(5000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    err = mount_sdmmc();
    xSemaphoreGive(s_mount_lock);
    return err;
}

void app_storage_probe(void)
{
    if (s_ok) {
        /* 已挂载: 文件系统级写读自检(不动缓存, 用 logs/probe.txt) */
        const char *msg = "sd rw probe";
        esp_err_t e = app_storage_write("logs/probe.txt", msg, strlen(msg));
        size_t n = 0;
        char *back = app_storage_read("logs/probe.txt", &n);
        printf("  probe: 已挂载, 文件写读: %s/%s '%s'\n", esp_err_to_name(e),
               back ? "read-ok" : "READ-FAIL", back ? back : "");
        free(back);
        return;
    }
    /* 未挂载: 全脚输入上拉读基准(卡在位时 D0..D3 被卡内上拉稳定拉高; 无卡悬空读上拉) */
    const int pins[] = { BOARD_PIN_TF_CLK, BOARD_PIN_TF_CMD,
                         BOARD_PIN_TF_D0, BOARD_PIN_TF_D1,
                         BOARD_PIN_TF_D2, BOARD_PIN_TF_D3 };
    gpio_config_t in = {
        .pin_bit_mask = 0,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        in.pin_bit_mask |= 1ULL << pins[i];
    }
    gpio_config(&in);
    vTaskDelay(pdMS_TO_TICKS(2));
    printf("  probe(未挂载): clk=%d cmd=%d d0=%d d1=%d d2=%d d3=%d\n",
           gpio_get_level(BOARD_PIN_TF_CLK),
           gpio_get_level(BOARD_PIN_TF_CMD),
           gpio_get_level(BOARD_PIN_TF_D0),
           gpio_get_level(BOARD_PIN_TF_D1),
           gpio_get_level(BOARD_PIN_TF_D2),
           gpio_get_level(BOARD_PIN_TF_D3));
}

bool app_storage_ok(void)
{
    return s_ok;
}

int app_storage_path(char *buf, size_t cap, const char *rel)
{
    return snprintf(buf, cap, "%s/%s", SD_MOUNT_POINT, rel);
}

char *app_storage_read(const char *rel, size_t *len)
{
    if (!s_ok) return NULL;
    char path[96];
    app_storage_path(path, sizeof(path), rel);
    FILE *f = fopen(path, "rb");
    if (f == NULL) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 8 * 1024 * 1024) {
        fclose(f);
        return NULL;
    }
    /* PSRAM 优先: 封面/歌单缓存到几十 KB 起步, 内部堆挤不过(esp-cube 板上实测) */
    char *buf = heap_caps_malloc((size_t)n + 1, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    size_t rd = fread(buf, 1, (size_t)n, f);
    fclose(f);
    if (rd != (size_t)n) {
        free(buf);
        return NULL;
    }
    buf[n] = 0;
    if (len) *len = (size_t)n;
    return buf;
}

esp_err_t app_storage_write(const char *rel, const void *data, size_t len)
{
    if (!s_ok) return ESP_ERR_INVALID_STATE;
    char path[96], tmp[104];
    app_storage_path(path, sizeof(path), rel);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (f == NULL) {
        /* 自动建父目录(逐级)后重试一次 */
        for (char *q = path + 1; *q; q++) {
            if (*q == '/') { *q = 0; mkdir(path, 0775); *q = '/'; }
        }
        f = fopen(tmp, "wb");
        if (f == NULL) {
            ESP_LOGW(TAG, "write fopen(%s) fail errno=%d", tmp, errno);
            return ESP_FAIL;
        }
    }
    size_t wr = fwrite(data, 1, len, f);
    int wr_errno = errno;
    /* fflush+fsync 后再 rename: FATFS 写缓存不落盘时, 硬重启会丢"已返回成功"的文件
     * (esp-cube 板上实证) */
    if (fflush(f) != 0) {
        ESP_LOGW(TAG, "write fflush errno=%d", errno);
    }
    if (fsync(fileno(f)) != 0) {
        ESP_LOGW(TAG, "write fsync errno=%d", errno);
    }
    fclose(f);
    if (wr != len) {
        ESP_LOGW(TAG, "write fwrite %zu/%zu errno=%d", wr, len, wr_errno);
        remove(tmp);
        return ESP_FAIL;
    }
    /* FATFS 的 rename 不覆盖已存在目标(FR_EXIST→errno 17), 而 POSIX 允许 ——
     * 先删目标再换名补齐语义(esp-cube 台调实证: 全量回写第二笔起全败于此) */
    remove(path);
    if (rename(tmp, path) != 0) {
        ESP_LOGW(TAG, "write rename errno=%d", errno);
        remove(tmp);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t app_storage_append(const char *rel, const char *line)
{
    if (!s_ok) return ESP_ERR_INVALID_STATE;
    char path[96];
    app_storage_path(path, sizeof(path), rel);
    FILE *f = fopen(path, "ab");
    if (f == NULL) return ESP_FAIL;
    size_t wr = fwrite(line, 1, strlen(line), f);
    fputc('\n', f);
    if (fflush(f) != 0) ESP_LOGW(TAG, "append fflush errno=%d", errno);
    if (fsync(fileno(f)) != 0) ESP_LOGW(TAG, "append fsync errno=%d", errno);
    fclose(f);
    return wr == strlen(line) ? ESP_OK : ESP_FAIL;
}
