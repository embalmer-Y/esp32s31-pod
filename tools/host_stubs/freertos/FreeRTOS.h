/* 宿主回归桩: FreeRTOS 最小面(单线程; 临界区与互斥量都是空操作 —— 宿主测试不验并发) */
#pragma once
#include <stdint.h>

#define pdTRUE 1
#define pdFALSE 0
#define pdMS_TO_TICKS(x) (x)
#define portMAX_DELAY 0xFFFFFFFFu
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m) do { (void)(m); } while (0)
#define portEXIT_CRITICAL(m) do { (void)(m); } while (0)
#define IRAM_ATTR

typedef int portMUX_TYPE;
typedef void *SemaphoreHandle_t;
typedef unsigned TickType_t;
typedef void *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);

#include "freertos/task.h"
#include "freertos/semphr.h"
