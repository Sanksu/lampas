// tests/stubs/nvs.h — 主机测试用内存 NVS 桩
// 只实现 app_state.c 用到的接口：open/get/set/erase/commit/close。
// 数据存在进程内的小表里，测试之间可用 nvs_stub_reset() 清空。
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef uint32_t nvs_handle_t;

typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;

esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out);
void      nvs_close(nvs_handle_t h);
esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *out);
esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v);
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len);
esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *v);
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len);
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *v, size_t len);
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key);
esp_err_t nvs_commit(nvs_handle_t h);

// 测试辅助：清空所有已存数据
void nvs_stub_reset(void);

// 测试辅助：失败注入。设为 N 后，接下来的 N 次 nvs_set_blob / nvs_commit 调用返回失败，
// 用于测试"写盘失败后按退避重试"。
void nvs_stub_fail_next(int count);
// 测试辅助：统计成功写入 blob 的次数（判断 5 秒合并是否真的只写一次）
int  nvs_stub_blob_write_count(void);
void nvs_stub_reset_counters(void);
// 测试辅助：nvs_set_blob 被调用的次数，失败的那次也算（用来量出重试之间的间隔）
int  nvs_stub_blob_attempt_count(void);
