// tests/stubs/esp_log.h — 桩：把日志转成可开关的 stdout 输出
#pragma once
#include <stdio.h>

#ifndef LOG_LEVEL
#define LOG_LEVEL 0          // 0=静默（测试默认），1=打印
#endif

#define ESP_LOGI(tag, fmt, ...) do { if (LOG_LEVEL) printf("[I %s] " fmt "\n", tag, ##__VA_ARGS__); } while (0)
#define ESP_LOGW(tag, fmt, ...) do { if (LOG_LEVEL) printf("[W %s] " fmt "\n", tag, ##__VA_ARGS__); } while (0)
#define ESP_LOGE(tag, fmt, ...) do { if (LOG_LEVEL) printf("[E %s] " fmt "\n", tag, ##__VA_ARGS__); } while (0)
