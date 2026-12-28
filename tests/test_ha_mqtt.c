// tests/test_ha_mqtt.c — Home Assistant MQTT 协议与色温混光主机单元测试
#include "ha_mqtt_proto.h"
#include <stdio.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, fmt, ...) do { \
    if (cond) { g_pass++; printf("PASS  "); } \
    else      { g_fail++; printf("FAIL  "); } \
    printf(fmt "\n", ##__VA_ARGS__); \
} while (0)

static void test_mireds_conversion(void)
{
    uint8_t y = 0, w = 0, bri = 0;
    uint16_t mireds = 0;

    // 1) 极冷白（153 mireds）→ 纯 W
    ha_mireds_to_yw(80, HA_MIREDS_MIN, &y, &w);
    CHECK(y == 0 && w == 80, "153 mireds @80%% → Y=0 W=80（实际 %u/%u）", y, w);

    // 2) 极暖黄（370 mireds）→ 纯 Y
    ha_mireds_to_yw(80, HA_MIREDS_MAX, &y, &w);
    CHECK(y == 80 && w == 0, "370 mireds @80%% → Y=80 W=0（实际 %u/%u）", y, w);

    // 3) 中性色温（261 mireds）→ 等功率对半混光
    ha_mireds_to_yw(80, HA_MIREDS_NEUTRAL, &y, &w);
    CHECK(y + w == 80 && y >= 39 && y <= 41, "中性色温 @80%% → 恒功率对半（实际 Y=%u W=%u）", y, w);

    // 4) 往返一致性
    ha_mireds_to_yw(70, 300, &y, &w);
    ha_yw_to_bri_mireds(y, w, &bri, &mireds);
    CHECK(bri == 70 && mireds >= 297 && mireds <= 303,
          "70%%/300 mireds 往返误差 <=3（实际 bri=%u mireds=%u）", bri, mireds);

    // 5) 全灭
    ha_mireds_to_yw(0, 261, &y, &w);
    CHECK(y == 0 && w == 0, "bri=0 → Y=0 W=0");
    ha_yw_to_bri_mireds(0, 0, &bri, &mireds);
    CHECK(bri == 0 && mireds == HA_MIREDS_NEUTRAL, "Y=0 W=0 → bri=0, neutral mireds");
}

static void test_json_cmd_parse(void)
{
    ha_cmd_t c;
    const char *s1 = "{\"state\":\"ON\",\"brightness\":75,\"color_temp\":310}";
    CHECK(ha_mqtt_parse_cmd(s1, strlen(s1), &c), "解析完整 ON+亮度+色温 JSON");
    CHECK(c.has_state && c.state_on && c.has_brightness && c.brightness == 75 &&
          c.has_color_temp && c.color_temp == 310,
          "字段值准确（on=%d bri=%u ct=%u）", c.state_on, c.brightness, c.color_temp);

    const char *s2 = "{\"state\": \"OFF\"}";
    CHECK(ha_mqtt_parse_cmd(s2, strlen(s2), &c) && c.has_state && !c.state_on &&
          !c.has_brightness && !c.has_color_temp,
          "解析 OFF JSON");

    // 越界自动夹取
    const char *s3 = "{\"brightness\":255,\"color_temp\":50}";
    CHECK(ha_mqtt_parse_cmd(s3, strlen(s3), &c) && c.brightness == 100 &&
          c.color_temp == HA_MIREDS_MIN,
          "越界亮度/色温正确夹取（bri=%u ct=%u）", c.brightness, c.color_temp);

    // 无关内容拒绝
    const char *s4 = "{\"foo\":\"bar\"}";
    CHECK(!ha_mqtt_parse_cmd(s4, strlen(s4), &c), "无合法字段 JSON 返回 false");

    // 负例：字符串值内部伪造字段名不得被误解析
    const char *s5 = "{\"msg\":\"\\\"brightness\\\":99,\\\"state\\\":\\\"ON\\\"\"}";
    CHECK(!ha_mqtt_parse_cmd(s5, strlen(s5), &c), "字符串值内嵌的 brightness/state 不被误解析");

    // 负例：数字后紧跟非法尾随字符必须拒绝
    const char *s6 = "{\"brightness\":50abc}";
    CHECK(!ha_mqtt_parse_cmd(s6, strlen(s6), &c), "数字尾随非法字符 50abc 被拒绝");

    // 正例：转义引号字符串后紧跟的真实字段仍正常解析
    const char *s7 = "{\"note\":\"a\\\"b\",\"brightness\":42}";
    CHECK(ha_mqtt_parse_cmd(s7, strlen(s7), &c) && c.has_brightness && c.brightness == 42,
          "转义引号后真实 brightness=42 正常解析");
}

static void test_state_format(void)
{
    char buf[128];
    ha_mqtt_format_main_state(buf, sizeof(buf), true, 60, 20);
    CHECK(strstr(buf, "\"state\":\"ON\"") != NULL &&
          strstr(buf, "\"brightness\":80") != NULL &&
          strstr(buf, "\"color_mode\":\"color_temp\"") != NULL,
          "主灯状态 JSON 完整（%s）", buf);

    ha_mqtt_format_main_state(buf, sizeof(buf), false, 60, 20);
    CHECK(strstr(buf, "\"state\":\"OFF\"") != NULL &&
          strstr(buf, "\"brightness\":0") != NULL,
          "主灯关态 JSON 亮度归零（%s）", buf);

    ha_mqtt_format_ch_state(buf, sizeof(buf), true, 45);
    CHECK(strcmp(buf, "{\"state\":\"ON\",\"brightness\":45}") == 0,
          "单路状态 JSON 精确匹配（%s）", buf);
}

static void test_host_and_prefix_validation(void)
{
    CHECK(ha_mqtt_host_valid("") == true, "空 host 合法（停用态）");
    CHECK(ha_mqtt_host_valid("192.168.1.10") == true, "IPv4 host 合法");
    CHECK(ha_mqtt_host_valid("mqtt.local") == true, "域名 host 合法");
    CHECK(ha_mqtt_host_valid("user@evil.com") == false, "含 @ 的 host 被拒绝（防 URI 注入）");
    CHECK(ha_mqtt_host_valid("192.168.1.10/path") == false, "含 / 的 host 被拒绝");
    CHECK(ha_mqtt_host_valid("192.168.1.10:1883#x") == false, "含 :/# 的 host 被拒绝");
    CHECK(ha_mqtt_host_valid("bad host") == false, "含空格的 host 被拒绝");
    CHECK(ha_mqtt_host_valid("a..b") == false, "含连续点号的 host 被拒绝");
    CHECK(ha_mqtt_host_valid("-bad.local") == false, "前导连字符 host 被拒绝");

    CHECK(ha_mqtt_prefix_valid("") == true, "空 prefix 合法（回落默认）");
    CHECK(ha_mqtt_prefix_valid("homeassistant") == true, "默认 prefix 合法");
    CHECK(ha_mqtt_prefix_valid("ha/home1") == true, "二级路径 prefix 合法");
    CHECK(ha_mqtt_prefix_valid("#") == false, "含 # 通配符 prefix 被拒绝");
    CHECK(ha_mqtt_prefix_valid("home/+/lamp") == false, "含 + 通配符 prefix 被拒绝");
    CHECK(ha_mqtt_prefix_valid("/homeassistant") == false, "前导斜杠 prefix 被拒绝");
    CHECK(ha_mqtt_prefix_valid("homeassistant/") == false, "尾随斜杠 prefix 被拒绝");
    CHECK(ha_mqtt_prefix_valid("ha//bad") == false, "双斜杠 prefix 被拒绝");
    CHECK(ha_mqtt_prefix_valid("ha bad") == false, "含空格 prefix 被拒绝");
    CHECK(ha_mqtt_prefix_valid("01234567890123456789012345678901") == false, "32 字节超长 prefix 被拒绝");
}

int main(void)
{
    printf("=== ha_mqtt_proto 主机测试 ===\n\n");
    test_mireds_conversion();
    test_json_cmd_parse();
    test_state_format();
    test_host_and_prefix_validation();
    printf("\n=== 结果: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
