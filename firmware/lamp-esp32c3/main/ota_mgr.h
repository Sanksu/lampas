// ota_mgr.h — 本地流式 OTA 升级与自动回滚确认管理
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    char     version[32];
    char     project[32];
    char     date[16];
    char     time[16];
    char     running_part[16];
    char     next_part[16];
    uint32_t max_size;
    bool     pending_verify;
    bool     in_progress;
    uint8_t  progress_pct;   // 0..100
} ota_info_t;

// 核心子系统启动就绪后调用：若当前镜像处于待验证态则标记有效，取消自动回滚
void ota_mgr_confirm_valid(void);

// 查询当前固件版本、分区与 OTA 状态
void ota_mgr_get_info(ota_info_t *out);

// 供 OLED UI 与主循环查询：是否正处于升级/待重启态、当前进度 0..100
bool    ota_mgr_is_active(void);
uint8_t ota_mgr_progress(void);

// 流式写入会话（单实例互斥）：
//   begin  校验体积与目标分区，暂停 BLE 扫描并唤醒 OLED
//   write  攒齐前 288B 校验镜像头后再触发 esp_ota_begin + 流式写入（坏文件零擦除秒拒）
//   finish 校验完整镜像 SHA256 并切换启动分区（成功时保持 active=true、progress=100 直到重启）
//   abort  清理句柄并恢复 BLE 扫描与 OLED 正常界面
esp_err_t ota_mgr_begin(size_t total_size, char *err_buf, size_t err_sz);
esp_err_t ota_mgr_write(const uint8_t *data, size_t len, char *err_buf, size_t err_sz);
esp_err_t ota_mgr_finish(char *err_buf, size_t err_sz);
void      ota_mgr_abort(void);

// 延时重启（供 HTTP 发送完最终响应后调用）
void ota_mgr_reboot_delayed(uint32_t delay_ms);
