// tests/stubs/esp_timer.h — 桩：可推进的假时钟 + 软件定时器
// app_state 测试只用 esp_timer_get_time()；wifi_mgr 测试用整套定时器 API。
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct esp_timer *esp_timer_handle_t;
typedef void (*esp_timer_cb_t)(void *arg);

typedef struct {
    esp_timer_cb_t callback;
    void *arg;
    const char *name;
    bool skip_unhandled_events;
    int dispatch_method;
} esp_timer_create_args_t;

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out);
esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t timeout_us);
esp_err_t esp_timer_start_periodic(esp_timer_handle_t t, uint64_t period_us);
esp_err_t esp_timer_stop(esp_timer_handle_t t);
esp_err_t esp_timer_delete(esp_timer_handle_t t);
int64_t   esp_timer_get_time(void);

// ---------- 测试辅助 ----------
// 假时钟推进（微秒）：途中到期的定时器按到期时间依次执行
void stub_time_advance_us(int64_t us);
void stub_time_reset(void);

// 定时器回调返回后调用，用来「先派发积压事件」；默认 NULL
void stub_timer_set_pump(void (*pump)(void));

// 把假时钟推进到最近一个到期的定时器并执行它；没有活动定时器返回 0
int stub_timer_run_next(void);
