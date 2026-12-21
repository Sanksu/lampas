// ota_validate.h — ESP-IDF 应用镜像头校验（零 IDF 依赖，可宿主机单测）
//
// 校验规则（对应 ESP-IDF v5.x 二进制镜像固定布局）：
//   [0..23]   esp_image_header_t         : magic == 0xE9, chip_id == expected_chip_id
//   [24..31]  esp_image_segment_header_t : 首段头（8 字节）
//   [32..287] esp_app_desc_t             : magic_word == 0xABCD5432, project_name == expected_project
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define OTA_IMAGE_HEADER_SIZE   288u
#define OTA_IMAGE_MAGIC         0xE9u
#define OTA_APP_DESC_MAGIC      0xABCD5432u
#define OTA_CHIP_ID_ESP32C3     0x0005u

typedef enum {
    OTA_VAL_OK = 0,
    OTA_VAL_ERR_TOO_SHORT,      // 数据不足 288 字节
    OTA_VAL_ERR_BAD_MAGIC,      // 非 ESP 固件镜像（首字节 != 0xE9）
    OTA_VAL_ERR_BAD_CHIP,       // 目标芯片型号不匹配
    OTA_VAL_ERR_BAD_APP_DESC,   // 缺少有效 esp_app_desc（魔数不符）
    OTA_VAL_ERR_BAD_PROJECT,    // project_name 不匹配（防止刷错板子/工程固件）
} ota_val_res_t;

// 校验固件镜像前 288 字节头；成功时若 out_version 非空则写入新版本号（保证以 '\0' 结尾）
ota_val_res_t ota_validate_header(const uint8_t *hdr, size_t len,
                                  uint16_t expected_chip_id,
                                  const char *expected_project,
                                  char *out_version, size_t out_ver_sz);

// 返回人类可读的简短英文错误描述（用于 HTTP 错误响应与日志）
const char *ota_validate_err_str(ota_val_res_t res);
