/*
 * app_storage.h —— SD 卡存储服务(S31 Pod: TF 卡槽 SDMMC 4-bit + FATFS)
 *
 * 搬自 esp-cube, 改动: 【开机即挂载】(esp-cube 是"WiFi 连上后才挂", 见 DESIGN.md §7.2)
 * —— init 时起一个后台挂载任务, 不等网络; 去掉 SDSPI 回退路径与 SD 卡透明加密
 * (esp-pod 的凭据走 credstore → NVS, 不落卡)。
 * 无卡/坏卡优雅降级: ok() 返回 false, 各消费方按需回退。
 *
 * 用途(DESIGN.md §5.5/§5.6): 歌单缓存、封面缓存(后续里程碑)。
 * 目录: /sdcard/cache(缓存) /sdcard/logs(自检与日志留痕)
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化: 起后台挂载任务(幂等)。任务本身创建失败返回错误; 挂载结果另看 ok() */
esp_err_t app_storage_init(void);

/* 同步挂载(幂等: 已挂载直接返回 OK)。无卡/失败返回错误 —— 插拔卡后可再次调用重试 */
esp_err_t app_storage_mount(void);

/* 台调诊断: 已挂载 → 文件写读自检(用 logs/probe.txt); 未挂载 → 打印 TF 卡引脚电平 */
void app_storage_probe(void);

bool app_storage_ok(void);

/* 组绝对路径: snprintf 语义, 返回长度; 未挂载时仍生成路径(调用方自查) */
int app_storage_path(char *buf, size_t cap, const char *rel);

/* 读整个文件到堆(调用方 free; 不存在返回 NULL); *len 可空 */
char *app_storage_read(const char *rel, size_t *len);

/* 整文件写入(临时文件+rename 原子替换) */
esp_err_t app_storage_write(const char *rel, const void *data, size_t len);

/* 追加一行(失败记日志) */
esp_err_t app_storage_append(const char *rel, const char *line);

#ifdef __cplusplus
}
#endif
