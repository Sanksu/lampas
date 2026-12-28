// ota_mgr.c — ESP32-C3 本地流式 OTA 升级与自动回滚管理
#include "ota_mgr.h"
#include "ota_validate.h"
#include "ble_remote.h"
#include "ui_task.h"

#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

// 锁定 ota_validate.c 的硬编码字节偏移与当前 ESP-IDF 镜像头结构一致
_Static_assert(offsetof(esp_image_header_t, magic) == 0u, "esp_image_header_t.magic offset changed");
_Static_assert(offsetof(esp_image_header_t, chip_id) == 12u, "esp_image_header_t.chip_id offset changed");
_Static_assert(sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) == 32u,
               "ESP image descriptor base offset changed");
_Static_assert(offsetof(esp_app_desc_t, magic_word) == 0u, "esp_app_desc_t.magic_word offset changed");
_Static_assert(offsetof(esp_app_desc_t, version) == 16u, "esp_app_desc_t.version offset changed");
_Static_assert(offsetof(esp_app_desc_t, project_name) == 48u, "esp_app_desc_t.project_name offset changed");
_Static_assert(sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t) == OTA_IMAGE_HEADER_SIZE,
               "OTA_IMAGE_HEADER_SIZE mismatch");

static const char *TAG = "ota";

static volatile bool s_active = false;
static volatile uint8_t s_progress = 0;

static const esp_partition_t *s_part = NULL;
static esp_ota_handle_t s_handle = 0;
static bool s_ota_started = false;
static size_t s_total_size = 0;
static size_t s_written = 0;
static uint8_t s_hdr_buf[OTA_IMAGE_HEADER_SIZE];
static size_t s_hdr_len = 0;
static char s_new_version[32];

static void set_err(char *buf, size_t sz, const char *msg)
{
    if (!buf || sz == 0) return;
    snprintf(buf, sz, "%s", msg ? msg : "ota error");
}

static void set_err_fmt(char *buf, size_t sz, const char *fmt, ...)
{
    if (!buf || sz == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sz, fmt, ap);
    va_end(ap);
}

static void copy_str(char *dst, size_t dst_sz, const char *src)
{
    if (!dst || dst_sz == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    strncpy(dst, src, dst_sz - 1u);
    dst[dst_sz - 1u] = '\0';
}

void ota_mgr_confirm_valid(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) {
        ESP_LOGW(TAG, "running partition unavailable");
        return;
    }

    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    esp_err_t err = esp_ota_get_state_partition(running, &state);
    if (err == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_err_t mark = esp_ota_mark_app_valid_cancel_rollback();
        if (mark == ESP_OK) {
            ESP_LOGI(TAG, "OTA image on '%s' confirmed valid (rollback cancelled)", running->label);
        } else {
            ESP_LOGE(TAG, "failed to confirm OTA image valid: %s", esp_err_to_name(mark));
        }
    } else {
        ESP_LOGI(TAG, "running partition='%s' state=%d", running->label, (int)state);
    }
}

void ota_mgr_get_info(ota_info_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));

    const esp_app_desc_t *desc = esp_app_get_description();
    if (desc) {
        copy_str(out->version, sizeof(out->version), desc->version);
        copy_str(out->project, sizeof(out->project), desc->project_name);
        copy_str(out->date, sizeof(out->date), desc->date);
        copy_str(out->time, sizeof(out->time), desc->time);
    }

    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running) {
        copy_str(out->running_part, sizeof(out->running_part), running->label);
        esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
        if (esp_ota_get_state_partition(running, &state) == ESP_OK &&
            state == ESP_OTA_IMG_PENDING_VERIFY) {
            out->pending_verify = true;
        }
    }

    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    if (next) {
        copy_str(out->next_part, sizeof(out->next_part), next->label);
        out->max_size = next->size;
    }

    out->in_progress = s_active;
    out->progress_pct = s_progress;
}

bool ota_mgr_is_active(void)
{
    return s_active;
}

uint8_t ota_mgr_progress(void)
{
    return s_progress;
}

esp_err_t ota_mgr_begin(size_t total_size, char *err_buf, size_t err_sz)
{
    if (s_active) {
        set_err(err_buf, err_sz, "ota already in progress");
        return ESP_ERR_INVALID_STATE;
    }

    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        set_err(err_buf, err_sz, "no ota partition in partition table");
        return ESP_ERR_NOT_FOUND;
    }
    if (total_size < OTA_IMAGE_HEADER_SIZE) {
        set_err(err_buf, err_sz, "firmware too small");
        return ESP_ERR_INVALID_SIZE;
    }
    if (total_size > part->size) {
        set_err_fmt(err_buf, err_sz, "firmware too large (%u > %lu)",
                    (unsigned)total_size, (unsigned long)part->size);
        return ESP_ERR_INVALID_SIZE;
    }

    s_part = part;
    s_handle = 0;
    s_ota_started = false;
    s_total_size = total_size;
    s_written = 0;
    s_hdr_len = 0;
    s_new_version[0] = '\0';
    s_progress = 0;
    s_active = true;

    // 临时停掉 BLE 扫描以减少 Wi-Fi/BLE 共存抢占，提升上传稳定性与吞吐
    ble_remote_set_paused(true);
    ui_touch();

    ESP_LOGI(TAG, "OTA begin: target='%s' (0x%lx, max=%lu), incoming=%u bytes",
             part->label, (unsigned long)part->address,
             (unsigned long)part->size, (unsigned)total_size);
    return ESP_OK;
}

static esp_err_t start_flash_with_validated_header(char *err_buf, size_t err_sz)
{
    const esp_app_desc_t *cur = esp_app_get_description();
    const char *expected_proj = (cur && cur->project_name[0]) ? cur->project_name : "esp32c3";

    ota_val_res_t vres = ota_validate_header(s_hdr_buf, s_hdr_len,
                                             OTA_CHIP_ID_ESP32C3, expected_proj,
                                             s_new_version, sizeof(s_new_version));
    if (vres != OTA_VAL_OK) {
        set_err(err_buf, err_sz, ota_validate_err_str(vres));
        ESP_LOGW(TAG, "OTA header rejected: %s", ota_validate_err_str(vres));
        return ESP_ERR_INVALID_ARG;
    }

    // OTA_WITH_SEQUENTIAL_WRITES：逐 4KB 扇区随写随擦，避免一次性擦除 1.9MB 阻塞看门狗/TCP
    esp_err_t err = esp_ota_begin(s_part, OTA_WITH_SEQUENTIAL_WRITES, &s_handle);
    if (err != ESP_OK) {
        set_err_fmt(err_buf, err_sz, "esp_ota_begin failed: %s", esp_err_to_name(err));
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        return err;
    }
    s_ota_started = true;

    err = esp_ota_write(s_handle, s_hdr_buf, s_hdr_len);
    if (err != ESP_OK) {
        set_err_fmt(err_buf, err_sz, "esp_ota_write(hdr) failed: %s", esp_err_to_name(err));
        ESP_LOGE(TAG, "esp_ota_write(hdr) failed: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "OTA header verified: project='%s' new_ver='%s'", expected_proj, s_new_version);
    return ESP_OK;
}

esp_err_t ota_mgr_write(const uint8_t *data, size_t len, char *err_buf, size_t err_sz)
{
    if (!s_active || !s_part) {
        set_err(err_buf, err_sz, "ota session not started");
        return ESP_ERR_INVALID_STATE;
    }
    if (!data || len == 0) return ESP_OK;

    if (len > s_total_size - s_written) {
        set_err(err_buf, err_sz, "received bytes exceed content length");
        return ESP_ERR_INVALID_SIZE;
    }

    const uint8_t *p = data;
    size_t rem = len;

    if (!s_ota_started) {
        size_t need = OTA_IMAGE_HEADER_SIZE - s_hdr_len;
        size_t take = (rem < need) ? rem : need;
        memcpy(s_hdr_buf + s_hdr_len, p, take);
        s_hdr_len += take;
        p += take;
        rem -= take;

        if (s_hdr_len == OTA_IMAGE_HEADER_SIZE) {
            esp_err_t err = start_flash_with_validated_header(err_buf, err_sz);
            if (err != ESP_OK) return err;
        }
    }

    if (rem > 0 && s_ota_started) {
        esp_err_t err = esp_ota_write(s_handle, p, rem);
        if (err != ESP_OK) {
            set_err_fmt(err_buf, err_sz, "esp_ota_write failed: %s", esp_err_to_name(err));
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            return err;
        }
    }

    s_written += len;
    uint32_t pct = (uint32_t)(((uint64_t)s_written * 100u) / (uint64_t)s_total_size);
    if (pct > 99u) pct = 99u;   // 校验通过前停在 99%，finish 成功后置 100%
    s_progress = (uint8_t)pct;
    return ESP_OK;
}

esp_err_t ota_mgr_finish(char *err_buf, size_t err_sz)
{
    if (!s_active || !s_part) {
        set_err(err_buf, err_sz, "ota session not started");
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_ota_started || s_written != s_total_size) {
        set_err(err_buf, err_sz, "incomplete firmware upload");
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t err = esp_ota_end(s_handle);
    s_ota_started = false;
    s_handle = 0;
    if (err != ESP_OK) {
        set_err_fmt(err_buf, err_sz, "image validation failed: %s", esp_err_to_name(err));
        ESP_LOGE(TAG, "image validation failed: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_ota_set_boot_partition(s_part);
    if (err != ESP_OK) {
        set_err_fmt(err_buf, err_sz, "set boot partition failed: %s", esp_err_to_name(err));
        ESP_LOGE(TAG, "set boot partition failed: %s", esp_err_to_name(err));
        return err;
    }

    s_progress = 100;
    ESP_LOGI(TAG, "OTA complete (%u bytes -> '%s', ver='%s'), ready to reboot",
             (unsigned)s_written, s_part->label, s_new_version);
    return ESP_OK;
}

void ota_mgr_abort(void)
{
    if (s_ota_started) {
        esp_ota_abort(s_handle);
        s_ota_started = false;
        s_handle = 0;
    }
    if (s_active) {
        s_active = false;
        s_progress = 0;
        s_part = NULL;
        s_total_size = 0;
        s_written = 0;
        s_hdr_len = 0;
        ble_remote_set_paused(false);
        ESP_LOGW(TAG, "OTA aborted, normal operation resumed");
    }
}

void ota_mgr_reboot_delayed(uint32_t delay_ms)
{
    ESP_LOGI(TAG, "rebooting in %lu ms...", (unsigned long)delay_ms);
    vTaskDelay(pdMS_TO_TICKS(delay_ms));
    esp_restart();
}
