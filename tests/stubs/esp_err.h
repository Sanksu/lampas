// tests/stubs/esp_err.h — 主机测试用桩：错误码、ESP_ERROR_CHECK
#pragma once

typedef int esp_err_t;

#define ESP_OK                  0
#define ESP_FAIL                -1
#define ESP_ERR_NVS_NOT_FOUND   0x1102
#define ESP_ERR_NVS_READ_ONLY   0x1103
#define ESP_ERR_NVS_NO_FREE_PAGES 0x1105
#define ESP_ERR_NVS_KEY_TOO_LONG 0x110E
#define ESP_ERR_NVS_NEW_VERSION_FOUND 0x1110
#define ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED 0x500C

const char *esp_err_to_name(esp_err_t err);

// 初始化路径用 ESP_ERROR_CHECK 包裹；桩里失败就直接终止，别让测试静默继续。
void stub_esp_error_check_failed(esp_err_t err, const char *file, int line);
#define ESP_ERROR_CHECK(x) do {                                      \
    esp_err_t err_ = (x);                                            \
    if (err_ != ESP_OK) stub_esp_error_check_failed(err_, __FILE__, __LINE__); \
} while (0)
