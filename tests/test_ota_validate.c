// test_ota_validate.c — OTA 镜像头校验逻辑的主机回归测试（零 IDF 依赖）
#include <stdio.h>
#include <string.h>
#include "ota_validate.h"

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, ...) do {                       \
    if (cond) { g_pass++; printf("PASS  "); }       \
    else      { g_fail++; printf("FAIL  "); }       \
    printf(__VA_ARGS__);                            \
    printf("\n");                                   \
} while (0)

static void wr_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void make_valid_hdr(uint8_t buf[OTA_IMAGE_HEADER_SIZE],
                           uint16_t chip_id,
                           const char *project,
                           const char *version)
{
    memset(buf, 0, OTA_IMAGE_HEADER_SIZE);
    buf[0] = OTA_IMAGE_MAGIC;
    wr_le16(buf + 12, chip_id);
    wr_le32(buf + 32, OTA_APP_DESC_MAGIC);
    if (version) {
        strncpy((char *)(buf + 32 + 16), version, 31);
    }
    if (project) {
        strncpy((char *)(buf + 32 + 48), project, 31);
    }
}

int main(void)
{
    uint8_t hdr[OTA_IMAGE_HEADER_SIZE];
    char ver[32] = {0};

    // 1) 合法 ESP32-C3 固件头
    make_valid_hdr(hdr, OTA_CHIP_ID_ESP32C3, "esp32c3", "v1.2.3-ota");
    ota_val_res_t r = ota_validate_header(hdr, sizeof(hdr), OTA_CHIP_ID_ESP32C3, "esp32c3", ver, sizeof(ver));
    CHECK(r == OTA_VAL_OK, "合法 ESP32-C3 镜像头通过校验");
    CHECK(strcmp(ver, "v1.2.3-ota") == 0, "正确提取固件版本号（%s）", ver);

    // 2) 长度不足
    r = ota_validate_header(hdr, OTA_IMAGE_HEADER_SIZE - 1u, OTA_CHIP_ID_ESP32C3, "esp32c3", NULL, 0);
    CHECK(r == OTA_VAL_ERR_TOO_SHORT, "不足 288 字节返回 TOO_SHORT");

    // 3) 非 ESP 镜像（例如普通文本或 PNG）
    hdr[0] = 0x89;
    r = ota_validate_header(hdr, sizeof(hdr), OTA_CHIP_ID_ESP32C3, "esp32c3", NULL, 0);
    CHECK(r == OTA_VAL_ERR_BAD_MAGIC, "首字节非 0xE9 返回 BAD_MAGIC");

    // 4) 目标芯片不匹配（例如误传 ESP32-S3 固件 0x0009）
    make_valid_hdr(hdr, 0x0009u, "esp32c3", "v1.0");
    r = ota_validate_header(hdr, sizeof(hdr), OTA_CHIP_ID_ESP32C3, "esp32c3", NULL, 0);
    CHECK(r == OTA_VAL_ERR_BAD_CHIP, "非 ESP32-C3 芯片 ID 返回 BAD_CHIP");

    // 5) esp_app_desc 魔数错误（例如误传 bootloader.bin）
    make_valid_hdr(hdr, OTA_CHIP_ID_ESP32C3, "esp32c3", "v1.0");
    wr_le32(hdr + 32, 0x12345678u);
    r = ota_validate_header(hdr, sizeof(hdr), OTA_CHIP_ID_ESP32C3, "esp32c3", NULL, 0);
    CHECK(r == OTA_VAL_ERR_BAD_APP_DESC, "app_desc 魔数损坏返回 BAD_APP_DESC");

    // 6) project_name 不匹配（防止刷错其他工程固件）
    make_valid_hdr(hdr, OTA_CHIP_ID_ESP32C3, "other_board", "v1.0");
    r = ota_validate_header(hdr, sizeof(hdr), OTA_CHIP_ID_ESP32C3, "esp32c3", NULL, 0);
    CHECK(r == OTA_VAL_ERR_BAD_PROJECT, "project_name 不匹配返回 BAD_PROJECT");

    // 7) project_name 32 字节全非零无 NUL 终止符
    make_valid_hdr(hdr, OTA_CHIP_ID_ESP32C3, "esp32c3", "v1.0");
    memset(hdr + 32 + 48, 'A', 32);
    r = ota_validate_header(hdr, sizeof(hdr), OTA_CHIP_ID_ESP32C3, "esp32c3", NULL, 0);
    CHECK(r == OTA_VAL_ERR_BAD_PROJECT, "未 NUL 终止的 project_name 返回 BAD_PROJECT");

    printf("\n=== 结果: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
