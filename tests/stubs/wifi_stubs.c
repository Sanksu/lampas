// tests/stubs/wifi_stubs.c — WiFi / 事件 / netif / MAC 的模型实现
//
// 驱动是闭源的，这里只按 IDF v5.4.1 docs/en/api-guides/wifi.rst:258-262 的语义建模：
//   - esp_wifi_disconnect() 只在站点已连接时产生 WIFI_EVENT_STA_DISCONNECTED
//   - esp_wifi_connect() 连不上时产生该事件
//   - 真实掉线产生该事件
// 事件全部异步入队，由测试显式派发。
#include "wifi_stub.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_mac.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_EVENTS   64
#define MAX_HANDLERS 8

typedef struct {
    esp_event_base_t base;
    int32_t id;
    ip_event_got_ip_t ip;
} ev_t;

static ev_t s_evq[MAX_EVENTS];
static int  s_ev_head;
static int  s_ev_count;

typedef struct {
    int used;
    esp_event_base_t base;
    int32_t id;
    esp_event_handler_t fn;
    void *arg;
} handler_t;

static handler_t s_handlers[MAX_HANDLERS];

static wifi_mode_t   s_mode = WIFI_MODE_NULL;
static wifi_config_t s_sta_cfg;
static wifi_config_t s_ap_cfg;
static bool          s_sta_connected;   // 驱动视角
static bool          s_attempting;      // 已发起连接、结果事件还没派发
static bool          s_net_up = true;
static bool          s_alt_disconnect_event;   // 连接中 disconnect 是否产生事件
static esp_netif_ip_info_t s_sta_ip;

struct esp_netif_s { int dummy; };
static struct esp_netif_s s_netif_sta_obj;
static struct esp_netif_s s_netif_ap_obj;

static int s_connect_calls;
static int s_disconnect_calls;
static int s_disconnect_events;
static int s_got_ip_events;
static int s_dhcpc_start_calls;
static bool s_dhcpc_enabled = true;

// ---------- 事件队列 ----------
static void ev_enqueue(esp_event_base_t base, int32_t id)
{
    if (s_ev_count >= MAX_EVENTS) {   // 队列满说明模型或测试写错了，直接失败
        fprintf(stderr, "wifi_stub: event queue overflow\n");
        abort();
    }
    ev_t *e = &s_evq[(s_ev_head + s_ev_count) % MAX_EVENTS];
    memset(e, 0, sizeof(*e));
    e->base = base;
    e->id = id;
    if (base == IP_EVENT) {
        e->ip.ip_info.ip.addr      = 0x6401A8C0u;   // 192.168.1.100
        e->ip.ip_info.netmask.addr = 0x00FFFFFFu;   // 255.255.255.0
        e->ip.ip_info.gw.addr      = 0x0101A8C0u;   // 192.168.1.1
    }
    s_ev_count++;
}

static void ev_deliver(ev_t *e)
{
    if (e->base == WIFI_EVENT && e->id == WIFI_EVENT_STA_DISCONNECTED) {
        s_sta_connected = false;
        s_attempting = false;
        memset(&s_sta_ip, 0, sizeof(s_sta_ip));
        s_disconnect_events++;
    } else if (e->base == IP_EVENT && e->id == IP_EVENT_STA_GOT_IP) {
        s_sta_connected = true;
        s_attempting = false;
        s_sta_ip = e->ip.ip_info;
        s_got_ip_events++;
    }

    void *data = (e->base == IP_EVENT) ? (void *)&e->ip : NULL;
    for (int i = 0; i < MAX_HANDLERS; i++) {
        if (!s_handlers[i].used) continue;
        if (s_handlers[i].base != e->base) continue;
        if (s_handlers[i].id != ESP_EVENT_ANY_ID && s_handlers[i].id != e->id) continue;
        s_handlers[i].fn(s_handlers[i].arg, e->base, e->id, data);
    }
}

void wifi_stub_dispatch_all(void)
{
    while (s_ev_count > 0) {
        // 拷到局部再派发：处理器里可能继续入队（如退避重连）
        ev_t e = s_evq[s_ev_head];
        s_ev_head = (s_ev_head + 1) % MAX_EVENTS;
        s_ev_count--;
        ev_deliver(&e);
    }
}

// ---------- 测试侧控制 ----------
void wifi_stub_reset(void)
{
    memset(s_evq, 0, sizeof(s_evq));
    memset(s_handlers, 0, sizeof(s_handlers));
    s_ev_head = 0;
    s_ev_count = 0;
    s_mode = WIFI_MODE_NULL;
    memset(&s_sta_cfg, 0, sizeof(s_sta_cfg));
    memset(&s_ap_cfg, 0, sizeof(s_ap_cfg));
    s_sta_connected = false;
    s_attempting = false;
    s_net_up = true;
    s_alt_disconnect_event = false;
    memset(&s_sta_ip, 0, sizeof(s_sta_ip));
    s_connect_calls = 0;
    s_disconnect_calls = 0;
    s_disconnect_events = 0;
    s_got_ip_events = 0;
    s_dhcpc_start_calls = 0;
    s_dhcpc_enabled = true;
}

void wifi_stub_set_net_up(bool up) { s_net_up = up; }

void wifi_stub_drop_link(void)
{
    if (!s_sta_connected) return;
    s_sta_connected = false;
    s_attempting = false;
    ev_enqueue(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED);
}

void wifi_stub_set_disconnect_event_while_connecting(bool enabled)
{
    s_alt_disconnect_event = enabled;
}

int  wifi_stub_pending_events(void) { return s_ev_count; }
int  wifi_stub_connect_calls(void) { return s_connect_calls; }
int  wifi_stub_disconnect_calls(void) { return s_disconnect_calls; }
int  wifi_stub_disconnect_events(void) { return s_disconnect_events; }
int  wifi_stub_got_ip_events(void) { return s_got_ip_events; }
int  wifi_stub_dhcpc_start_calls(void) { return s_dhcpc_start_calls; }
bool wifi_stub_dhcpc_enabled(void) { return s_dhcpc_enabled; }
bool wifi_stub_sta_connected(void) { return s_sta_connected; }
wifi_mode_t wifi_stub_mode(void) { return s_mode; }
bool wifi_stub_ap_enabled(void)
{
    return s_mode == WIFI_MODE_AP || s_mode == WIFI_MODE_APSTA;
}
const char *wifi_stub_sta_ssid(void) { return (const char *)s_sta_cfg.sta.ssid; }
const char *wifi_stub_ap_ssid(void)  { return (const char *)s_ap_cfg.ap.ssid; }

// ---------- WiFi 驱动接口 ----------
const char *WIFI_EVENT = "WIFI_EVENT";
const char *IP_EVENT = "IP_EVENT";

esp_err_t esp_wifi_init(const wifi_init_config_t *config) { (void)config; return ESP_OK; }
esp_err_t esp_wifi_set_storage(wifi_storage_t storage) { (void)storage; return ESP_OK; }
esp_err_t esp_wifi_set_mode(wifi_mode_t mode) { s_mode = mode; return ESP_OK; }

esp_err_t esp_wifi_set_config(wifi_interface_t interface, wifi_config_t *conf)
{
    if (!conf) return ESP_FAIL;
    if (interface == WIFI_IF_STA) s_sta_cfg = *conf;
    else if (interface == WIFI_IF_AP) s_ap_cfg = *conf;
    return ESP_OK;
}

esp_err_t esp_wifi_start(void)
{
    ev_enqueue(WIFI_EVENT, WIFI_EVENT_STA_START);
    return ESP_OK;
}

esp_err_t esp_wifi_connect(void)
{
    s_connect_calls++;
    if (s_sta_connected) return ESP_OK;   // 已连接时驱动不再发起新的连接
    s_attempting = true;
    if (s_net_up) ev_enqueue(IP_EVENT, IP_EVENT_STA_GOT_IP);
    else          ev_enqueue(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED);
    return ESP_OK;
}

esp_err_t esp_wifi_disconnect(void)
{
    s_disconnect_calls++;
    if (s_sta_connected) {
        s_sta_connected = false;
        s_attempting = false;
        ev_enqueue(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED);
    } else if (s_attempting && s_alt_disconnect_event) {
        // 另一种驱动语义：连接尝试中 disconnect 也产生事件
        s_attempting = false;
        ev_enqueue(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED);
    }
    // 未连接且没有在途连接：不产生事件（IDF v5.4.1 文档语义）
    return ESP_OK;
}

esp_err_t esp_wifi_scan_start(const wifi_scan_config_t *config, bool block)
{
    (void)config; (void)block;
    return ESP_OK;
}

esp_err_t esp_wifi_scan_get_ap_records(uint16_t *number, wifi_ap_record_t *ap_records)
{
    (void)ap_records;
    if (number) *number = 0;
    return ESP_OK;
}

// ---------- netif ----------
esp_err_t esp_netif_init(void) { return ESP_OK; }

esp_netif_t *esp_netif_create_default_wifi_sta(void) { return &s_netif_sta_obj; }
esp_netif_t *esp_netif_create_default_wifi_ap(void) { return &s_netif_ap_obj; }

esp_err_t esp_netif_dhcpc_start(esp_netif_t *netif)
{
    (void)netif;
    s_dhcpc_start_calls++;
    if (s_dhcpc_enabled) return ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED;
    s_dhcpc_enabled = true;
    return ESP_OK;
}
esp_err_t esp_netif_dhcpc_stop(esp_netif_t *netif)
{
    (void)netif;
    s_dhcpc_enabled = false;
    return ESP_OK;
}

esp_err_t esp_netif_set_ip_info(esp_netif_t *netif, const esp_netif_ip_info_t *ip_info)
{
    if (!netif || !ip_info) return ESP_FAIL;
    if (netif == &s_netif_sta_obj) s_sta_ip = *ip_info;
    return ESP_OK;
}

esp_err_t esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *ip_info)
{
    if (!netif || !ip_info) return ESP_FAIL;
    *ip_info = s_sta_ip;
    return ESP_OK;
}

uint32_t esp_ip4addr_aton(const char *cp)
{
    unsigned a, b, c, d;
    char tail;
    if (!cp) return 0xFFFFFFFFu;
    if (sscanf(cp, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4) return 0xFFFFFFFFu;
    if (a > 255 || b > 255 || c > 255 || d > 255) return 0xFFFFFFFFu;
    return (uint32_t)a | ((uint32_t)b << 8) | ((uint32_t)c << 16) | ((uint32_t)d << 24);
}

// ---------- MAC ----------
esp_err_t esp_read_mac(uint8_t *mac, esp_mac_type_t type)
{
    static const uint8_t base[6] = { 0x24, 0x6F, 0x28, 0xAB, 0xCD, 0xEF };
    if (!mac) return ESP_FAIL;
    memcpy(mac, base, sizeof(base));
    if (type == ESP_MAC_WIFI_STA) mac[5] ^= 0x01;
    return ESP_OK;
}

// ---------- 事件循环 ----------
esp_err_t esp_event_loop_create_default(void) { return ESP_OK; }

esp_err_t esp_event_handler_instance_register(esp_event_base_t event_base,
                                              int32_t event_id,
                                              esp_event_handler_t event_handler,
                                              void *event_handler_arg,
                                              void **instance)
{
    (void)instance;
    if (!event_handler) return ESP_FAIL;
    for (int i = 0; i < MAX_HANDLERS; i++) {
        if (s_handlers[i].used) continue;
        s_handlers[i].used = 1;
        s_handlers[i].base = event_base;
        s_handlers[i].id = event_id;
        s_handlers[i].fn = event_handler;
        s_handlers[i].arg = event_handler_arg;
        return ESP_OK;
    }
    return ESP_FAIL;
}
