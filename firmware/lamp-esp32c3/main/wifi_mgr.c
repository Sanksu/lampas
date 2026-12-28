// wifi_mgr.c — AP+STA 双模
// AP: Lampas-<MAC后4位>，WPA2 密码来自 Kconfig（CONFIG_LAMP_AP_PASSWORD）
// STA: 从 NVS 读 SSID/密码/静态IP；连上后局域网可达。
#include "wifi_mgr.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "nvs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>   // calloc/free

static const char *TAG = "wifi";
static const char *NVS_NS = "netcfg";

// AP 密码来自 Kconfig（menuconfig → Lamp 配置 → AP 密码），
// 仓库只保留 Kconfig 里的默认占位值，真实密码写在本地 sdkconfig（已被 .gitignore 排除）。
// WPA2 要求密码 >= 8 位，短于此 esp_wifi_set_config 会返回 ESP_ERR_WIFI_PASSWORD，
// 而初始化处用 ESP_ERROR_CHECK 包裹 → 设备反复重启。故在编译期拦住（sizeof 含结尾 \0）。
#define AP_PASS  CONFIG_LAMP_AP_PASSWORD
_Static_assert(sizeof(CONFIG_LAMP_AP_PASSWORD) >= 9,
               "CONFIG_LAMP_AP_PASSWORD must be at least 8 chars "
               "(menuconfig -> Lamp config -> AP password)");
// 上限：驱动的密码字段是 64 字节，这里用 strncpy 拷贝，要留 1 字节放结尾 \0，所以最多 63 位
// （sizeof 含结尾 \0，63 位对应 64）。光靠 strncpy 的 -Werror=stringop-truncation 兜底不够：
// 那是编译器警告，一旦关掉「警告视为错误」或改成运行时拷贝就失去保护，故显式断言。
_Static_assert(sizeof(CONFIG_LAMP_AP_PASSWORD) <= 64,
               "CONFIG_LAMP_AP_PASSWORD must be at most 63 chars "
               "(WiFi driver password field is 64 bytes, strncpy needs room for NUL)");

static SemaphoreHandle_t s_mode_lock = NULL;
static SemaphoreHandle_t s_ap_ssid_lock = NULL;
static char s_ap_ssid[33];
static volatile bool s_sta_connected = false;
static esp_netif_t *s_netif_sta;
static esp_netif_t *s_netif_ap;

// 锁顺序固定：s_mode_lock -> s_ap_ssid_lock（禁止反向加锁）
static void mode_lock(void)      { if (s_mode_lock) xSemaphoreTake(s_mode_lock, portMAX_DELAY); }
static void mode_unlock(void)    { if (s_mode_lock) xSemaphoreGive(s_mode_lock); }
static void ap_ssid_lock(void)   { if (s_ap_ssid_lock) xSemaphoreTake(s_ap_ssid_lock, portMAX_DELAY); }
static void ap_ssid_unlock(void) { if (s_ap_ssid_lock) xSemaphoreGive(s_ap_ssid_lock); }

void wifi_mgr_get_ap_ssid(char *buf, size_t len)
{
    if (!buf || len == 0) return;
    ap_ssid_lock();
    strncpy(buf, s_ap_ssid, len - 1);
    buf[len - 1] = '\0';
    ap_ssid_unlock();
}

// 向驱动下发当前 s_ap_ssid 对应的 AP 配置（需在已启用 AP 的模式下调用）
static esp_err_t apply_ap_config(void)
{
    char ssid[33];
    wifi_mgr_get_ap_ssid(ssid, sizeof(ssid));
    wifi_config_t apcfg = {0};
    strncpy((char *)apcfg.ap.ssid, ssid, sizeof(apcfg.ap.ssid));
    apcfg.ap.ssid_len = strlen(ssid);
    strncpy((char *)apcfg.ap.password, AP_PASS, sizeof(apcfg.ap.password));
    apcfg.ap.channel = 6;
    apcfg.ap.max_connection = 4;
    apcfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    return esp_wifi_set_config(WIFI_IF_AP, &apcfg);
}

// 重连退避
static volatile bool s_sta_want_connect = false;
static int s_retry_delay_ms = 0;
static esp_timer_handle_t s_retry_timer = NULL;
static volatile bool s_ap_enabled = true;   // AP 热点是否开启（STA 连上后自动关闭）
static volatile bool s_unprovisioned = true; // 未配网（无 STA SSID）；init/set_cfg 时更新，供高频查询
// 主动断开标志：set_cfg / clear_cfg 里自己调 esp_wifi_disconnect() 时置真，
// 让紧接着到来的 WIFI_EVENT_STA_DISCONNECTED 不计入连续失败次数
// （否则每次保存配置都会凭空 +1，与"连续失败 8 次重开 AP"的语义不符）。
static volatile bool s_disconnect_expected = false;

static bool s_ap_timer_armed = false;
static int64_t s_ap_timer_due_us = 0;
static bool s_reopen_timer_armed = false;
static int64_t s_reopen_timer_due_us = 0;
static bool s_temp_timer_armed = false;
static int64_t s_temp_timer_due_us = 0;

static void retry_timer_cb(void *arg)
{
    mode_lock();
    bool want = s_sta_want_connect;
    mode_unlock();
    if (want) esp_wifi_connect();
}

static esp_timer_handle_t s_ap_timer = NULL;
static wifi_defer_cb_t s_ap_close_defer_cb = NULL;

void wifi_mgr_set_ap_close_defer_cb(wifi_defer_cb_t cb)
{
    s_ap_close_defer_cb = cb;
}

// 延迟关闭 AP 的定时器回调：避免在 WiFi 事件回调中直接改模式（已知易死锁）
static void disable_ap_timer_cb(void *arg)
{
    mode_lock();
    int64_t now = esp_timer_get_time();
    if (!s_ap_timer_armed || !s_ap_enabled || now < s_ap_timer_due_us - 1000) {
        mode_unlock();
        return;
    }
    if (s_ap_close_defer_cb && s_ap_close_defer_cb()) {
        // 开屏动画进行中：顺延 300ms 再关闭 AP，避免单核 Wi-Fi 驱动抢占造成动画卡顿
        s_ap_timer_due_us = now + 300LL * 1000;
        if (s_ap_timer) esp_timer_start_once(s_ap_timer, 300ULL * 1000);
        mode_unlock();
        return;
    }
    s_ap_timer_armed = false;
    esp_err_t e = esp_wifi_set_mode(WIFI_MODE_STA);
    if (e == ESP_OK) {
        s_ap_enabled = false;
        ESP_LOGI(TAG, "AP disabled (STA connected)");
    } else {
        ESP_LOGW(TAG, "disable AP failed: %s", esp_err_to_name(e));
    }
    mode_unlock();
}

// 重开 AP 的定时器回调（STA 重连多次失败后恢复热点，避免彻底失联需断电）
static void reopen_ap_timer_cb(void *arg)
{
    mode_lock();
    int64_t now = esp_timer_get_time();
    if (!s_reopen_timer_armed || s_ap_enabled || now < s_reopen_timer_due_us - 1000) {
        mode_unlock();
        return;
    }
    s_reopen_timer_armed = false;
    esp_err_t e = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (e == ESP_OK) {
        esp_err_t ce = apply_ap_config();
        if (ce != ESP_OK) ESP_LOGW(TAG, "reopen AP apply config failed: %s", esp_err_to_name(ce));
        s_ap_enabled = true;
        ESP_LOGI(TAG, "AP reopened (STA failing)");
    } else {
        ESP_LOGW(TAG, "reopen AP failed: %s", esp_err_to_name(e));
    }
    mode_unlock();
}
static esp_timer_handle_t s_ap_reopen_timer = NULL;
#define WIFI_AP_REOPEN_AFTER_FAILS  8       // STA 连续失败多少次后重开 AP
static int s_fail_count = 0;                // STA 连续断开次数

// 离线使用：不配 WiFi，关闭配网提示和热点。已配网时不起作用。
static volatile bool s_offline = false;
// 上电时旋钮是否按住：与离线设置、未配网共同决定是否临时开热点。
static volatile bool s_boot_key_held = false;

// 按住旋钮上电开出的临时配网热点：5 分钟后自动关闭。
// 期间关闭「离线使用」→ 取消定时，热点转为常开；配网成功则按现有逻辑 1.5s 后关闭。
#define WIFI_TEMP_AP_US  (5ULL * 60 * 1000 * 1000)
static esp_timer_handle_t s_temp_ap_timer = NULL;

// 临时热点定时器：与重开热点定时器同一做法，回调里只改 WiFi 模式。
static void temp_ap_timer_cb(void *arg)
{
    mode_lock();
    int64_t now = esp_timer_get_time();
    if (!s_temp_timer_armed || !s_ap_enabled || now < s_temp_timer_due_us - 1000) {
        mode_unlock();
        return;
    }
    s_temp_timer_armed = false;
    esp_err_t e = esp_wifi_set_mode(WIFI_MODE_STA);
    if (e == ESP_OK) {
        s_ap_enabled = false;
        ESP_LOGI(TAG, "temporary config AP closed (5 min timeout)");
    } else {
        ESP_LOGW(TAG, "close temp AP failed: %s", esp_err_to_name(e));
    }
    mode_unlock();
}

// ---------- 事件处理 ----------
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            break;
        case WIFI_EVENT_STA_DISCONNECTED: {
            mode_lock();
            s_sta_connected = false;
            // 撤销「拿到 IP 后 1.5s 关热点」：这 1.5s 内掉线的话热点不该照常关掉，
            // 否则要等连续失败 8 次才重开，期间设备彻底失联。
            s_ap_timer_armed = false;
            s_ap_timer_due_us = 0;
            if (s_ap_timer) esp_timer_stop(s_ap_timer);
            // 主动断开（保存配置/清除配网触发）：只跳过"累计失败次数/重开热点"的判断，
            // 重连照常进行。
            // 注意：esp_wifi_disconnect() 仅在站点已连接时才产生本事件（IDF wifi.rst），
            // 站点空闲时调用它不会有事件到来，标志就会残留。因此这里不能 break 掉整段逻辑，
            // 否则下一次真实掉线会被误判成"主动断开"，不重连也不累计，设备需断电才能恢复。
            bool expected = s_disconnect_expected;
            if (expected) {
                s_disconnect_expected = false;
                ESP_LOGI(TAG, "STA disconnected (expected, not counted)");
            }
            // 重连退避：凭据错误时避免无限刷日志/占满 CPU（1s→递增，封顶 30s）
            if (s_sta_want_connect) {
                s_retry_delay_ms = s_retry_delay_ms < 1000 ? 1000 :
                                   (s_retry_delay_ms * 2 > 30000 ? 30000 : s_retry_delay_ms * 2);
                ESP_LOGW(TAG, "STA disconnected, retry in %d ms", s_retry_delay_ms);
                esp_timer_stop(s_retry_timer);
                esp_timer_start_once(s_retry_timer, (uint64_t)s_retry_delay_ms * 1000);
                // 主动断开不计入失败次数；真实掉线才累计，到阈值且 AP 已关 → 重开 AP
                if (!expected && ++s_fail_count >= WIFI_AP_REOPEN_AFTER_FAILS && !s_ap_enabled) {
                    ESP_LOGW(TAG, "STA failed %d times, reopening AP", s_fail_count);
                    if (s_ap_reopen_timer) {
                        esp_timer_stop(s_ap_reopen_timer);
                        s_reopen_timer_armed = true;
                        s_reopen_timer_due_us = esp_timer_get_time() + 500LL * 1000;
                        esp_timer_start_once(s_ap_reopen_timer, 500 * 1000);
                    }
                }
            } else {
                ESP_LOGW(TAG, "STA disconnected (no reconnect requested)");
            }
            mode_unlock();
            break;
        }
        case WIFI_EVENT_AP_STACONNECTED:
            ESP_LOGI(TAG, "client joined AP");
            break;
        default:
            break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        mode_lock();
        s_sta_connected = true;
        s_retry_delay_ms = 0;   // 连上后退避清零，下次掉线从 1s 起重新计
        s_fail_count = 0;       // 连续失败计数清零
        // 站点空闲时保存配置，esp_wifi_disconnect() 不产生断开事件，s_disconnect_expected 会留到现在，
        // 把之后第一次真实掉线当成主动断开（不计入失败次数，日志也会误导）。拿到 IP 说明之前那次
        // 主动断开（如果有）已经处理完，此后再来的只会是新的断开，所以在这里清掉。
        s_disconnect_expected = false;
        ESP_LOGI(TAG, "STA got IP: " IPSTR, IP2STR(&ev->ip_info.ip));
        // 已连上路由器 → 稍后关闭备用 AP 热点，只保留 STA。
        // 不在事件回调里直接改模式（易死锁），用一次性定时器延后 1.5s 执行。
        if (s_ap_enabled && s_ap_timer) {
            esp_timer_stop(s_ap_timer);
            s_ap_timer_armed = true;
            s_ap_timer_due_us = esp_timer_get_time() + 1500LL * 1000;
            esp_timer_start_once(s_ap_timer, 1500 * 1000);
        }
        mode_unlock();
    }
}

// ---------- NVS 读写 ----------
void wifi_mgr_get_cfg(wifi_cfg_t *out)
{
    memset(out, 0, sizeof(*out));
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    size_t len;
    len = sizeof(out->sta_ssid); nvs_get_str(h, "ssid", out->sta_ssid, &len);
    len = sizeof(out->sta_pass); nvs_get_str(h, "pass", out->sta_pass, &len);
    len = sizeof(out->static_ip); nvs_get_str(h, "sip", out->static_ip, &len);
    len = sizeof(out->gateway);   nvs_get_str(h, "gw",  out->gateway, &len);
    len = sizeof(out->netmask);   nvs_get_str(h, "nm",  out->netmask, &len);
    uint8_t stat = 0; len = sizeof(stat);
    nvs_get_u8(h, "stat", &stat);
    out->use_static = stat != 0;
    uint8_t offline = 0;
    nvs_get_u8(h, "offline", &offline);
    out->offline = offline != 0;
    nvs_close(h);
}

// 校验 IPv4 字符串：esp_ip4addr_aton 对非法/空输入返回 IPADDR_NONE(0xFFFFFFFF)，对 0.0.0.0 返回 0；
// 两者都视为无效。（用 == 0 判断是错的：非法值是 0xFFFFFFFF 而非 0）
static bool is_valid_ipv4(const char *s)
{
    if (!s || s[0] == 0) return false;
    uint32_t v = esp_ip4addr_aton(s);
    return v != 0 && v != 0xFFFFFFFFu;   // 0=0.0.0.0，0xFFFFFFFF=IPADDR_NONE(非法)
}

bool wifi_mgr_set_cfg(const wifi_cfg_t *cfg)
{
    // 静态 IP 校验：启用静态时必须给出可解析的 IP、网关、掩码（否则会配成 0.0.0.0/广播而失联）
    if (cfg->use_static) {
        if (!is_valid_ipv4(cfg->static_ip) ||
            !is_valid_ipv4(cfg->gateway) ||
            !is_valid_ipv4(cfg->netmask)) {
            ESP_LOGE(TAG, "invalid static ip config, reject");
            return false;
        }
    }

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = true;
    ok &= (nvs_set_str(h, "ssid", cfg->sta_ssid) == ESP_OK);
    ok &= (nvs_set_str(h, "pass", cfg->sta_pass) == ESP_OK);
    ok &= (nvs_set_str(h, "sip", cfg->static_ip) == ESP_OK);
    ok &= (nvs_set_str(h, "gw",  cfg->gateway) == ESP_OK);
    ok &= (nvs_set_str(h, "nm",  cfg->netmask) == ESP_OK);
    ok &= (nvs_set_u8(h, "stat", cfg->use_static ? 1 : 0) == ESP_OK);
    ok &= (nvs_set_u8(h, "offline", cfg->offline ? 1 : 0) == ESP_OK);
    if (ok) ok = (nvs_commit(h) == ESP_OK);
    nvs_close(h);
    if (!ok) {
        ESP_LOGE(TAG, "netcfg NVS write failed");
        return false;   // 落盘失败如实返回
    }
    ESP_LOGI(TAG, "netcfg saved, reconnecting STA...");

    mode_lock();
    s_offline = cfg->offline;
    // 配置已保存，取消临时热点 / 关热点 / 失败 8 次重开热点定时器
    s_temp_timer_armed = false; s_temp_timer_due_us = 0;
    s_ap_timer_armed = false;   s_ap_timer_due_us = 0;
    s_reopen_timer_armed = false; s_reopen_timer_due_us = 0;
    if (s_temp_ap_timer) esp_timer_stop(s_temp_ap_timer);
    if (s_ap_timer) esp_timer_stop(s_ap_timer);
    if (s_ap_reopen_timer) esp_timer_stop(s_ap_reopen_timer);

    // 离线使用 + 未配网：不提供热点（此刻正通过热点访问的网页会断开，属预期）。
    // 其余情况保存配置时确保 AP 开启（此前 STA 连上后可能已关 AP，配网需要 AP 可连）。
    if (s_offline && cfg->sta_ssid[0] == 0) {
        if (s_ap_enabled) {
            esp_err_t e = esp_wifi_set_mode(WIFI_MODE_STA);
            if (e == ESP_OK) { s_ap_enabled = false; ESP_LOGI(TAG, "AP closed (offline use)"); }
            else ESP_LOGW(TAG, "close AP for offline failed: %s", esp_err_to_name(e));
        }
    } else if (!s_ap_enabled) {
        esp_err_t e = esp_wifi_set_mode(WIFI_MODE_APSTA);
        if (e == ESP_OK) {
            esp_err_t ce = apply_ap_config();
            if (ce != ESP_OK) ESP_LOGW(TAG, "re-enable AP apply config failed: %s", esp_err_to_name(ce));
            s_ap_enabled = true;
            ESP_LOGI(TAG, "AP re-enabled for reconfig");
        } else {
            ESP_LOGW(TAG, "re-enable AP failed: %s", esp_err_to_name(e));
        }
    }

    // 应用新配置
    if (cfg->sta_ssid[0]) {
        // 有 SSID：设置并连接
        wifi_config_t stacfg = {0};
        // IEEE 802.11 允许满 32 字节 SSID（不要求结尾 NUL），stacfg 已清零故可按完整 32 字节拷贝
        memcpy(stacfg.sta.ssid, cfg->sta_ssid, strnlen(cfg->sta_ssid, sizeof(stacfg.sta.ssid)));
        strncpy((char *)stacfg.sta.password, cfg->sta_pass, sizeof(stacfg.sta.password) - 1);
        stacfg.sta.threshold.authmode = WIFI_AUTH_OPEN;  // 最弱=开放，兼容开放网络；有密码时驱动自动按 WPA2 处理

        s_sta_want_connect = true;
        s_retry_delay_ms = 0;
        s_fail_count = 0;                    // 新配置重新计失败次数
        s_disconnect_expected = true;        // 这次断开是主动的，不计入失败
        esp_wifi_disconnect();
        if (esp_wifi_set_config(WIFI_IF_STA, &stacfg) != ESP_OK) {
            ESP_LOGW(TAG, "set STA config failed");
        }

        if (cfg->use_static && cfg->static_ip[0]) {
            // 静态 IP 需已在上层校验通过（is_valid_ipv4）；这里再解析一次设置
            esp_netif_ip_info_t ip = {0};
            ip.ip.addr      = esp_ip4addr_aton(cfg->static_ip);
            ip.gw.addr      = esp_ip4addr_aton(cfg->gateway);
            ip.netmask.addr = esp_ip4addr_aton(cfg->netmask);
            esp_netif_dhcpc_stop(s_netif_sta);
            esp_netif_set_ip_info(s_netif_sta, &ip);
        } else {
            esp_netif_dhcpc_start(s_netif_sta);
        }
        esp_wifi_connect();
    } else {
        // 空 SSID：真正断开并清除驱动内 STA 配置（否则会一直连旧 WiFi），并恢复 DHCP
        s_sta_want_connect = false;
        if (s_retry_timer) esp_timer_stop(s_retry_timer);
        s_sta_connected = false;
        s_fail_count = 0;
        s_disconnect_expected = true;        // 主动断开，不计入失败
        esp_wifi_disconnect();
        wifi_config_t empty = {0};
        if (esp_wifi_set_config(WIFI_IF_STA, &empty) != ESP_OK) {
            ESP_LOGW(TAG, "clear STA config failed (driver may keep old cfg)");
        }
        if (s_netif_sta) {
            esp_err_t de = esp_netif_dhcpc_start(s_netif_sta);
            if (de != ESP_OK && de != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
                ESP_LOGW(TAG, "set cfg: dhcpc start failed: %s", esp_err_to_name(de));
            }
        }
        ESP_LOGI(TAG, "STA cleared (empty ssid)");
    }
    // 配网状态变化 → 更新缓存（呼吸灯据此判断是否提示）
    s_unprovisioned = (cfg->sta_ssid[0] == 0);
    mode_unlock();
    return true;
}

// ---------- AP 名 ----------
// 空串表示恢复默认名（合法）。非空时逐字节检查：只允许可打印 ASCII（0x20~0x7E）且不超过 32 字节。
// 不接受多字节字符：SSID 上限是 32 字节，按字节存会切在半个字符上。
bool wifi_mgr_ap_name_valid(const char *name)
{
    if (!name || name[0] == 0) return true;
    size_t n = strlen(name);
    if (n > 32) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c > 0x7E) return false;
    }
    return true;
}

// ---------- 初始化 ----------
void wifi_mgr_set_boot_key_held(bool held) { s_boot_key_held = held; }

void wifi_mgr_init(void)
{
    if (!s_mode_lock) s_mode_lock = xSemaphoreCreateMutex();
    if (!s_ap_ssid_lock) s_ap_ssid_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK((s_mode_lock && s_ap_ssid_lock) ? ESP_OK : ESP_FAIL);
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    char default_ssid[33];
    snprintf(default_ssid, sizeof(default_ssid), "Lampas-%02X%02X", mac[4], mac[5]);
    // AP 名优先用 NVS 里保存的自定义名，没有则用默认 Lampas-XXXX
    nvs_handle_t h0;
    s_ap_ssid[0] = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h0) == ESP_OK) {
        size_t l = sizeof(s_ap_ssid);
        if (nvs_get_str(h0, "apname", s_ap_ssid, &l) != ESP_OK) s_ap_ssid[0] = 0;
        nvs_close(h0);
    }
    // 旧固件可能存了不合法的名字（多字节字符被截断、超过 32 字节）：回退默认名，别拿它起热点
    if (s_ap_ssid[0] != 0 && !wifi_mgr_ap_name_valid(s_ap_ssid)) {
        ESP_LOGW(TAG, "stored AP name invalid (need printable ASCII, <= 32 bytes), using default");
        s_ap_ssid[0] = 0;
    }
    if (s_ap_ssid[0] == 0) strncpy(s_ap_ssid, default_ssid, sizeof(s_ap_ssid) - 1);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_netif_sta = esp_netif_create_default_wifi_sta();
    s_netif_ap  = esp_netif_create_default_wifi_ap();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    // 配置只存 RAM，避免驱动把 STA 配置另存 NVS 导致清空 SSID 后重启又连旧网
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    // 重连退避定时器
    const esp_timer_create_args_t rt = { .callback = retry_timer_cb, .name = "wifi_retry" };
    ESP_ERROR_CHECK(esp_timer_create(&rt, &s_retry_timer));
    const esp_timer_create_args_t at = { .callback = disable_ap_timer_cb, .name = "wifi_apoff" };
    ESP_ERROR_CHECK(esp_timer_create(&at, &s_ap_timer));
    const esp_timer_create_args_t art = { .callback = reopen_ap_timer_cb, .name = "wifi_apon" };
    ESP_ERROR_CHECK(esp_timer_create(&art, &s_ap_reopen_timer));
    const esp_timer_create_args_t tmt = { .callback = temp_ap_timer_cb, .name = "wifi_tmpap" };
    ESP_ERROR_CHECK(esp_timer_create(&tmt, &s_temp_ap_timer));

    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL);

    // 先读配置：离线开关要在决定「是否起热点」之前生效
    wifi_cfg_t cfg;
    wifi_mgr_get_cfg(&cfg);
    s_offline = cfg.offline;
    bool offline_idle = s_offline && cfg.sta_ssid[0] == 0;
    // 按住旋钮上电的这一次按压只用于临时开配网热点，用完即清，避免影响后续判断
    bool temp_ap = offline_idle && s_boot_key_held;
    s_boot_key_held = false;

    // AP 配置
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(apply_ap_config());
    // 离线使用且未配网：先把 AP 配置写进驱动，再切回 STA 模式后启动，
    // 这样热点从头到尾不会对外的同时，后续恢复配网也不用重新配置。
    if (offline_idle && !temp_ap) ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    // STA 配置（若 NVS 有且静态 IP 合法）
    if (cfg.use_static && cfg.static_ip[0]) {
        if (is_valid_ipv4(cfg.static_ip) &&
            is_valid_ipv4(cfg.gateway) &&
            is_valid_ipv4(cfg.netmask)) {
            esp_netif_ip_info_t ip = {0};
            ip.ip.addr      = esp_ip4addr_aton(cfg.static_ip);
            ip.gw.addr      = esp_ip4addr_aton(cfg.gateway);
            ip.netmask.addr = esp_ip4addr_aton(cfg.netmask);
            esp_netif_dhcpc_stop(s_netif_sta);
            esp_netif_set_ip_info(s_netif_sta, &ip);
        } else {
            ESP_LOGW(TAG, "stored static ip invalid, falling back to DHCP");
        }
    }
    if (cfg.sta_ssid[0]) {
        wifi_config_t stacfg = {0};
        memcpy(stacfg.sta.ssid, cfg.sta_ssid, strnlen(cfg.sta_ssid, sizeof(stacfg.sta.ssid)));
        strncpy((char *)stacfg.sta.password, cfg.sta_pass, sizeof(stacfg.sta.password) - 1);
        stacfg.sta.threshold.authmode = WIFI_AUTH_OPEN;  // 最弱=开放，兼容开放网络；有密码时驱动自动按 WPA2 处理
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &stacfg));
    }

    // 在启动 WiFi 驱动前先置好缓存状态，避免事件/查询看到未初始化状态
    s_ap_enabled = !(offline_idle && !temp_ap);
    s_unprovisioned = (cfg.sta_ssid[0] == 0);
    s_sta_want_connect = (cfg.sta_ssid[0] != 0);
    s_retry_delay_ms = 0;

    ESP_ERROR_CHECK(esp_wifi_start());
    if (cfg.sta_ssid[0]) {
        ESP_LOGI(TAG, "connecting STA to %s", cfg.sta_ssid);
        esp_wifi_connect();
    }

    if (temp_ap) {
        // 临时配网热点：常开启动，但 5 分钟后自动关闭
        mode_lock();
        s_temp_timer_armed = true;
        s_temp_timer_due_us = esp_timer_get_time() + (int64_t)WIFI_TEMP_AP_US;
        esp_timer_start_once(s_temp_ap_timer, WIFI_TEMP_AP_US);
        mode_unlock();
        ESP_LOGI(TAG, "temporary config AP on for 5 min (knob held at boot)");
    }
    ESP_LOGI(TAG, "AP: %s  (WPA2)%s%s", s_ap_ssid,
             s_unprovisioned ? "  [unprovisioned]" : "",
             offline_idle ? (temp_ap ? "  [offline, temp AP]" : "  [offline, AP off]") : "");
}

bool wifi_mgr_sta_connected(void) { return s_sta_connected; }
const char *wifi_mgr_ap_ssid(void) { return s_ap_ssid; }
bool wifi_mgr_ap_enabled(void) { return s_ap_enabled; }
bool wifi_mgr_unprovisioned(void) { return s_unprovisioned; }
bool wifi_mgr_offline_enabled(void) { return s_offline; }
bool wifi_mgr_offline_mode(void) { return s_offline && s_unprovisioned; }
bool wifi_mgr_config_page(void) { return s_unprovisioned && s_ap_enabled; }

// 清除配网信息：擦掉 STA 相关 NVS key（保留 apname 和离线设置），断开 STA；
// 离线使用关闭时重开 AP，开启时保持关闭。
bool wifi_mgr_clear_cfg(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "clear cfg: nvs_open failed");
        return false;
    }
    bool ok = true;
    const char *keys[] = { "ssid", "pass", "sip", "gw", "nm", "stat" };
    for (int i = 0; i < (int)(sizeof(keys) / sizeof(keys[0])); i++) {
        esp_err_t e = nvs_erase_key(h, keys[i]);
        if (e != ESP_OK && e != ESP_ERR_NVS_NOT_FOUND) ok = false;   // 不存在不算失败
    }
    if (ok) ok = (nvs_commit(h) == ESP_OK);
    nvs_close(h);
    if (!ok) {
        ESP_LOGE(TAG, "clear cfg: nvs write failed");
        return false;
    }

    mode_lock();
    // 立即生效：断开 STA、清驱动内配置、恢复 DHCP
    s_sta_want_connect = false;
    s_ap_timer_armed = false;     s_ap_timer_due_us = 0;
    s_reopen_timer_armed = false; s_reopen_timer_due_us = 0;
    s_temp_timer_armed = false;   s_temp_timer_due_us = 0;
    if (s_retry_timer) esp_timer_stop(s_retry_timer);
    if (s_ap_timer) esp_timer_stop(s_ap_timer);
    if (s_ap_reopen_timer) esp_timer_stop(s_ap_reopen_timer);
    if (s_temp_ap_timer) esp_timer_stop(s_temp_ap_timer);   // 临时配网热点随清除一起结束
    s_sta_connected = false;
    s_fail_count = 0;
    s_disconnect_expected = true;            // 主动断开，不计入失败
    esp_wifi_disconnect();
    wifi_config_t empty = {0};
    if (esp_wifi_set_config(WIFI_IF_STA, &empty) != ESP_OK) {
        ESP_LOGW(TAG, "clear cfg: reset STA config failed (driver may keep old cfg)");
    }
    // DHCP 已启动时返回 ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED，这是正常状态而非错误
    if (s_netif_sta) {
        esp_err_t e = esp_netif_dhcpc_start(s_netif_sta);
        if (e != ESP_OK && e != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
            ESP_LOGW(TAG, "clear cfg: dhcpc start failed: %s", esp_err_to_name(e));
        }
    }

    // 清除后必定未配网：离线使用开启则保持热点关闭，否则按原逻辑重开热点
    if (s_offline) {
        if (s_ap_enabled) {
            if (esp_wifi_set_mode(WIFI_MODE_STA) == ESP_OK) {
                s_ap_enabled = false;
                ESP_LOGI(TAG, "AP stays closed after clear (offline use)");
            } else {
                ESP_LOGW(TAG, "clear cfg: close AP for offline failed");
            }
        }
    } else if (!s_ap_enabled) {
        if (esp_wifi_set_mode(WIFI_MODE_APSTA) == ESP_OK) {
            esp_err_t ce = apply_ap_config();
            if (ce != ESP_OK) ESP_LOGW(TAG, "clear cfg: apply AP config failed: %s", esp_err_to_name(ce));
            s_ap_enabled = true;
        } else {
            ESP_LOGW(TAG, "clear cfg: reopen AP failed");
        }
    }

    s_unprovisioned = true;
    char ap_copy[33];
    wifi_mgr_get_ap_ssid(ap_copy, sizeof(ap_copy));
    mode_unlock();
    ESP_LOGI(TAG, "netcfg cleared (AP name kept: %s)", ap_copy);
    return true;
}

// 设置自定义 AP 名：存 NVS 并即时应用到 AP。空串 → 恢复默认 Lampas-XXXX。
bool wifi_mgr_set_ap_name(const char *name)
{
    // 先校验再动 NVS：非法名（含多字节字符或超过 32 字节）一个字节都不该落盘
    if (!wifi_mgr_ap_name_valid(name)) {
        ESP_LOGW(TAG, "reject invalid AP name (need printable ASCII, <= 32 bytes)");
        return false;
    }
    char newname[33];
    if (name && name[0]) {
        strncpy(newname, name, sizeof(newname) - 1);
        newname[sizeof(newname) - 1] = 0;
    } else {
        uint8_t mac[6];
        esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
        snprintf(newname, sizeof(newname), "Lampas-%02X%02X", mac[4], mac[5]);
    }

    // 存 NVS（空串表示恢复默认，则删除键）
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t e;
    if (name && name[0]) e = nvs_set_str(h, "apname", newname);
    else e = nvs_erase_key(h, "apname");
    if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
    bool ok = (e == ESP_OK);
    if (ok) ok = (nvs_commit(h) == ESP_OK);
    nvs_close(h);
    if (!ok) { ESP_LOGE(TAG, "save apname failed"); return false; }

    // 即时应用：在 s_mode_lock 下原子更新名称并按当前 AP 状态重设驱动配置
    mode_lock();
    ap_ssid_lock();
    strncpy(s_ap_ssid, newname, sizeof(s_ap_ssid) - 1);
    s_ap_ssid[sizeof(s_ap_ssid) - 1] = 0;
    ap_ssid_unlock();
    bool apply_ok = true;
    if (s_ap_enabled) {
        if (apply_ap_config() != ESP_OK) {
            ESP_LOGW(TAG, "apply apname failed");
            apply_ok = false;
        }
    }
    mode_unlock();
    if (!apply_ok) return false;
    ESP_LOGI(TAG, "AP name set to: %s", newname);
    return true;
}


void wifi_mgr_get_sta_ip(char *buf, int len)
{
    buf[0] = 0;
    if (!s_netif_sta) return;
    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(s_netif_sta, &ip) == ESP_OK && ip.ip.addr != 0) {
        snprintf(buf, len, IPSTR, IP2STR(&ip.ip));
    }
}

// 扫描周边 WiFi（阻塞，最多约 2-3 秒）。APSTA 模式下扫描期间 STA 可能短暂断连，由重连逻辑恢复。
// 返回：>=0 找到的 AP 数；-1 扫描出错（可与「没找到」区分）。
int wifi_mgr_scan(wifi_scan_ap_t *out, int max)
{
    if (!out || max <= 0) return -1;

    wifi_scan_config_t sc = {0};
    sc.show_hidden = false;
    esp_err_t err = esp_wifi_scan_start(&sc, true);   // 阻塞扫描
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan start failed: %s", esp_err_to_name(err));
        return -1;
    }

    uint16_t ap_num = (uint16_t)max;
    wifi_ap_record_t *recs = calloc(ap_num, sizeof(wifi_ap_record_t));
    if (!recs) return -1;
    err = esp_wifi_scan_get_ap_records(&ap_num, recs);
    if (err != ESP_OK) {
        free(recs);
        ESP_LOGW(TAG, "scan get records failed: %s", esp_err_to_name(err));
        return -1;
    }

    char self_ap[33];
    wifi_mgr_get_ap_ssid(self_ap, sizeof(self_ap));
    int n = 0;
    for (int i = 0; i < ap_num && n < max; i++) {
        if (recs[i].ssid[0] == 0) continue;                       // 跳过隐藏 SSID
        if (strncmp((const char *)recs[i].ssid, self_ap, sizeof(recs[i].ssid)) == 0) continue; // 跳过本机 AP
        strncpy(out[n].ssid, (const char *)recs[i].ssid, sizeof(out[n].ssid) - 1);
        out[n].ssid[sizeof(out[n].ssid) - 1] = 0;
        out[n].rssi = recs[i].rssi;
        out[n].auth = (recs[i].authmode == WIFI_AUTH_OPEN) ? 0 : 1;
        n++;
    }
    free(recs);
    ESP_LOGI(TAG, "scan found %d APs", n);
    return n;
}
