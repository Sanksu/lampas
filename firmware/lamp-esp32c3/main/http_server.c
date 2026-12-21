// http_server.c — HTTP API + WebSocket + 静态资源（gzip 内嵌）
// API：
//   GET  /api/state              → {"lamp":[{on,pct}x2],"allOn":bool,"selected":0,"ap":"...","ip":"...","sta":bool}
//                                  lamp[i].on 是"实际点亮"（master && on），不是 lamp.on 原值
//   POST /api/lamp?idx=0&pct=60  → 设单路亮度（>0 会打开总开关并点亮该路；两路都为 0 自动关总开关）
//   POST /api/lamp?idx=0&on=1    → 单路开关（开时一并打开总开关并恢复 prev_pct）
//   POST /api/lamp?p0=80&p1=15   → 双路原子设亮度（单次加锁、两路同帧渐变 + 单次 WS 广播）
//   POST /api/master?on=1        → 总开关（两路 pct 全 0 时各给 1%）
//   POST /api/select?idx=1       → 切选中路
//   GET  /api/net                → 网络配置读取（不含密码）
//   POST /api/net  (JSON body)   → 网络配置保存并重连；静态 IP 非法返回 400
//   POST /api/net/clear          → 清除配网（先回响应，500ms 后在 HTTP 任务里执行）
//   GET  /api/scan               → 扫描周边 WiFi；扫描出错返回 500
//   GET  /api/boot               → 上电策略 {"mode":0..2}
//   POST /api/boot?mode=0        → 设置上电策略（0 恢复/1 全开/2 全关）
//   GET  /api/name               → {"device":"...","ap":"...","apOn":bool}
//   POST /api/name (JSON body)   → 设置设备名 / AP 名
//   GET  /api/ota                → 当前固件版本、编译时间、运行/目标分区与单槽上限
//   POST /api/ota  (raw .bin)    → 本地流式 OTA 刷写，校验通过后切换分区并重启
// WS：  /ws  → 状态变化时推送与 /api/state 同结构的 JSON
// 静态：/ → index.html.gz，/app.js → app.js.gz，/style.css → style.css.gz（浏览器解压）
#include "http_server.h"
#include "app_state.h"
#include "wifi_mgr.h"
#include "captive_portal.h"
#include "app_config.h"
#include "ui_task.h"        // ui_touch：网页操作也唤醒 OLED
#include "ble_remote.h"     // 无线旋钮（CH592F）配对/解绑
#include "ha_mqtt.h"        // Home Assistant MQTT Discovery 配置
#include "ota_mgr.h"        // 本地流式 OTA 升级与固件信息
#include "esp_http_server.h"
#include "esp_netif.h"      // esp_ip4addr_aton（静态 IP 校验）
#include "esp_log.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"  // vTaskDelay（清除配网延时执行）
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>   // close()

static const char *TAG = "http";

// EMBED_FILES 生成的外部符号（_binary_<name>_start/_end）
extern const uint8_t index_html_gz_start[] asm("_binary_index_html_gz_start");
extern const uint8_t index_html_gz_end[]   asm("_binary_index_html_gz_end");
extern const uint8_t app_js_gz_start[]     asm("_binary_app_js_gz_start");
extern const uint8_t app_js_gz_end[]       asm("_binary_app_js_gz_end");
extern const uint8_t style_css_gz_start[]  asm("_binary_style_css_gz_start");
extern const uint8_t style_css_gz_end[]    asm("_binary_style_css_gz_end");

static httpd_handle_t s_server = NULL;

// ---------- WebSocket 客户端集合 ----------
#define MAX_WS_CLIENTS 8
static int s_ws_fds[MAX_WS_CLIENTS];
static int s_ws_count = 0;
static SemaphoreHandle_t s_ws_lock;

static void ws_add_client(int fd)
{
    xSemaphoreTake(s_ws_lock, portMAX_DELAY);
    // 去重：已存在则不重复入表
    bool dup = false;
    for (int i = 0; i < s_ws_count; i++) if (s_ws_fds[i] == fd) { dup = true; break; }
    if (!dup) {
        if (s_ws_count < MAX_WS_CLIENTS) s_ws_fds[s_ws_count++] = fd;
        else ESP_LOGW(TAG, "WS table full, drop fd=%d", fd);
    }
    xSemaphoreGive(s_ws_lock);
}

// 从表里移除（需已持锁或在本函数内加锁）
static void ws_remove_client_locked(int fd)
{
    for (int i = 0; i < s_ws_count; i++) {
        if (s_ws_fds[i] == fd) {
            for (int j = i; j < s_ws_count - 1; j++) s_ws_fds[j] = s_ws_fds[j + 1];
            s_ws_count--;
            break;
        }
    }
}

// httpd close_fn：连接关闭时清理并 close(fd)（定义 close_fn 后由回调负责关闭）
static void ws_close_fn(httpd_handle_t hd, int sockfd)
{
    xSemaphoreTake(s_ws_lock, portMAX_DELAY);
    ws_remove_client_locked(sockfd);
    xSemaphoreGive(s_ws_lock);
    close(sockfd);   // 按 IDF 约定，定义 close_fn 后需自行关闭 socket
}

// 生成状态 JSON 字符串
static void build_state_json(char *buf, size_t n)
{
    app_state_t st;
    app_state_snapshot(&st);
    char ip[20];
    wifi_mgr_get_sta_ip(ip, sizeof(ip));

    // 用 cJSON 构造，避免 AP 名/设备名含引号、反斜杠时破坏 JSON（snprintf %s 会失效）
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < LAMP_COUNT; i++) {
        bool lit = st.master && st.lamp[i].on;   // 实际点亮：总开关开 && 该路开
        cJSON *o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "on", lit);
        cJSON_AddNumberToObject(o, "pct", st.lamp[i].pct);
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddItemToObject(root, "lamp", arr);
    cJSON_AddBoolToObject(root, "allOn", st.master);
    cJSON_AddNumberToObject(root, "selected", st.selected);
    cJSON_AddBoolToObject(root, "swap", app_state_get_lamp_swap());
    cJSON_AddBoolToObject(root, "oledFlip", app_state_get_oled_flip());
    cJSON_AddNumberToObject(root, "bootStyle", app_state_get_boot_style());
    cJSON_AddNumberToObject(root, "oledSleep", app_state_get_oled_sleep_sec());
    cJSON_AddStringToObject(root, "ap", wifi_mgr_ap_ssid());
    cJSON_AddStringToObject(root, "ip", ip);
    cJSON_AddBoolToObject(root, "sta", wifi_mgr_sta_connected());
    char *s = cJSON_PrintUnformatted(root);
    if (s) {
        strncpy(buf, s, n - 1);
        buf[n - 1] = 0;
        free(s);
    } else {
        buf[0] = 0;
    }
    cJSON_Delete(root);
}

// 统一的状态 JSON 响应（消除多个 handler 里重复的 set_type+build+send）
static void send_state_json(httpd_req_t *req)
{
    char buf[256];
    build_state_json(buf, sizeof(buf));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
}

// 向单个 fd 发 WS 文本帧（一帧）
static esp_err_t ws_send_text(httpd_handle_t hd, int fd, const char *text)
{
    size_t len = strlen(text);
    httpd_ws_frame_t frame = {
        .final = true,
        .fragmented = false,
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)text,
        .len = len,
    };
    return httpd_ws_send_frame_async(hd, fd, &frame);
}

// 广播请求标志：任意任务置位，主循环任务在 http_ws_service() 里真正发送。
// 这样所有 send 都在单一任务上下文完成，避免跨任务并发 send 导致帧头/帧体交错，
// 也避免慢连接把 UI/HTTP 任务阻塞。
static volatile bool s_ws_pending = false;

void http_ws_broadcast_state(void)
{
    s_ws_pending = true;   // 仅置位，不做 send
}

// 真正执行广播：只由主循环任务周期性调用。
void http_ws_service(void)
{
    if (!s_ws_pending) return;
    s_ws_pending = false;
    if (!s_server) return;

    int fds[MAX_WS_CLIENTS];
    int n = 0;
    xSemaphoreTake(s_ws_lock, portMAX_DELAY);
    n = s_ws_count;
    for (int i = 0; i < n; i++) fds[i] = s_ws_fds[i];
    xSemaphoreGive(s_ws_lock);
    if (n == 0) return;

    char buf[256];
    build_state_json(buf, sizeof(buf));

    int dead[MAX_WS_CLIENTS];
    int ndead = 0;
    for (int i = 0; i < n; i++) {
        // 校验：确认为 WebSocket 会话才发，防 fd 复用把 WS 帧写进普通 HTTP 连接
        if (httpd_ws_get_fd_info(s_server, fds[i]) != HTTPD_WS_CLIENT_WEBSOCKET) {
            dead[ndead++] = fds[i];
            continue;
        }
        if (ws_send_text(s_server, fds[i], buf) != ESP_OK) {
            dead[ndead++] = fds[i];
        }
    }
    if (ndead) {
        xSemaphoreTake(s_ws_lock, portMAX_DELAY);
        for (int i = 0; i < ndead; i++) ws_remove_client_locked(dead[i]);
        xSemaphoreGive(s_ws_lock);
        ESP_LOGI(TAG, "%d WS client(s) dropped", ndead);
    }
}

// ---------- WS handler ----------
static esp_err_t ws_handler(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        // 握手完成：先把首帧发出去，再把 fd 加入广播表。
        // 顺序反了会让主循环的广播插在首帧前后，同一 socket 被并发写 → 帧交错，
        // 前端收到两个 JSON 拼接的坏数据。
        int fd = httpd_req_to_sockfd(req);
        char buf[256];
        build_state_json(buf, sizeof(buf));
        ws_send_text(req->handle, fd, buf);
        ws_add_client(fd);
        ESP_LOGI(TAG, "WS client connected fd=%d", fd);
        return ESP_OK;
    }
    // 收到客户端帧（本设计只做推送，忽略内容）
    httpd_ws_frame_t frame = { .type = HTTPD_WS_TYPE_TEXT };
    uint8_t tmp[128];
    frame.payload = tmp;
    httpd_ws_recv_frame(req, &frame, sizeof(tmp));
    return ESP_OK;
}

// ---------- REST: /api/state ----------
static esp_err_t api_state_get(httpd_req_t *req)
{
    send_state_json(req);
    return ESP_OK;
}

// 从 query 取整型参数；非法（非数字）返回 def，但调用方用 -1 作非法标记可区分缺省
static int query_int(httpd_req_t *req, const char *key, int def)
{
    char qs[128];
    if (httpd_req_get_url_query_str(req, qs, sizeof(qs)) != ESP_OK) return def;
    char val[16];
    if (httpd_query_key_value(qs, key, val, sizeof(val)) == ESP_OK) {
        // 严格解析：必须整体是整数
        char *end = NULL;
        long v = strtol(val, &end, 10);
        if (end == val || *end != 0) return def;   // 非数字 → 视为缺省
        return (int)v;
    }
    return def;
}

// ---------- REST: /api/lamp ----------
// 严格解析 query 里的整型参数：返回 true=存在且合法，false=不存在；*bad=存在但非法
static bool query_int_strict(httpd_req_t *req, const char *key, int *out, bool *bad)
{
    *bad = false;
    char qs[128];
    if (httpd_req_get_url_query_str(req, qs, sizeof(qs)) != ESP_OK) return false;
    char val[16];
    if (httpd_query_key_value(qs, key, val, sizeof(val)) != ESP_OK) return false;
    char *end = NULL;
    long v = strtol(val, &end, 10);
    if (end == val || *end != 0) { *bad = true; return true; }
    *out = (int)v;
    return true;
}

static esp_err_t api_lamp_post(httpd_req_t *req)
{
    ui_touch();   // 网页操作也算“有操作”，唤醒 OLED

    // 支持双路原子设亮度：POST /api/lamp?p0=80&p1=15（预设切换/色温联动同帧同步渐变）
    bool bad = false;
    int p0 = 0, p1 = 0;
    bool has_p0 = query_int_strict(req, "p0", &p0, &bad);
    if (bad) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad p0"); return ESP_FAIL; }
    bool has_p1 = query_int_strict(req, "p1", &p1, &bad);
    if (bad) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad p1"); return ESP_FAIL; }
    if (has_p0 || has_p1) {
        if (!has_p0 || !has_p1 || p0 < 0 || p0 > 100 || p1 < 0 || p1 > 100) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad p0/p1");
            return ESP_FAIL;
        }
        app_state_set_both_pct(p0, p1);
        send_state_json(req);
        return ESP_OK;
    }

    int idx = query_int(req, "idx", -1);
    if (idx < 0 || idx >= LAMP_COUNT) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad idx");
        return ESP_FAIL;
    }
    bool has_pct = false, has_on = false;
    int pct = 0, on = 0;
    has_pct = query_int_strict(req, "pct", &pct, &bad);
    if (bad) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad pct"); return ESP_FAIL; }
    has_on = query_int_strict(req, "on", &on, &bad);
    if (bad) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad on"); return ESP_FAIL; }

    if (has_pct) app_state_set_pct(idx, pct);
    if (has_on)  app_state_set_on(idx, on != 0);

    send_state_json(req);
    return ESP_OK;
}

// ---------- REST: /api/master（统一总开关：同时开/关两路）----------
static esp_err_t api_master_post(httpd_req_t *req)
{
    ui_touch();   // 唤醒 OLED（即使总开关状态未变）
    int on = query_int(req, "on", -1);
    if (on < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing on");
        return ESP_FAIL;
    }
    app_state_set_all(on != 0);
    send_state_json(req);
    return ESP_OK;
}

// ---------- REST: /api/select ----------
static esp_err_t api_select_post(httpd_req_t *req)
{
    ui_touch();   // 唤醒 OLED
    int idx = query_int(req, "idx", -1);
    if (idx < 0 || idx > LAMP_SEL_BOTH) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad idx");
        return ESP_FAIL;
    }
    app_state_select(idx);
    send_state_json(req);
    return ESP_OK;
}

// ---------- REST: /api/swap（调换 Y / W 通道位置）----------
static esp_err_t api_swap_post(httpd_req_t *req)
{
    ui_touch();
    int sw = query_int(req, "swap", -1);
    bool target = (sw < 0) ? !app_state_get_lamp_swap() : (sw != 0);
    if (!app_state_set_lamp_swap(target)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "swap save failed");
        return ESP_FAIL;
    }
    send_state_json(req);
    return ESP_OK;
}

// ---------- REST: /api/oled/flip（OLED 180° 上下翻转）----------
static esp_err_t api_oled_flip_post(httpd_req_t *req)
{
    ui_touch();
    int fl = query_int(req, "flip", -1);
    bool target = (fl < 0) ? !app_state_get_oled_flip() : (fl != 0);
    if (!app_state_set_oled_flip(target)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "flip save failed");
        return ESP_FAIL;
    }
    send_state_json(req);
    return ESP_OK;
}

// ---------- REST: /api/oled/boot（开屏动画风格选择 + 立即 OLED 预览）----------
static esp_err_t api_oled_boot_post(httpd_req_t *req)
{
    ui_touch();
    int style = query_int(req, "style", -1);
    if (style < 0 || style >= APP_BOOT_STYLE_COUNT) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad style");
        return ESP_FAIL;
    }
    if (!app_state_set_boot_style((uint8_t)style)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "boot style save failed");
        return ESP_FAIL;
    }
    ui_replay_boot();
    send_state_json(req);
    return ESP_OK;
}

// ---------- REST: /api/oled/sleep（OLED 自动熄屏时间，0=常亮，5..3600s）----------
static esp_err_t api_oled_sleep_post(httpd_req_t *req)
{
    ui_touch();
    int sec = query_int(req, "sec", -1);
    if (sec < 0 || (sec != 0 && (sec < APP_OLED_SLEEP_MIN_SEC || sec > APP_OLED_SLEEP_MAX_SEC))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad sleep sec");
        return ESP_FAIL;
    }
    if (!app_state_set_oled_sleep_sec((uint16_t)sec)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oled sleep save failed");
        return ESP_FAIL;
    }
    send_state_json(req);
    return ESP_OK;
}

// ---------- REST: /api/ha（Home Assistant 本地 MQTT Discovery 配置）----------
static bool json_depth_ok(const char *s, int max_depth);   // 前向声明

static esp_err_t api_ha_get(httpd_req_t *req)
{
    ha_mqtt_cfg_t c;
    ha_mqtt_get_cfg(&c);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "enabled", c.enabled);
    cJSON_AddStringToObject(root, "host", c.host);
    cJSON_AddNumberToObject(root, "port", c.port ? c.port : 1883);
    cJSON_AddStringToObject(root, "user", c.user);
    cJSON_AddStringToObject(root, "prefix", c.prefix[0] ? c.prefix : "homeassistant");
    cJSON_AddBoolToObject(root, "connected", ha_mqtt_connected());
    cJSON_AddStringToObject(root, "devId", ha_mqtt_dev_id());
    char *s = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, s ? s : "{}");
    free(s);
    cJSON_Delete(root);
    return ESP_OK;
}

static esp_err_t api_ha_post(httpd_req_t *req)
{
    ui_touch();
    char body[512];
    int total = req->content_len < (int)sizeof(body) - 1 ? req->content_len : (int)sizeof(body) - 1;
    if (total <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no body"); return ESP_FAIL; }
    int r = httpd_req_recv(req, body, total);
    if (r <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no body"); return ESP_FAIL; }
    body[r] = 0;
    if (!json_depth_ok(body, 8)) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "json too deep"); return ESP_FAIL; }

    cJSON *root = cJSON_Parse(body);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json");
        return ESP_FAIL;
    }

    ha_mqtt_cfg_t c;
    ha_mqtt_get_cfg(&c);

    cJSON *it = cJSON_GetObjectItem(root, "enabled");
    if (it && cJSON_IsBool(it)) c.enabled = cJSON_IsTrue(it);

    it = cJSON_GetObjectItem(root, "host");
    if (it && cJSON_IsString(it) && it->valuestring) {
        strncpy(c.host, it->valuestring, sizeof(c.host) - 1);
        c.host[sizeof(c.host) - 1] = 0;
    }
    it = cJSON_GetObjectItem(root, "port");
    if (it && cJSON_IsNumber(it)) {
        int pv = it->valueint;
        if (pv < 1 || pv > 65535) {
            cJSON_Delete(root);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad port");
            return ESP_FAIL;
        }
        c.port = (uint16_t)pv;
    }
    it = cJSON_GetObjectItem(root, "user");
    if (it && cJSON_IsString(it) && it->valuestring) {
        strncpy(c.user, it->valuestring, sizeof(c.user) - 1);
        c.user[sizeof(c.user) - 1] = 0;
    }
    it = cJSON_GetObjectItem(root, "pass");
    if (it && cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
        strncpy(c.pass, it->valuestring, sizeof(c.pass) - 1);
        c.pass[sizeof(c.pass) - 1] = 0;
    }
    it = cJSON_GetObjectItem(root, "prefix");
    if (it && cJSON_IsString(it) && it->valuestring) {
        strncpy(c.prefix, it->valuestring, sizeof(c.prefix) - 1);
        c.prefix[sizeof(c.prefix) - 1] = 0;
    }
    cJSON_Delete(root);

    if (!ha_mqtt_set_cfg(&c)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ha save failed");
        return ESP_FAIL;
    }
    return api_ha_get(req);
}

// ---------- REST: /api/presets（快捷场景预设，存 NVS，最多 8 个）----------
static bool json_depth_ok(const char *s, int max_depth);   // 前向声明

static void send_presets_json(httpd_req_t *req)
{
    app_preset_t list[APP_PRESET_MAX];
    int n = app_state_get_presets(list, APP_PRESET_MAX);
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", list[i].name);
        cJSON_AddNumberToObject(o, "y", list[i].y);
        cJSON_AddNumberToObject(o, "w", list[i].w);
        cJSON_AddItemToArray(arr, o);
    }
    char *s = cJSON_PrintUnformatted(arr);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, s ? s : "[]");
    free(s);
    cJSON_Delete(arr);
}

static esp_err_t api_presets_get(httpd_req_t *req)
{
    send_presets_json(req);
    return ESP_OK;
}

static esp_err_t api_presets_post(httpd_req_t *req)
{
    ui_touch();
    char body[768];
    int total = req->content_len < (int)sizeof(body) - 1 ? req->content_len : (int)sizeof(body) - 1;
    if (total <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no body"); return ESP_FAIL; }
    int r = httpd_req_recv(req, body, total);
    if (r <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no body"); return ESP_FAIL; }
    body[r] = 0;
    if (!json_depth_ok(body, 8)) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "json too deep"); return ESP_FAIL; }

    cJSON *arr = cJSON_Parse(body);
    if (!arr || !cJSON_IsArray(arr)) {
        if (arr) cJSON_Delete(arr);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "expect array");
        return ESP_FAIL;
    }

    int count = cJSON_GetArraySize(arr);
    if (count < 0 || count > APP_PRESET_MAX) {
        cJSON_Delete(arr);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "too many presets");
        return ESP_FAIL;
    }

    app_preset_t items[APP_PRESET_MAX];
    memset(items, 0, sizeof(items));
    bool bad = false;
    for (int i = 0; i < count; i++) {
        cJSON *o = cJSON_GetArrayItem(arr, i);
        if (!cJSON_IsObject(o)) { bad = true; break; }
        cJSON *jn = cJSON_GetObjectItem(o, "name");
        cJSON *jy = cJSON_GetObjectItem(o, "y");
        cJSON *jw = cJSON_GetObjectItem(o, "w");
        if (!cJSON_IsString(jn) || !jn->valuestring || !jn->valuestring[0] ||
            !cJSON_IsNumber(jy) || !cJSON_IsNumber(jw)) {
            bad = true; break;
        }
        int yv = jy->valueint;
        int wv = jw->valueint;
        if (yv < 0 || yv > 100 || wv < 0 || wv > 100) { bad = true; break; }
        strncpy(items[i].name, jn->valuestring, APP_PRESET_NAME_MAX - 1);
        items[i].name[APP_PRESET_NAME_MAX - 1] = '\0';
        items[i].y = (uint8_t)yv;
        items[i].w = (uint8_t)wv;
    }
    cJSON_Delete(arr);

    if (bad) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid preset");
        return ESP_FAIL;
    }
    if (!app_state_set_presets(items, count)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "presets save failed");
        return ESP_FAIL;
    }
    send_presets_json(req);
    return ESP_OK;
}

// ---------- REST: /api/remote（无线遥控状态 / 配对 / 解绑，支持多设备）----------
static void send_remote_json(httpd_req_t *req)
{
    uint32_t ids[APP_REMOTE_MAX] = {0};
    size_t n = ble_remote_bound_ids(ids, APP_REMOTE_MAX);
    char first_str[12] = "";
    if (n > 0) snprintf(first_str, sizeof(first_str), "%08lX", (unsigned long)ids[0]);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "bound", n > 0);
    cJSON_AddStringToObject(root, "id", first_str);
    cJSON_AddNumberToObject(root, "count", (double)n);
    cJSON_AddNumberToObject(root, "max", (double)APP_REMOTE_MAX);
    cJSON *arr = cJSON_AddArrayToObject(root, "ids");
    for (size_t i = 0; i < n; i++) {
        char hex[12];
        snprintf(hex, sizeof(hex), "%08lX", (unsigned long)ids[i]);
        cJSON_AddItemToArray(arr, cJSON_CreateString(hex));
    }
    cJSON_AddBoolToObject(root, "pairing", ble_remote_is_pairing());
    cJSON_AddNumberToObject(root, "remainSec", ble_remote_pairing_remain_sec());

    app_remote_cfg_t cfg;
    app_state_get_remote_cfg(&cfg);
    cJSON *cj = cJSON_AddObjectToObject(root, "cfg");
    cJSON_AddNumberToObject(cj, "flip", cfg.flip_power);
    cJSON_AddNumberToObject(cj, "flatRot", cfg.flat_rot);
    cJSON_AddNumberToObject(cj, "tiltRot", cfg.tilt_rot);
    // JSON 键名 doubleTap / tripleTap 保持历史名称以兼容 Web、配置备份与 MCP 客户端
    cJSON_AddNumberToObject(cj, "doubleTap", cfg.edge_flick);
    cJSON_AddNumberToObject(cj, "tripleTap", cfg.btn_dblclick);
    cJSON_AddNumberToObject(cj, "btnClick", cfg.btn_click);
    cJSON_AddNumberToObject(cj, "edgePreset", cfg.edge_preset);

    char *s = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, s ? s : "{}");
    free(s);
    cJSON_Delete(root);
}

static esp_err_t api_remote_get(httpd_req_t *req)
{
    send_remote_json(req);
    return ESP_OK;
}

static esp_err_t api_remote_pair_post(httpd_req_t *req)
{
    ui_touch();
    ble_remote_start_pairing(30);
    send_remote_json(req);
    return ESP_OK;
}

static esp_err_t api_remote_unbind_post(httpd_req_t *req)
{
    ui_touch();
    char qs[64] = {0}, id_val[20] = {0};
    if (httpd_req_get_url_query_str(req, qs, sizeof(qs)) == ESP_OK
        && httpd_query_key_value(qs, "id", id_val, sizeof(id_val)) == ESP_OK
        && id_val[0] != '\0') {
        char *end = NULL;
        unsigned long parsed = strtoul(id_val, &end, 16);
        if (!end || *end != '\0' || parsed == 0 || parsed > 0xFFFFFFFFUL) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid id");
            return ESP_FAIL;
        }
        if (!ble_remote_unbind_id((uint32_t)parsed)) {
            httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "remote not found");
            return ESP_FAIL;
        }
        send_remote_json(req);
        return ESP_OK;
    }

    if (!ble_remote_unbind()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "unbind failed");
        return ESP_FAIL;
    }
    send_remote_json(req);
    return ESP_OK;
}

static esp_err_t api_remote_config_post(httpd_req_t *req)
{
    char body[256] = {0};
    int len = req->content_len;
    if (len <= 0 || len >= (int)sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
        return ESP_FAIL;
    }
    int got = httpd_req_recv(req, body, len);
    if (got <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv failed");
        return ESP_FAIL;
    }
    body[got] = '\0';

    cJSON *j = cJSON_Parse(body);
    if (!j || !cJSON_IsObject(j)) {
        if (j) cJSON_Delete(j);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid json");
        return ESP_FAIL;
    }

    app_remote_cfg_t cfg;
    app_state_get_remote_cfg(&cfg);
    cJSON *v;
    if ((v = cJSON_GetObjectItem(j, "flip"))       && cJSON_IsNumber(v)) cfg.flip_power  = (uint8_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "flatRot"))    && cJSON_IsNumber(v)) cfg.flat_rot    = (uint8_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "tiltRot"))    && cJSON_IsNumber(v)) cfg.tilt_rot    = (uint8_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "doubleTap"))  && cJSON_IsNumber(v)) cfg.edge_flick   = (uint8_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "tripleTap"))  && cJSON_IsNumber(v)) cfg.btn_dblclick = (uint8_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "btnClick"))   && cJSON_IsNumber(v)) cfg.btn_click   = (uint8_t)v->valueint;
    if ((v = cJSON_GetObjectItem(j, "edgePreset")) && cJSON_IsNumber(v)) cfg.edge_preset = (uint8_t)v->valueint;
    cJSON_Delete(j);

    if (!app_state_set_remote_cfg(&cfg)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid config");
        return ESP_FAIL;
    }
    send_remote_json(req);
    return ESP_OK;
}

// ---------- REST: /api/config/export & /api/config/import（完整配置导出/导入）----------
static esp_err_t api_config_export_get(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "version", 1);

    char dev_name[32] = {0};
    app_state_get_device_name(dev_name, sizeof(dev_name));
    cJSON_AddStringToObject(root, "deviceName", dev_name);
    cJSON_AddBoolToObject(root, "lampSwap", app_state_get_lamp_swap());
    cJSON_AddNumberToObject(root, "bootMode", (int)app_state_get_boot_mode());
    cJSON_AddBoolToObject(root, "oledFlip", app_state_get_oled_flip());
    cJSON_AddNumberToObject(root, "oledBoot", (int)app_state_get_boot_style());
    cJSON_AddNumberToObject(root, "oledSleep", (int)app_state_get_oled_sleep_sec());

    // 场景预设
    app_preset_t plist[APP_PRESET_MAX];
    int pn = app_state_get_presets(plist, APP_PRESET_MAX);
    cJSON *parr = cJSON_AddArrayToObject(root, "presets");
    for (int i = 0; i < pn; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "name", plist[i].name);
        cJSON_AddNumberToObject(it, "y", plist[i].y);
        cJSON_AddNumberToObject(it, "w", plist[i].w);
        cJSON_AddItemToArray(parr, it);
    }

    // 已绑定 BLE 遥控器 ID 列表
    uint32_t rids[APP_REMOTE_MAX] = {0};
    int rn = app_state_get_remote_ids(rids, APP_REMOTE_MAX);
    cJSON *rarr = cJSON_AddArrayToObject(root, "remoteIds");
    for (int i = 0; i < rn; i++) {
        char hex[12];
        snprintf(hex, sizeof(hex), "%08lX", (unsigned long)rids[i]);
        cJSON_AddItemToArray(rarr, cJSON_CreateString(hex));
    }

    // 遥控手势映射
    app_remote_cfg_t rcfg;
    app_state_get_remote_cfg(&rcfg);
    cJSON *cj = cJSON_AddObjectToObject(root, "remoteCfg");
    cJSON_AddNumberToObject(cj, "flip", rcfg.flip_power);
    cJSON_AddNumberToObject(cj, "flatRot", rcfg.flat_rot);
    cJSON_AddNumberToObject(cj, "tiltRot", rcfg.tilt_rot);
    cJSON_AddNumberToObject(cj, "doubleTap", rcfg.edge_flick);
    cJSON_AddNumberToObject(cj, "tripleTap", rcfg.btn_dblclick);
    cJSON_AddNumberToObject(cj, "btnClick", rcfg.btn_click);
    cJSON_AddNumberToObject(cj, "edgePreset", rcfg.edge_preset);

    char *s = cJSON_Print(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"lampas-config.json\"");
    httpd_resp_sendstr(req, s ? s : "{}");
    free(s);
    cJSON_Delete(root);
    return ESP_OK;
}

static esp_err_t api_config_import_post(httpd_req_t *req)
{
    int len = req->content_len;
    if (len <= 0 || len > 2048) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body size");
        return ESP_FAIL;
    }
    char *body = calloc(1, (size_t)len + 1u);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }
    int got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, body + got, len - got);
        if (r <= 0) { free(body); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv failed"); return ESP_FAIL; }
        got += r;
    }
    cJSON *j = cJSON_Parse(body);
    free(body);
    if (!j || !cJSON_IsObject(j)) {
        if (j) cJSON_Delete(j);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid json");
        return ESP_FAIL;
    }

    cJSON *v;
    if ((v = cJSON_GetObjectItem(j, "deviceName")) && cJSON_IsString(v) && v->valuestring[0]) {
        if (app_state_set_device_name(v->valuestring)) {
            ui_devname_changed();
        }
    }
    if ((v = cJSON_GetObjectItem(j, "lampSwap")) && cJSON_IsBool(v)) {
        app_state_set_lamp_swap(cJSON_IsTrue(v));
    }
    if ((v = cJSON_GetObjectItem(j, "bootMode")) && cJSON_IsNumber(v)) {
        app_state_set_boot_mode((app_boot_mode_t)v->valueint);
    }
    if ((v = cJSON_GetObjectItem(j, "oledFlip")) && cJSON_IsBool(v)) {
        app_state_set_oled_flip(cJSON_IsTrue(v));
    }
    if ((v = cJSON_GetObjectItem(j, "oledBoot")) && cJSON_IsNumber(v)) {
        app_state_set_boot_style((uint8_t)v->valueint);
    }
    if ((v = cJSON_GetObjectItem(j, "oledSleep")) && cJSON_IsNumber(v)) {
        app_state_set_oled_sleep_sec((uint16_t)v->valueint);
    }
    if ((v = cJSON_GetObjectItem(j, "presets")) && cJSON_IsArray(v)) {
        int n = cJSON_GetArraySize(v);
        if (n >= 0 && n <= APP_PRESET_MAX) {
            app_preset_t plist[APP_PRESET_MAX];
            memset(plist, 0, sizeof(plist));
            bool ok = true;
            for (int i = 0; i < n; i++) {
                cJSON *it = cJSON_GetArrayItem(v, i);
                cJSON *nm = cJSON_GetObjectItem(it, "name");
                cJSON *yv = cJSON_GetObjectItem(it, "y");
                cJSON *wv = cJSON_GetObjectItem(it, "w");
                if (!cJSON_IsString(nm) || !cJSON_IsNumber(yv) || !cJSON_IsNumber(wv)) { ok = false; break; }
                strncpy(plist[i].name, nm->valuestring, sizeof(plist[i].name) - 1);
                plist[i].y = (uint8_t)yv->valueint;
                plist[i].w = (uint8_t)wv->valueint;
            }
            if (ok) app_state_set_presets(plist, n);
        }
    }
    if ((v = cJSON_GetObjectItem(j, "remoteIds")) && cJSON_IsArray(v)) {
        int n = cJSON_GetArraySize(v);
        if (n >= 0 && n <= APP_REMOTE_MAX) {
            uint32_t rids[APP_REMOTE_MAX] = {0};
            int valid = 0;
            for (int i = 0; i < n; i++) {
                cJSON *it = cJSON_GetArrayItem(v, i);
                if (!cJSON_IsString(it)) continue;
                unsigned long val = strtoul(it->valuestring, NULL, 16);
                if (val > 0 && val <= 0xFFFFFFFFUL) rids[valid++] = (uint32_t)val;
            }
            if (app_state_set_remote_ids(rids, valid)) {
                ble_remote_reload_bound();
            }
        }
    }
    if ((v = cJSON_GetObjectItem(j, "remoteCfg")) && cJSON_IsObject(v)) {
        app_remote_cfg_t rcfg;
        app_state_get_remote_cfg(&rcfg);
        cJSON *f;
        if ((f = cJSON_GetObjectItem(v, "flip"))       && cJSON_IsNumber(f)) rcfg.flip_power  = (uint8_t)f->valueint;
        if ((f = cJSON_GetObjectItem(v, "flatRot"))    && cJSON_IsNumber(f)) rcfg.flat_rot    = (uint8_t)f->valueint;
        if ((f = cJSON_GetObjectItem(v, "tiltRot"))    && cJSON_IsNumber(f)) rcfg.tilt_rot    = (uint8_t)f->valueint;
        if ((f = cJSON_GetObjectItem(v, "doubleTap"))  && cJSON_IsNumber(f)) rcfg.edge_flick   = (uint8_t)f->valueint;
        if ((f = cJSON_GetObjectItem(v, "tripleTap"))  && cJSON_IsNumber(f)) rcfg.btn_dblclick = (uint8_t)f->valueint;
        if ((f = cJSON_GetObjectItem(v, "btnClick"))   && cJSON_IsNumber(f)) rcfg.btn_click   = (uint8_t)f->valueint;
        if ((f = cJSON_GetObjectItem(v, "edgePreset")) && cJSON_IsNumber(f)) rcfg.edge_preset = (uint8_t)f->valueint;
        app_state_set_remote_cfg(&rcfg);
    }
    cJSON_Delete(j);

    ui_touch();
    http_ws_broadcast_state();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// ---------- REST: /api/scan（扫描周边 WiFi）----------
static esp_err_t api_scan_get(httpd_req_t *req)
{
    ui_touch();
    wifi_scan_ap_t aps[20];
    int n = wifi_mgr_scan(aps, 20);
    if (n < 0) {
        // 扫描出错（如 STA 正在连接返回 ESP_ERR_WIFI_STATE），与「确实没WiFi」区分
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "scan failed");
        return ESP_FAIL;
    }
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid", aps[i].ssid);
        cJSON_AddNumberToObject(o, "rssi", aps[i].rssi);
        cJSON_AddNumberToObject(o, "auth", aps[i].auth);
        cJSON_AddItemToArray(arr, o);
    }
    char *s = cJSON_PrintUnformatted(arr);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, s ? s : "[]");
    free(s);
    cJSON_Delete(arr);
    return ESP_OK;
}

// ---------- REST: /api/boot（上电行为策略）----------
static esp_err_t api_boot_get(httpd_req_t *req)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "{\"mode\":%d}", (int)app_state_get_boot_mode());
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

static esp_err_t api_boot_post(httpd_req_t *req)
{
    ui_touch();
    int mode = query_int(req, "mode", -1);
    if (mode < 0 || mode > 2) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad mode");
        return ESP_FAIL;
    }
    bool ok = app_state_set_boot_mode((app_boot_mode_t)mode);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return ESP_OK;
}

// ---------- REST: /api/name（设备名 / AP 名）----------
static bool json_depth_ok(const char *s, int max_depth);   // 前向声明（定义在下方）

static esp_err_t api_name_get(httpd_req_t *req)
{
    char devname[48];
    app_state_get_device_name(devname, sizeof(devname));
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "device", devname);
    cJSON_AddStringToObject(root, "ap", wifi_mgr_ap_ssid());
    // 热点当前是否开启：前端据此决定保存名字后的提示（热点关着时不会即时生效）
    cJSON_AddBoolToObject(root, "apOn", wifi_mgr_ap_enabled());
    char *s = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, s ? s : "{}");
    free(s);
    cJSON_Delete(root);
    return ESP_OK;
}

static esp_err_t api_name_post(httpd_req_t *req)
{
    ui_touch();
    char body[256];
    int total = req->content_len < (int)sizeof(body) - 1 ? req->content_len : (int)sizeof(body) - 1;
    if (total <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no body"); return ESP_FAIL; }
    int r = httpd_req_recv(req, body, total);
    if (r <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no body"); return ESP_FAIL; }
    body[r] = 0;
    if (!json_depth_ok(body, 8)) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "json too deep"); return ESP_FAIL; }
    cJSON *root = cJSON_Parse(body);
    if (!root || !cJSON_IsObject(root)) { if (root) cJSON_Delete(root); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json"); return ESP_FAIL; }

    bool ok = true;
    bool bad_input = false;
    cJSON *dn = cJSON_GetObjectItem(root, "device");
    cJSON *an = cJSON_GetObjectItem(root, "ap");
    if (dn) {
        if (!cJSON_IsString(dn) || !dn->valuestring) { ok = false; bad_input = true; }
        else if (!app_state_set_device_name(dn->valuestring)) { ok = false; bad_input = true; }
        else ui_devname_changed();   // 让 OLED 重读设备名并重绘
    }
    if (an) {
        if (!cJSON_IsString(an) || !an->valuestring) { ok = false; bad_input = true; }
        // 热点名：非空时只能可打印 ASCII、不超过 32 字节（否则按字节截断会切坏多字节字符）
        else if (!wifi_mgr_ap_name_valid(an->valuestring)) { ok = false; bad_input = true; }
        else if (!wifi_mgr_set_ap_name(an->valuestring)) ok = false;
    }
    cJSON_Delete(root);
    if (bad_input) {
        // 名字非法（设备名超 21 字符或含非 ASCII；热点名含非 ASCII 或超 32 字节）：
        // 明确回 400，前端据此提示具体规则，而不是笼统失败
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid name");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return ESP_OK;
}

// ---------- REST: /api/net ----------
// 上一次「清除配网」的执行结果：-1=从未执行，0=失败，1=成功。
// 清除是延时执行的，POST 的响应无法反映结果，故在此记录并由 GET /api/net 报出。
static volatile int s_last_clear_ok = -1;

static esp_err_t api_net_get(httpd_req_t *req)
{
    wifi_cfg_t c;
    wifi_mgr_get_cfg(&c);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "ssid", c.sta_ssid);
    cJSON_AddBoolToObject(root, "useStatic", c.use_static);
    cJSON_AddBoolToObject(root, "offline", c.offline);
    cJSON_AddStringToObject(root, "staticIp", c.static_ip);
    cJSON_AddStringToObject(root, "gateway", c.gateway);
    cJSON_AddStringToObject(root, "netmask", c.netmask);
    cJSON_AddStringToObject(root, "ap", wifi_mgr_ap_ssid());
    char ip[20]; wifi_mgr_get_sta_ip(ip, sizeof(ip));
    cJSON_AddStringToObject(root, "ip", ip);
    cJSON_AddBoolToObject(root, "sta", wifi_mgr_sta_connected());
    // 上一次清除配网的结果（前端据此在失败时提示，而不是一律显示"已清除"）
    cJSON_AddNumberToObject(root, "lastClear", s_last_clear_ok);
    char *s = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, s);
    free(s);
    cJSON_Delete(root);
    return ESP_OK;
}

// 括号嵌套深度预检：cJSON 递归下降，深嵌套会撑爆 httpd 8KB 栈。
// 请求体很小，正常配置远达不到；超过限制直接拒绝。
static bool json_depth_ok(const char *s, int max_depth)
{
    int depth = 0;
    bool in_str = false, esc = false;
    for (const char *p = s; *p; p++) {
        char c = *p;
        if (in_str) {
            if (esc) { esc = false; }
            else if (c == '\\') { esc = true; }
            else if (c == '"') { in_str = false; }
            continue;
        }
        if (c == '"') { in_str = true; }
        else if (c == '{' || c == '[') { if (++depth > max_depth) return false; }
        else if (c == '}' || c == ']') { if (depth > 0) depth--; }
    }
    return true;
}

// 取对象字段的三态结果
typedef enum { FIELD_ABSENT = 0, FIELD_OK, FIELD_BADTYPE } field_res_t;

// 仅当字段存在且为字符串时拷贝。
// 返回 FIELD_ABSENT=字段未提供（dst 不动）；FIELD_OK=已拷贝；FIELD_BADTYPE=存在但非字符串。
static field_res_t get_str_field(cJSON *root, const char *key, char *dst, size_t dstsz)
{
    cJSON *it = cJSON_GetObjectItem(root, key);
    if (!it) return FIELD_ABSENT;                                 // 未提供
    if (!cJSON_IsString(it) || !it->valuestring) return FIELD_BADTYPE;  // 类型错误
    strncpy(dst, it->valuestring, dstsz - 1);
    dst[dstsz - 1] = 0;
    return FIELD_OK;
}

static esp_err_t api_net_post(httpd_req_t *req)
{
    ui_touch();   // 唤醒 OLED
    char body[512];
    int total = req->content_len < (int)sizeof(body) - 1 ? req->content_len : (int)sizeof(body) - 1;
    if (total <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no body"); return ESP_FAIL; }
    int r = httpd_req_recv(req, body, total);
    if (r <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "no body"); return ESP_FAIL; }
    body[r] = 0;

    // 深嵌套防护（cJSON 递归解析栈溢出）
    if (!json_depth_ok(body, 8)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "json too deep");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(body);
    if (!root) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json"); return ESP_FAIL; }
    if (!cJSON_IsObject(root)) { cJSON_Delete(root); httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "expect object"); return ESP_FAIL; }

    wifi_cfg_t c;
    wifi_mgr_get_cfg(&c);   // 先读旧值：未提供的字段保持原样
    char old_ssid[33];
    strncpy(old_ssid, c.sta_ssid, sizeof(old_ssid) - 1);
    old_ssid[sizeof(old_ssid) - 1] = 0;

    bool type_ok = true;
    // 普通字符串字段：ABSENT 保持旧值，BADTYPE 拒绝
    if (get_str_field(root, "ssid", c.sta_ssid, sizeof(c.sta_ssid)) == FIELD_BADTYPE) type_ok = false;
    if (get_str_field(root, "staticIp", c.static_ip, sizeof(c.static_ip)) == FIELD_BADTYPE) type_ok = false;
    if (get_str_field(root, "gateway", c.gateway, sizeof(c.gateway)) == FIELD_BADTYPE) type_ok = false;
    if (get_str_field(root, "netmask", c.netmask, sizeof(c.netmask)) == FIELD_BADTYPE) type_ok = false;

    // 密码语义：提供且非空 → 更新；显式空串 → 清空密码（支持开放网络）；
    // 未提供 → 若 SSID 变了则清空（避免沿用上一网络的密码），SSID 未变才保留旧密码。
    char tmp_pass[65] = {0};   // 必须初始化：ABSENT 时不写入，读它会是栈残留
    field_res_t pr = get_str_field(root, "password", tmp_pass, sizeof(tmp_pass));
    if (pr == FIELD_BADTYPE) {
        type_ok = false;
    } else if (pr == FIELD_OK) {
        // 提供（含空串）：空串=清除密码（开放网/重设）
        strncpy(c.sta_pass, tmp_pass, sizeof(c.sta_pass) - 1);
        c.sta_pass[sizeof(c.sta_pass) - 1] = 0;
    } else {
        // 未提供：SSID 改变则清空旧密码，否则保留
        if (strncmp(old_ssid, c.sta_ssid, sizeof(old_ssid)) != 0) {
            c.sta_pass[0] = 0;
        }
    }

    cJSON *it = cJSON_GetObjectItem(root, "useStatic");
    if (it) {
        if (!cJSON_IsBool(it)) type_ok = false;
        else c.use_static = cJSON_IsTrue(it);
    }
    it = cJSON_GetObjectItem(root, "offline");
    if (it) {
        if (!cJSON_IsBool(it)) type_ok = false;
        else c.offline = cJSON_IsTrue(it);
    }
    cJSON_Delete(root);

    if (!type_ok) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad field type");
        return ESP_FAIL;
    }

    // 静态 IP 校验：非法时返回 400（让前端能显示"参数无效"而非"NVS 写入失败"）
    if (c.use_static) {
        uint32_t a;
        bool bad = (c.static_ip[0] == 0 || c.gateway[0] == 0 || c.netmask[0] == 0);
        a = esp_ip4addr_aton(c.static_ip); if (a == 0 || a == 0xFFFFFFFFu) bad = true;
        a = esp_ip4addr_aton(c.gateway);   if (a == 0 || a == 0xFFFFFFFFu) bad = true;
        a = esp_ip4addr_aton(c.netmask);   if (a == 0 || a == 0xFFFFFFFFu) bad = true;
        if (bad) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid static ip");
            return ESP_FAIL;
        }
    }

    bool ok = wifi_mgr_set_cfg(&c);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return ESP_OK;
}

// ---------- REST: /api/net/clear（清除配网信息）----------
// 清除会立刻断开 STA，若在同一次请求里执行，socket 会在响应送达前失效（前端收不到结果）。
// 因此先把响应发出去，再延时 500ms 真正清除。
// 清除过程有 6 次 NVS 擦除和 4 个 WiFi 调用，必须跑在 httpd 任务里（栈 8KB）：
// esp_timer 任务的默认栈只有 3584 字节，放在它的回调里执行有爆栈风险。
// 代价是响应无法反映清除结果，故把结果记在 s_last_clear_ok 里，由 GET /api/net 报出。
static esp_err_t api_net_clear_post(httpd_req_t *req)
{
    ui_touch();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");

    // 延时 500ms 执行清除：足够让 HTTP 响应发到对端
    vTaskDelay(pdMS_TO_TICKS(500));
    bool ok = wifi_mgr_clear_cfg();
    s_last_clear_ok = ok ? 1 : 0;
    if (!ok) ESP_LOGE(TAG, "netcfg clear FAILED (NVS write error)");
    return ESP_OK;
}

// ---------- REST: /api/ota（本地流式 OTA 升级）----------
static esp_err_t send_ota_err(httpd_req_t *req, const char *http_status, const char *msg)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", msg ? msg : "ota failed");
    char *s = cJSON_PrintUnformatted(root);
    httpd_resp_set_status(req, http_status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_sendstr(req, s ? s : "{\"ok\":false,\"error\":\"ota failed\"}");
    free(s);
    cJSON_Delete(root);
    return ESP_FAIL;
}

static esp_err_t api_ota_get(httpd_req_t *req)
{
    ota_info_t info;
    ota_mgr_get_info(&info);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "version", info.version);
    cJSON_AddStringToObject(root, "project", info.project);
    cJSON_AddStringToObject(root, "date", info.date);
    cJSON_AddStringToObject(root, "time", info.time);
    cJSON_AddStringToObject(root, "partition", info.running_part);
    cJSON_AddStringToObject(root, "next", info.next_part);
    cJSON_AddNumberToObject(root, "maxSize", (double)info.max_size);
    cJSON_AddBoolToObject(root, "pendingVerify", info.pending_verify);
    cJSON_AddBoolToObject(root, "updating", info.in_progress);
    cJSON_AddNumberToObject(root, "progress", info.progress_pct);

    char *s = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_sendstr(req, s ? s : "{}");
    free(s);
    cJSON_Delete(root);
    return ESP_OK;
}

static esp_err_t api_ota_post(httpd_req_t *req)
{
    if (req->content_len <= 0) {
        return send_ota_err(req, "400 Bad Request", "empty body (Content-Length required)");
    }

    char err_msg[96] = {0};
    esp_err_t err = ota_mgr_begin((size_t)req->content_len, err_msg, sizeof(err_msg));
    if (err != ESP_OK) {
        const char *st = (err == ESP_ERR_INVALID_STATE) ? "409 Conflict"
                       : (err == ESP_ERR_INVALID_SIZE)  ? "400 Bad Request"
                                                        : "500 Internal Server Error";
        return send_ota_err(req, st, err_msg);
    }

    const size_t BUF_SZ = 4096u;
    uint8_t *buf = (uint8_t *)malloc(BUF_SZ);
    if (!buf) {
        ota_mgr_abort();
        return send_ota_err(req, "500 Internal Server Error", "out of memory");
    }

    size_t remaining = (size_t)req->content_len;
    int timeouts = 0;
    while (remaining > 0) {
        size_t chunk = (remaining > BUF_SZ) ? BUF_SZ : remaining;
        int r = httpd_req_recv(req, (char *)buf, chunk);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts >= 3) {
                free(buf);
                ota_mgr_abort();
                return send_ota_err(req, "408 Request Timeout", "upload timed out");
            }
            continue;
        }
        if (r <= 0) {
            free(buf);
            ota_mgr_abort();
            return send_ota_err(req, "400 Bad Request", "upload interrupted");
        }
        timeouts = 0;
        err = ota_mgr_write(buf, (size_t)r, err_msg, sizeof(err_msg));
        if (err != ESP_OK) {
            free(buf);
            ota_mgr_abort();
            const char *st = (err == ESP_ERR_INVALID_ARG || err == ESP_ERR_INVALID_SIZE)
                             ? "400 Bad Request" : "500 Internal Server Error";
            return send_ota_err(req, st, err_msg);
        }
        remaining -= (size_t)r;
    }
    free(buf);

    err = ota_mgr_finish(err_msg, sizeof(err_msg));
    if (err != ESP_OK) {
        ota_mgr_abort();
        return send_ota_err(req, "400 Bad Request", err_msg);
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_sendstr(req, "{\"ok\":true,\"rebooting\":true}");

    // 留出 800ms 让 HTTP 响应完整送达客户端再重启切换新分区
    ota_mgr_reboot_delayed(800);
    return ESP_OK;
}

// ---------- 静态资源 ----------
static esp_err_t send_gz(httpd_req_t *req, const uint8_t *start, const uint8_t *end, const char *ctype)
{
    size_t len = end - start;
    httpd_resp_set_type(req, ctype);
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    // 不缓存：固件升级后浏览器立即用新页面，避免 1 小时旧页面
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, (const char *)start, len);
}

static esp_err_t index_handler(httpd_req_t *req)
{
    return send_gz(req, index_html_gz_start, index_html_gz_end, "text/html");
}
static esp_err_t js_handler(httpd_req_t *req)
{
    return send_gz(req, app_js_gz_start, app_js_gz_end, "application/javascript");
}
static esp_err_t css_handler(httpd_req_t *req)
{
    return send_gz(req, style_css_gz_start, style_css_gz_end, "text/css");
}

// ---------- 注册 ----------
void http_server_start(void)
{
    s_ws_lock = xSemaphoreCreateMutex();
    if (!s_ws_lock) {
        // WS 客户端表需要锁保护；没有锁宁可不启动 HTTP，也不要带着竞态跑
        ESP_LOGE(TAG, "ws mutex create failed, HTTP server not started");
        return;
    }
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_open_sockets = 7;
    config.lru_purge_enable = true;
    config.stack_size = 8192;
    config.recv_wait_timeout = 15;
    // 须 > 实际注册的 handler 数（本文件 32 个 + captive_portal 的 11 个 = 43），留足余量
    config.max_uri_handlers = 48;
    // captive portal 的 /browsernetworktime/* 需要通配匹配；其余路径都是精确匹配，行为不变
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.close_fn = ws_close_fn;   // 连接关闭回调：清理 WS 表并关闭 socket

    ESP_ERROR_CHECK(httpd_start(&s_server, &config));

    httpd_uri_t state_uri = { .uri="/api/state", .method=HTTP_GET, .handler=api_state_get };
    httpd_uri_t lamp_uri  = { .uri="/api/lamp",  .method=HTTP_POST, .handler=api_lamp_post };
    httpd_uri_t master_uri= { .uri="/api/master",.method=HTTP_POST, .handler=api_master_post };
    httpd_uri_t sel_uri   = { .uri="/api/select",.method=HTTP_POST, .handler=api_select_post };
    httpd_uri_t swap_uri  = { .uri="/api/swap",  .method=HTTP_POST, .handler=api_swap_post };
    httpd_uri_t flip_uri  = { .uri="/api/oled/flip", .method=HTTP_POST, .handler=api_oled_flip_post };
    httpd_uri_t oboot_uri = { .uri="/api/oled/boot", .method=HTTP_POST, .handler=api_oled_boot_post };
    httpd_uri_t osleep_uri= { .uri="/api/oled/sleep",.method=HTTP_POST, .handler=api_oled_sleep_post };
    httpd_uri_t ha_get    = { .uri="/api/ha",        .method=HTTP_GET,  .handler=api_ha_get };
    httpd_uri_t ha_post   = { .uri="/api/ha",        .method=HTTP_POST, .handler=api_ha_post };
    httpd_uri_t pre_get   = { .uri="/api/presets",.method=HTTP_GET, .handler=api_presets_get };
    httpd_uri_t pre_post  = { .uri="/api/presets",.method=HTTP_POST,.handler=api_presets_post };
    httpd_uri_t rem_get   = { .uri="/api/remote", .method=HTTP_GET, .handler=api_remote_get };
    httpd_uri_t rem_pair  = { .uri="/api/remote/pair",   .method=HTTP_POST, .handler=api_remote_pair_post };
    httpd_uri_t rem_unbind= { .uri="/api/remote/unbind", .method=HTTP_POST, .handler=api_remote_unbind_post };
    httpd_uri_t rem_cfg   = { .uri="/api/remote/config", .method=HTTP_POST, .handler=api_remote_config_post };
    httpd_uri_t cfg_exp   = { .uri="/api/config/export", .method=HTTP_GET,  .handler=api_config_export_get };
    httpd_uri_t cfg_imp   = { .uri="/api/config/import", .method=HTTP_POST, .handler=api_config_import_post };
    httpd_uri_t net_get   = { .uri="/api/net",   .method=HTTP_GET, .handler=api_net_get };
    httpd_uri_t scan_get  = { .uri="/api/scan",  .method=HTTP_GET, .handler=api_scan_get };
    httpd_uri_t boot_get  = { .uri="/api/boot",  .method=HTTP_GET, .handler=api_boot_get };
    httpd_uri_t boot_post = { .uri="/api/boot",  .method=HTTP_POST,.handler=api_boot_post };
    httpd_uri_t name_get  = { .uri="/api/name",  .method=HTTP_GET, .handler=api_name_get };
    httpd_uri_t name_post = { .uri="/api/name",  .method=HTTP_POST,.handler=api_name_post };
    httpd_uri_t net_post  = { .uri="/api/net",   .method=HTTP_POST,.handler=api_net_post };
    httpd_uri_t net_clear = { .uri="/api/net/clear", .method=HTTP_POST,.handler=api_net_clear_post };
    httpd_uri_t ota_get   = { .uri="/api/ota",   .method=HTTP_GET, .handler=api_ota_get };
    httpd_uri_t ota_post  = { .uri="/api/ota",   .method=HTTP_POST,.handler=api_ota_post };
    httpd_uri_t ws_uri    = { .uri="/ws", .method=HTTP_GET, .handler=ws_handler,
                              .is_websocket=true, .supported_subprotocol=NULL };
    httpd_uri_t idx_uri   = { .uri="/",          .method=HTTP_GET, .handler=index_handler };
    httpd_uri_t js_uri    = { .uri="/app.js",    .method=HTTP_GET, .handler=js_handler };
    httpd_uri_t css_uri   = { .uri="/style.css", .method=HTTP_GET, .handler=css_handler };

    httpd_register_uri_handler(s_server, &state_uri);
    httpd_register_uri_handler(s_server, &lamp_uri);
    httpd_register_uri_handler(s_server, &master_uri);
    httpd_register_uri_handler(s_server, &sel_uri);
    httpd_register_uri_handler(s_server, &swap_uri);
    httpd_register_uri_handler(s_server, &flip_uri);
    httpd_register_uri_handler(s_server, &oboot_uri);
    httpd_register_uri_handler(s_server, &osleep_uri);
    httpd_register_uri_handler(s_server, &ha_get);
    httpd_register_uri_handler(s_server, &ha_post);
    httpd_register_uri_handler(s_server, &pre_get);
    httpd_register_uri_handler(s_server, &pre_post);
    httpd_register_uri_handler(s_server, &rem_get);
    httpd_register_uri_handler(s_server, &rem_pair);
    httpd_register_uri_handler(s_server, &rem_unbind);
    httpd_register_uri_handler(s_server, &rem_cfg);
    httpd_register_uri_handler(s_server, &cfg_exp);
    httpd_register_uri_handler(s_server, &cfg_imp);
    httpd_register_uri_handler(s_server, &net_get);
    httpd_register_uri_handler(s_server, &scan_get);
    httpd_register_uri_handler(s_server, &boot_get);
    httpd_register_uri_handler(s_server, &boot_post);
    httpd_register_uri_handler(s_server, &name_get);
    httpd_register_uri_handler(s_server, &name_post);
    httpd_register_uri_handler(s_server, &net_post);
    httpd_register_uri_handler(s_server, &net_clear);
    httpd_register_uri_handler(s_server, &ota_get);
    httpd_register_uri_handler(s_server, &ota_post);
    httpd_register_uri_handler(s_server, &ws_uri);
    httpd_register_uri_handler(s_server, &idx_uri);
    httpd_register_uri_handler(s_server, &js_uri);
    httpd_register_uri_handler(s_server, &css_uri);

    // 全部接口注册完再挂 captive portal（它会再注册 11 个探测路径的 302）
    captive_portal_init(s_server);

    ESP_LOGI(TAG, "HTTP server started on :80");
}
