// ha_mqtt.h — Home Assistant 本地 MQTT Discovery 接入（可选，默认关闭）
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool     enabled;
    char     host[64];     // MQTT Broker 主机名或局域网 IP（如 192.168.1.10）
    uint16_t port;         // 端口（默认 1883）
    char     user[32];     // 用户名（可空）
    char     pass[64];     // 密码（可空）
    char     prefix[32];   // HA Discovery 前缀（默认 "homeassistant"）
} ha_mqtt_cfg_t;

// 从 NVS 加载配置；若已启用且 host 非空则启动 MQTT 客户端
void ha_mqtt_init(void);

// 读写配置（保存至 NVS 并立即重启/停止 MQTT 客户端）
void ha_mqtt_get_cfg(ha_mqtt_cfg_t *out);
bool ha_mqtt_set_cfg(const ha_mqtt_cfg_t *cfg);

// 当前是否已连上 MQTT Broker
bool ha_mqtt_connected(void);

// 获取本机唯一 HA 设备 ID（如 "lampas_d9d4"）
const char *ha_mqtt_dev_id(void);

// 通知状态已变化（非阻塞，可在 on_state_changed 中调用）
void ha_mqtt_notify(void);

// 主循环周期调用：合并节流后发布最新状态到 HA
void ha_mqtt_service(void);
