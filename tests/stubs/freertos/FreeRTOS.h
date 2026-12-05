// tests/stubs/freertos/FreeRTOS.h — 桩：只提供 app_state.c 需要的类型与宏
#pragma once
#include <stdint.h>

typedef uint32_t TickType_t;
typedef int      BaseType_t;

#define pdPASS      1
#define pdTRUE      1
#define pdFALSE     0
#define portMAX_DELAY 0xFFFFFFFFu
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
