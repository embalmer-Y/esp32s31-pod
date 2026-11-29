/* 宿主回归桩: 互斥量接口面(实现见 tools/host_stubs/freertos_stubs.c, 谁用到谁链接) */
#pragma once
SemaphoreHandle_t xSemaphoreCreateMutex(void);
int xSemaphoreTake(SemaphoreHandle_t h, uint32_t ticks);
int xSemaphoreGive(SemaphoreHandle_t h);
void vSemaphoreDelete(SemaphoreHandle_t h);
