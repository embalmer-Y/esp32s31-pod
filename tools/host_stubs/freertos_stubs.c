/* freertos_stubs.c —— 宿主回归用的 FreeRTOS 桩实现(单线程: 互斥量永远拿得到) */
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static int s_dummy;

SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &s_dummy; }
int xSemaphoreTake(SemaphoreHandle_t h, uint32_t ticks) { (void)h; (void)ticks; return pdTRUE; }
int xSemaphoreGive(SemaphoreHandle_t h) { (void)h; return pdTRUE; }
void vSemaphoreDelete(SemaphoreHandle_t h) { (void)h; }
