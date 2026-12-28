// ha_mqtt_proto.c — Home Assistant MQTT JSON 协议编解码与双路色温换算
#include "ha_mqtt_proto.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int clamp_i(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

void ha_mireds_to_yw(uint8_t bri, uint16_t mireds, uint8_t *out_y, uint8_t *out_w)
{
    if (!out_y || !out_w) return;
    if (bri > 100) bri = 100;
    if (bri == 0) {
        *out_y = 0;
        *out_w = 0;
        return;
    }

    int m = clamp_i((int)mireds, HA_MIREDS_MIN, HA_MIREDS_MAX);
    int span = HA_MIREDS_MAX - HA_MIREDS_MIN;   // 217
    int num  = m - HA_MIREDS_MIN;               // 0 (纯冷白) .. 217 (纯暖黄)

    // 恒定总功率线性混光：y + w = bri（四舍五入，避免中间色温亮度突增）
    int y = ((int)bri * num + span / 2) / span;
    int w = (int)bri - y;
    if (y < 0) y = 0;
    if (w < 0) w = 0;
    if (y == 0 && w == 0) y = 1;

    *out_y = (uint8_t)y;
    *out_w = (uint8_t)w;
}

void ha_yw_to_bri_mireds(uint8_t y, uint8_t w, uint8_t *out_bri, uint16_t *out_mireds)
{
    if (!out_bri || !out_mireds) return;
    if (y > 100) y = 100;
    if (w > 100) w = 100;
    int sum = (int)y + (int)w;
    if (sum == 0) {
        *out_bri = 0;
        *out_mireds = HA_MIREDS_NEUTRAL;
        return;
    }

    *out_bri = (sum > 100) ? 100 : (uint8_t)sum;
    int span = HA_MIREDS_MAX - HA_MIREDS_MIN;
    int m = HA_MIREDS_MIN + ((int)y * span + sum / 2) / sum;
    *out_mireds = (uint16_t)clamp_i(m, HA_MIREDS_MIN, HA_MIREDS_MAX);
}

// 跳过一个 JSON 字符串（调用时 json[pos] == '"'），返回闭合引号后的下标；未闭合返回 len
static size_t skip_json_str(const char *json, size_t len, size_t pos)
{
    pos++;
    bool esc = false;
    while (pos < len) {
        char c = json[pos++];
        if (esc) { esc = false; continue; }
        if (c == '\\') { esc = true; continue; }
        if (c == '"') return pos;
    }
    return len;
}

// 在有限长度 JSON 对象顶层查找 "key" 后的冒号并跳过空白，跳过嵌套字符串值避免误匹配
static const char *find_json_val(const char *json, size_t len, const char *key)
{
    size_t klen = strlen(key);
    int depth = 0;
    for (size_t i = 0; i < len; ) {
        char c = json[i];
        if (c == '{' || c == '[') { depth++; i++; continue; }
        if (c == '}' || c == ']') { if (depth > 0) depth--; i++; continue; }
        if (c != '"') { i++; continue; }

        size_t str_end = skip_json_str(json, len, i);
        size_t content_len = (str_end > i + 1u && json[str_end - 1u] == '"')
                                 ? (str_end - i - 2u) : 0u;
        size_t j = str_end;
        while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) j++;
        if (depth == 1 && j < len && json[j] == ':') {
            j++;
            while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) j++;
            if (content_len == klen && memcmp(&json[i + 1], key, klen) == 0) {
                return (j < len) ? &json[j] : NULL;
            }
            i = j;
            continue;
        }
        i = str_end;
    }
    return NULL;
}

static bool parse_uint_at(const char *p, const char *end, int *out_val)
{
    if (!p || p >= end || *p < '0' || *p > '9') return false;
    int v = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        if (v < 100000) v = v * 10 + (*p - '0');
        p++;
    }
    // 校验数字后必须是 JSON 分隔符/空白或结尾，拒绝 50abc 等非法值
    if (p < end) {
        char tail = *p;
        if (tail != ',' && tail != '}' && tail != ' ' && tail != '\t' && tail != '\r' && tail != '\n') {
            return false;
        }
    }
    *out_val = v;
    return true;
}

bool ha_mqtt_parse_cmd(const char *json, size_t len, ha_cmd_t *out)
{
    if (!json || len == 0 || !out) return false;
    memset(out, 0, sizeof(*out));
    const char *end = json + len;

    const char *sv = find_json_val(json, len, "state");
    if (sv && sv < end && *sv == '"') {
        sv++;
        if (sv + 2 < end && (sv[0] == 'O' || sv[0] == 'o') &&
            (sv[1] == 'N' || sv[1] == 'n') && sv[2] == '"') {
            out->has_state = true;
            out->state_on = true;
        } else if (sv + 3 < end && (sv[0] == 'O' || sv[0] == 'o') &&
                   (sv[1] == 'F' || sv[1] == 'f') &&
                   (sv[2] == 'F' || sv[2] == 'f') && sv[3] == '"') {
            out->has_state = true;
            out->state_on = false;
        }
    }

    int num = 0;
    const char *bv = find_json_val(json, len, "brightness");
    if (bv && parse_uint_at(bv, end, &num)) {
        out->has_brightness = true;
        out->brightness = (uint8_t)clamp_i(num, 0, 100);
    }

    const char *cv = find_json_val(json, len, "color_temp");
    if (cv && parse_uint_at(cv, end, &num)) {
        out->has_color_temp = true;
        out->color_temp = (uint16_t)clamp_i(num, HA_MIREDS_MIN, HA_MIREDS_MAX);
    }

    return out->has_state || out->has_brightness || out->has_color_temp;
}

int ha_mqtt_format_main_state(char *buf, size_t n, bool master_on, uint8_t y_pct, uint8_t w_pct)
{
    if (!buf || n == 0) return 0;
    uint8_t bri = 0;
    uint16_t mireds = HA_MIREDS_NEUTRAL;
    ha_yw_to_bri_mireds(y_pct, w_pct, &bri, &mireds);
    if (!master_on) bri = 0;
    return snprintf(buf, n,
                    "{\"state\":\"%s\",\"brightness\":%u,\"color_mode\":\"color_temp\",\"color_temp\":%u}",
                    master_on ? "ON" : "OFF", (unsigned)bri, (unsigned)mireds);
}

int ha_mqtt_format_ch_state(char *buf, size_t n, bool lit, uint8_t pct)
{
    if (!buf || n == 0) return 0;
    if (pct > 100) pct = 100;
    return snprintf(buf, n, "{\"state\":\"%s\",\"brightness\":%u}",
                    lit ? "ON" : "OFF", (unsigned)(lit ? pct : 0));
}

bool ha_mqtt_host_valid(const char *host)
{
    if (!host) return false;
    if (host[0] == '\0') return true;
    size_t len = strlen(host);
    if (len > 63u) return false;
    if (host[0] == '.' || host[0] == '-' || host[len - 1u] == '.' || host[len - 1u] == '-') {
        return false;
    }
    bool prev_dot = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)host[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '-';
        if (!ok) return false;
        if (c == '.' && prev_dot) return false;
        prev_dot = (c == '.');
    }
    return true;
}

bool ha_mqtt_prefix_valid(const char *prefix)
{
    if (!prefix) return false;
    if (prefix[0] == '\0') return true;
    size_t len = strlen(prefix);
    if (len > 31u) return false;
    if (prefix[0] == '/' || prefix[len - 1u] == '/') return false;
    bool prev_slash = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)prefix[i];
        if (c < 0x21u || c > 0x7Eu) return false;
        if (c == '+' || c == '#') return false;
        if (c == '/' && prev_slash) return false;
        prev_slash = (c == '/');
    }
    return true;
}
