// ha_mqtt_proto.h — Home Assistant MQTT JSON 协议编解码与色温/双路混光换算（纯 C，零 IDF 依赖）
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// HA 色温范围（mireds）：153 ≈ 6500K 冷白（W），370 ≈ 2700K 暖黄（Y）
#define HA_MIREDS_MIN     153
#define HA_MIREDS_MAX     370
#define HA_MIREDS_NEUTRAL 261

typedef struct {
    bool     has_state;
    bool     state_on;
    bool     has_brightness;
    uint8_t  brightness;    // 0..100
    bool     has_color_temp;
    uint16_t color_temp;    // HA_MIREDS_MIN..HA_MIREDS_MAX
} ha_cmd_t;

// 将 HA (brightness 0..100, mireds 153..370) 换算为 Y（暖光）与 W（白光）百分比（0..100）
void ha_mireds_to_yw(uint8_t bri, uint16_t mireds, uint8_t *out_y, uint8_t *out_w);

// 将 Y/W 百分比反算为 HA (brightness 0..100, mireds 153..370)
void ha_yw_to_bri_mireds(uint8_t y, uint8_t w, uint8_t *out_bri, uint16_t *out_mireds);

// 解析 HA MQTT JSON Light 下发命令（如 {"state":"ON","brightness":80,"color_temp":300}）
// 至少识别出一个合法字段时返回 true，否则返回 false
bool ha_mqtt_parse_cmd(const char *json, size_t len, ha_cmd_t *out);

// 格式化主灯（双色温）状态 JSON
int ha_mqtt_format_main_state(char *buf, size_t n, bool master_on, uint8_t y_pct, uint8_t w_pct);

// 格式化单路（Y 或 W）状态 JSON
int ha_mqtt_format_ch_state(char *buf, size_t n, bool lit, uint8_t pct);

// 校验 MQTT Broker 主机名/IPv4（空串视为未填，合法；非空限 <=63 字符、仅 [A-Za-z0-9.-]）
bool ha_mqtt_host_valid(const char *host);

// 校验 HA Discovery 前缀（空串视为默认，合法；非空限 <=31 字节、无空白/+/ #/首尾斜杠/双斜杠）
bool ha_mqtt_prefix_valid(const char *prefix);
