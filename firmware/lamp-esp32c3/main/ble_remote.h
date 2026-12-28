// ble_remote.h — ESP32-C3 NimBLE 被动扫描接收端（支持多遥控器：CH592F 旋钮 / nRF52840 手势魔杖等）
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// 启动 NimBLE Observer 被动扫描（初始化失败只降级无线遥控，不影响灯/WiFi/OLED）
void ble_remote_start(void);

// 暂停/恢复 BLE 被动扫描（供 OTA 升级期间释放射频时隙，提升 Wi-Fi 稳定性）
void ble_remote_set_paused(bool paused);

typedef enum {
    BLE_UNBIND_OK = 0,
    BLE_UNBIND_NOT_FOUND,
    BLE_UNBIND_ERR,
} ble_unbind_res_t;

// 配对与多设备绑定管理（供 HTTP /api/remote/* 与 OLED UI 调用）
void             ble_remote_start_pairing(int duration_sec);
bool             ble_remote_is_pairing(void);
int              ble_remote_pairing_remain_sec(void);
uint32_t         ble_remote_pair_seq(void);
uint32_t         ble_remote_bound_id(void);
size_t           ble_remote_bound_ids(uint32_t *out, size_t max_count);
ble_unbind_res_t ble_remote_unbind_id(uint32_t dev_id);
bool             ble_remote_unbind(void);
bool             ble_remote_set_bound_ids(const uint32_t *ids, size_t count);
void             ble_remote_reload_bound(void);
