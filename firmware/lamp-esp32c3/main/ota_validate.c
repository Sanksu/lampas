// ota_validate.c — ESP-IDF 应用镜像头校验实现（端序无关，零结构体对齐假设）
#include "ota_validate.h"
#include <string.h>

// ESP-IDF 二进制镜像固定字节偏移（在 ota_mgr.c 中以 _Static_assert 对齐 esp_app_format.h / esp_app_desc.h）
#define OFF_IMG_MAGIC        0u
#define OFF_IMG_CHIP_ID      12u
#define OFF_DESC_BASE        32u
#define OFF_DESC_MAGIC       (OFF_DESC_BASE + 0u)
#define OFF_DESC_VERSION     (OFF_DESC_BASE + 16u)
#define OFF_DESC_PROJECT     (OFF_DESC_BASE + 48u)
#define DESC_STR_MAX         32u

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static bool has_nul_within(const uint8_t *buf, size_t max_len)
{
    for (size_t i = 0; i < max_len; i++) {
        if (buf[i] == 0) return true;
    }
    return false;
}

ota_val_res_t ota_validate_header(const uint8_t *hdr, size_t len,
                                  uint16_t expected_chip_id,
                                  const char *expected_project,
                                  char *out_version, size_t out_ver_sz)
{
    if (!hdr || len < OTA_IMAGE_HEADER_SIZE) {
        return OTA_VAL_ERR_TOO_SHORT;
    }
    if (hdr[OFF_IMG_MAGIC] != OTA_IMAGE_MAGIC) {
        return OTA_VAL_ERR_BAD_MAGIC;
    }
    uint16_t chip_id = rd_le16(hdr + OFF_IMG_CHIP_ID);
    if (chip_id != expected_chip_id) {
        return OTA_VAL_ERR_BAD_CHIP;
    }
    uint32_t desc_magic = rd_le32(hdr + OFF_DESC_MAGIC);
    if (desc_magic != OTA_APP_DESC_MAGIC) {
        return OTA_VAL_ERR_BAD_APP_DESC;
    }

    const uint8_t *proj = hdr + OFF_DESC_PROJECT;
    if (!has_nul_within(proj, DESC_STR_MAX)) {
        return OTA_VAL_ERR_BAD_PROJECT;
    }
    if (expected_project && expected_project[0] != '\0') {
        if (strcmp((const char *)proj, expected_project) != 0) {
            return OTA_VAL_ERR_BAD_PROJECT;
        }
    }

    if (out_version && out_ver_sz > 0) {
        const uint8_t *ver = hdr + OFF_DESC_VERSION;
        size_t copy_len = 0;
        while (copy_len < DESC_STR_MAX && copy_len + 1u < out_ver_sz && ver[copy_len] != 0) {
            out_version[copy_len] = (char)ver[copy_len];
            copy_len++;
        }
        out_version[copy_len] = '\0';
    }
    return OTA_VAL_OK;
}

const char *ota_validate_err_str(ota_val_res_t res)
{
    switch (res) {
    case OTA_VAL_OK:               return "ok";
    case OTA_VAL_ERR_TOO_SHORT:    return "image too short";
    case OTA_VAL_ERR_BAD_MAGIC:    return "not an ESP firmware image";
    case OTA_VAL_ERR_BAD_CHIP:     return "wrong chip target (need ESP32-C3)";
    case OTA_VAL_ERR_BAD_APP_DESC: return "invalid app descriptor";
    case OTA_VAL_ERR_BAD_PROJECT:  return "firmware project mismatch";
    default:                       return "invalid firmware header";
    }
}
