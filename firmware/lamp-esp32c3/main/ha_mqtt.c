// ha_mqtt.c — Home Assistant 本地 MQTT Discovery 客户端
// 特点：
//  - 默认关闭且不占任何连接资源；Web 设置页启用并填写局域网 Broker 后自动发现上线。
//  - 暴露 3 个原生 HA Light 实体：双色温主灯 + Y 暖光通道 + W 白光通道，支持双向实时同步。
//  - 监听 <prefix>/status ("online")，Home Assistant 重启后自动重发发现配置与状态。
#include "ha_mqtt.h"
#include "ha_mqtt_proto.h"
#include "app_state.h"
#include "ui_task.h"
#include "mqtt_client.h"
#include "esp_mac.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "ha_mqtt";
static const char *NVS_NS = "ha";

static SemaphoreHandle_t s_lock = NULL;
static ha_mqtt_cfg_t s_cfg;
static esp_mqtt_client_handle_t s_client = NULL; // 仅在 app_main（init/ha_mqtt_service）读写与销毁
static volatile bool s_connected = false;
static volatile bool s_state_dirty = false;
static volatile bool s_reload_pending = false;
static int64_t s_last_pub_us = 0;
static char s_dev_id[20] = "lampas_0000";

#define HA_PUB_MIN_INTERVAL_US (120LL * 1000)   // 旋钮快拧时 120ms 节流合并上报

static void lock(void)   { if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock(void) { if (s_lock) xSemaphoreGive(s_lock); }

static void cfg_defaults(ha_mqtt_cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    c->enabled = false;
    c->port = 1883;
    strcpy(c->prefix, "homeassistant");
}

static void load_cfg(void)
{
    cfg_defaults(&s_cfg);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;

    uint8_t en = 0;
    if (nvs_get_u8(h, "en", &en) == ESP_OK) s_cfg.enabled = (en != 0);

    uint16_t port = 1883;
    if (nvs_get_u16(h, "port", &port) == ESP_OK && port > 0) s_cfg.port = port;

    size_t len = sizeof(s_cfg.host);
    nvs_get_str(h, "host", s_cfg.host, &len);
    len = sizeof(s_cfg.user);
    nvs_get_str(h, "user", s_cfg.user, &len);
    len = sizeof(s_cfg.pass);
    nvs_get_str(h, "pass", s_cfg.pass, &len);
    len = sizeof(s_cfg.prefix);
    if (nvs_get_str(h, "prefix", s_cfg.prefix, &len) != ESP_OK || !s_cfg.prefix[0]) {
        strcpy(s_cfg.prefix, "homeassistant");
    }
    nvs_close(h);
}

static bool save_cfg(const ha_mqtt_cfg_t *c)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = true;
    ok &= (nvs_set_u8(h, "en", c->enabled ? 1 : 0) == ESP_OK);
    ok &= (nvs_set_u16(h, "port", c->port ? c->port : 1883) == ESP_OK);
    ok &= (nvs_set_str(h, "host", c->host) == ESP_OK);
    ok &= (nvs_set_str(h, "user", c->user) == ESP_OK);
    ok &= (nvs_set_str(h, "pass", c->pass) == ESP_OK);
    ok &= (nvs_set_str(h, "prefix", c->prefix[0] ? c->prefix : "homeassistant") == ESP_OK);
    if (ok) ok = (nvs_commit(h) == ESP_OK);
    nvs_close(h);
    return ok;
}

// 简单 JSON 字符串转义，避免设备名含引号/反斜杠破坏 discovery JSON
static void json_escape(const char *src, char *dst, size_t dst_sz)
{
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 2 < dst_sz; i++) {
        if (src[i] == '"' || src[i] == '\\') dst[j++] = '\\';
        dst[j++] = src[i];
    }
    dst[j] = '\0';
}

static void publish_states_now(esp_mqtt_client_handle_t client)
{
    if (!client || !s_connected) return;

    app_state_t st;
    app_state_snapshot(&st);
    bool sw = app_state_get_lamp_swap();
    int y_idx = sw ? 1 : 0;
    int w_idx = sw ? 0 : 1;

    bool y_lit = st.master && st.lamp[y_idx].on && st.lamp[y_idx].pct > 0;
    bool w_lit = st.master && st.lamp[w_idx].on && st.lamp[w_idx].pct > 0;
    uint8_t y_eff = y_lit ? st.lamp[y_idx].pct : 0;
    uint8_t w_eff = w_lit ? st.lamp[w_idx].pct : 0;

    char topic[64], payload[128];

    snprintf(topic, sizeof(topic), "lampas/%s/state", s_dev_id);
    ha_mqtt_format_main_state(payload, sizeof(payload), st.master, y_eff, w_eff);
    esp_mqtt_client_publish(client, topic, payload, 0, 0, 1);

    snprintf(topic, sizeof(topic), "lampas/%s/y/state", s_dev_id);
    ha_mqtt_format_ch_state(payload, sizeof(payload), y_lit, st.lamp[y_idx].pct);
    esp_mqtt_client_publish(client, topic, payload, 0, 0, 1);

    snprintf(topic, sizeof(topic), "lampas/%s/w/state", s_dev_id);
    ha_mqtt_format_ch_state(payload, sizeof(payload), w_lit, st.lamp[w_idx].pct);
    esp_mqtt_client_publish(client, topic, payload, 0, 0, 1);
}

static void publish_discovery(esp_mqtt_client_handle_t client)
{
    if (!client || !s_connected) return;

    char dev_raw[24], dev_esc[48];
    app_state_get_device_name(dev_raw, sizeof(dev_raw));
    json_escape(dev_raw, dev_esc, sizeof(dev_esc));

    char prefix[32];
    lock();
    strncpy(prefix, s_cfg.prefix, sizeof(prefix) - 1);
    prefix[sizeof(prefix) - 1] = '\0';
    unlock();
    if (!prefix[0]) strcpy(prefix, "homeassistant");

    char topic[96];
    char payload[512];

    // 1) 主灯（总开关 + 亮度 + 色温）
    snprintf(topic, sizeof(topic), "%s/light/%s/main/config", prefix, s_dev_id);
    snprintf(payload, sizeof(payload),
             "{\"name\":null,\"uniq_id\":\"%s_main\",\"schema\":\"json\","
             "\"cmd_t\":\"lampas/%s/set\",\"stat_t\":\"lampas/%s/state\","
             "\"avty_t\":\"lampas/%s/avail\",\"bri\":true,\"bri_scl\":100,"
             "\"clrm\":true,\"sup_clrm\":[\"color_temp\"],"
             "\"min_mirs\":%d,\"max_mirs\":%d,"
             "\"dev\":{\"ids\":[\"%s\"],\"name\":\"%s\",\"mf\":\"Lampas\",\"mdl\":\"ESP32-C3 Dual PWM\"}}",
             s_dev_id, s_dev_id, s_dev_id, s_dev_id,
             HA_MIREDS_MIN, HA_MIREDS_MAX, s_dev_id, dev_esc);
    esp_mqtt_client_publish(client, topic, payload, 0, 1, 1);

    // 2) Y 暖光独立通道
    snprintf(topic, sizeof(topic), "%s/light/%s/y/config", prefix, s_dev_id);
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Warm (Y)\",\"uniq_id\":\"%s_y\",\"schema\":\"json\","
             "\"cmd_t\":\"lampas/%s/y/set\",\"stat_t\":\"lampas/%s/y/state\","
             "\"avty_t\":\"lampas/%s/avail\",\"bri\":true,\"bri_scl\":100,"
             "\"dev\":{\"ids\":[\"%s\"]}}",
             s_dev_id, s_dev_id, s_dev_id, s_dev_id, s_dev_id);
    esp_mqtt_client_publish(client, topic, payload, 0, 1, 1);

    // 3) W 白光独立通道
    snprintf(topic, sizeof(topic), "%s/light/%s/w/config", prefix, s_dev_id);
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Cool (W)\",\"uniq_id\":\"%s_w\",\"schema\":\"json\","
             "\"cmd_t\":\"lampas/%s/w/set\",\"stat_t\":\"lampas/%s/w/state\","
             "\"avty_t\":\"lampas/%s/avail\",\"bri\":true,\"bri_scl\":100,"
             "\"dev\":{\"ids\":[\"%s\"]}}",
             s_dev_id, s_dev_id, s_dev_id, s_dev_id, s_dev_id);
    esp_mqtt_client_publish(client, topic, payload, 0, 1, 1);
}

static void handle_mqtt_cmd(esp_mqtt_client_handle_t client,
                            const char *topic, int topic_len,
                            const char *data, int data_len)
{
    char tbuf[96];
    int n = topic_len < (int)sizeof(tbuf) - 1 ? topic_len : (int)sizeof(tbuf) - 1;
    memcpy(tbuf, topic, (size_t)n);
    tbuf[n] = '\0';

    char prefix[32];
    lock();
    strncpy(prefix, s_cfg.prefix, sizeof(prefix) - 1);
    prefix[sizeof(prefix) - 1] = '\0';
    unlock();

    // HA 重启广播 online → 重新发布发现配置和当前状态
    char status_topic[48];
    snprintf(status_topic, sizeof(status_topic), "%s/status", prefix[0] ? prefix : "homeassistant");
    if (strcmp(tbuf, status_topic) == 0) {
        if (data_len == 6 && memcmp(data, "online", 6) == 0) {
            publish_discovery(client);
            publish_states_now(client);
        }
        return;
    }

    ha_cmd_t cmd;
    if (!ha_mqtt_parse_cmd(data, (size_t)data_len, &cmd)) return;

    bool sw = app_state_get_lamp_swap();
    int y_idx = sw ? 1 : 0;
    int w_idx = sw ? 0 : 1;

    char t_main[48], t_y[48], t_w[48];
    snprintf(t_main, sizeof(t_main), "lampas/%s/set", s_dev_id);
    snprintf(t_y,    sizeof(t_y),    "lampas/%s/y/set", s_dev_id);
    snprintf(t_w,    sizeof(t_w),    "lampas/%s/w/set", s_dev_id);

    if (strcmp(tbuf, t_main) == 0) {
        ui_touch();
        if (cmd.has_state && !cmd.state_on) {
            app_state_set_all(false);
            return;
        }
        if (cmd.has_brightness || cmd.has_color_temp) {
            app_state_t st;
            app_state_snapshot(&st);
            uint8_t cur_bri = 0;
            uint16_t cur_mireds = HA_MIREDS_NEUTRAL;
            uint8_t y_eff = (st.master && st.lamp[y_idx].on) ? st.lamp[y_idx].pct : 0;
            uint8_t w_eff = (st.master && st.lamp[w_idx].on) ? st.lamp[w_idx].pct : 0;
            ha_yw_to_bri_mireds(y_eff, w_eff, &cur_bri, &cur_mireds);
            uint8_t bri = cmd.has_brightness ? cmd.brightness : (cur_bri ? cur_bri : 50);
            uint16_t mireds = cmd.has_color_temp ? cmd.color_temp : cur_mireds;
            uint8_t ny = 0, nw = 0;
            ha_mireds_to_yw(bri, mireds, &ny, &nw);
            if (sw) app_state_set_both_pct(nw, ny);
            else    app_state_set_both_pct(ny, nw);
        } else if (cmd.has_state && cmd.state_on) {
            app_state_set_all(true);
        }
        return;
    }

    int ch_idx = -1;
    if (strcmp(tbuf, t_y) == 0) ch_idx = y_idx;
    else if (strcmp(tbuf, t_w) == 0) ch_idx = w_idx;
    if (ch_idx < 0) return;

    ui_touch();
    if (cmd.has_state && !cmd.state_on) {
        app_state_set_on(ch_idx, false);
    } else if (cmd.has_brightness) {
        app_state_set_pct(ch_idx, cmd.brightness);
    } else if (cmd.has_state && cmd.state_on) {
        app_state_set_on(ch_idx, true);
    }
}

static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)arg; (void)base;
    esp_mqtt_event_handle_t ev = (esp_mqtt_event_handle_t)event_data;
    esp_mqtt_client_handle_t client = ev ? ev->client : NULL;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED: {
        lock();
        s_connected = true;
        unlock();
        ESP_LOGI(TAG, "connected to MQTT broker");

        char topic[64];
        snprintf(topic, sizeof(topic), "lampas/%s/avail", s_dev_id);
        esp_mqtt_client_publish(client, topic, "online", 0, 1, 1);

        snprintf(topic, sizeof(topic), "lampas/%s/set", s_dev_id);
        esp_mqtt_client_subscribe(client, topic, 0);
        snprintf(topic, sizeof(topic), "lampas/%s/y/set", s_dev_id);
        esp_mqtt_client_subscribe(client, topic, 0);
        snprintf(topic, sizeof(topic), "lampas/%s/w/set", s_dev_id);
        esp_mqtt_client_subscribe(client, topic, 0);

        char prefix[32];
        lock();
        strncpy(prefix, s_cfg.prefix, sizeof(prefix) - 1);
        prefix[sizeof(prefix) - 1] = '\0';
        unlock();
        snprintf(topic, sizeof(topic), "%s/status", prefix[0] ? prefix : "homeassistant");
        esp_mqtt_client_subscribe(client, topic, 0);

        // 先清 dirty 再发布，避免发布期间并发到达的 ha_mqtt_notify() 被吞掉
        int64_t now = esp_timer_get_time();
        lock();
        s_state_dirty = false;
        s_last_pub_us = now;
        unlock();
        publish_discovery(client);
        publish_states_now(client);
        break;
    }
    case MQTT_EVENT_DISCONNECTED:
        lock();
        s_connected = false;
        unlock();
        ESP_LOGW(TAG, "MQTT disconnected");
        break;
    case MQTT_EVENT_DATA:
        if (client && ev->topic && ev->data && ev->topic_len > 0 && ev->data_len > 0 &&
            ev->current_data_offset == 0 && ev->data_len == ev->total_data_len) {
            handle_mqtt_cmd(client, ev->topic, ev->topic_len, ev->data, ev->data_len);
        }
        break;
    default:
        break;
    }
}

static void stop_client(void)
{
    esp_mqtt_client_handle_t client = s_client;
    s_client = NULL;
    lock();
    s_connected = false;
    unlock();
    if (client) {
        esp_mqtt_client_stop(client);
        esp_mqtt_client_destroy(client);
    }
}

static void start_client_from_cfg(void)
{
    stop_client();

    ha_mqtt_cfg_t c;
    ha_mqtt_get_cfg(&c);
    if (!c.enabled || !c.host[0]) {
        ESP_LOGI(TAG, "HA MQTT disabled");
        return;
    }

    static char uri[96];
    static char lwt_topic[48];
    static char user_buf[32];
    static char pass_buf[64];

    snprintf(uri, sizeof(uri), "mqtt://%s:%u", c.host, (unsigned)(c.port ? c.port : 1883));
    snprintf(lwt_topic, sizeof(lwt_topic), "lampas/%s/avail", s_dev_id);
    strncpy(user_buf, c.user, sizeof(user_buf) - 1); user_buf[sizeof(user_buf) - 1] = '\0';
    strncpy(pass_buf, c.pass, sizeof(pass_buf) - 1); pass_buf[sizeof(pass_buf) - 1] = '\0';

    esp_mqtt_client_config_t mcfg = {
        .broker.address.uri = uri,
        .credentials.client_id = s_dev_id,
        .credentials.username = user_buf[0] ? user_buf : NULL,
        .credentials.authentication.password = pass_buf[0] ? pass_buf : NULL,
        .session.last_will = {
            .topic = lwt_topic,
            .msg = "offline",
            .msg_len = 7,
            .qos = 1,
            .retain = 1,
        },
        .network.reconnect_timeout_ms = 5000,
    };

    s_client = esp_mqtt_client_init(&mcfg);
    if (!s_client) {
        ESP_LOGE(TAG, "esp_mqtt_client_init failed");
        return;
    }
    esp_err_t reg_err = esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    if (reg_err != ESP_OK) {
        ESP_LOGE(TAG, "esp_mqtt_client_register_event failed: %s", esp_err_to_name(reg_err));
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
        return;
    }
    esp_err_t start_err = esp_mqtt_client_start(s_client);
    if (start_err != ESP_OK) {
        ESP_LOGE(TAG, "esp_mqtt_client_start failed: %s", esp_err_to_name(start_err));
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
        return;
    }
    ESP_LOGI(TAG, "HA MQTT starting -> %s (id=%s)", uri, s_dev_id);
}

void ha_mqtt_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        ESP_LOGE(TAG, "ha_mqtt mutex create failed, MQTT disabled");
        return;
    }
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_dev_id, sizeof(s_dev_id), "lampas_%02x%02x", mac[4], mac[5]);
    load_cfg();
    start_client_from_cfg();
}

void ha_mqtt_get_cfg(ha_mqtt_cfg_t *out)
{
    if (!out) return;
    lock();
    *out = s_cfg;
    unlock();
}

bool ha_mqtt_set_cfg(const ha_mqtt_cfg_t *cfg)
{
    if (!cfg || !s_lock) return false;
    ha_mqtt_cfg_t next = *cfg;
    if (next.port == 0) next.port = 1883;
    if (!next.prefix[0]) strcpy(next.prefix, "homeassistant");
    if (!save_cfg(&next)) return false;
    lock();
    s_cfg = next;
    s_state_dirty = false;
    s_reload_pending = true;   // 交由 app_main 在 ha_mqtt_service() 中串行重建客户端，杜绝跨任务 UAF
    unlock();
    return true;
}

bool ha_mqtt_connected(void)
{
    if (!s_lock) return false;
    lock();
    bool conn = s_connected && !s_reload_pending;
    unlock();
    return conn;
}

const char *ha_mqtt_dev_id(void) { return s_dev_id; }

void ha_mqtt_notify(void)
{
    if (s_connected) s_state_dirty = true;
}

void ha_mqtt_service(void)
{
    if (!s_lock) return;

    bool need_reload = false;
    lock();
    if (s_reload_pending) {
        s_reload_pending = false;
        need_reload = true;
    }
    unlock();
    if (need_reload) {
        s_state_dirty = false;
        start_client_from_cfg();
        return;
    }

    if (!s_state_dirty || !s_connected || !s_client) return;
    int64_t now = esp_timer_get_time();
    lock();
    int64_t last_pub = s_last_pub_us;
    unlock();
    if (now - last_pub < HA_PUB_MIN_INTERVAL_US) return;
    lock();
    s_state_dirty = false;
    s_last_pub_us = now;
    unlock();
    publish_states_now(s_client);
}
