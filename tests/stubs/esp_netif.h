// tests/stubs/esp_netif.h — 桩：netif 创建、DHCP、IP 信息、IP 事件
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_event.h"

typedef struct esp_netif_s esp_netif_t;

typedef struct {
    uint32_t addr;
} esp_ip4_addr_t;

typedef struct {
    esp_ip4_addr_t ip;
    esp_ip4_addr_t netmask;
    esp_ip4_addr_t gw;
} esp_netif_ip_info_t;

typedef struct {
    esp_netif_ip_info_t ip_info;
    bool ip_changed;
} ip_event_got_ip_t;

extern const char *IP_EVENT;

enum {
    IP_EVENT_STA_GOT_IP = 0,
    IP_EVENT_STA_LOST_IP,
};

#define IPSTR "%u.%u.%u.%u"
#define IP2STR(ipaddr)                                                  \
    (unsigned)((ipaddr)->addr & 0xffu),                                 \
    (unsigned)(((ipaddr)->addr >> 8) & 0xffu),                          \
    (unsigned)(((ipaddr)->addr >> 16) & 0xffu),                         \
    (unsigned)(((ipaddr)->addr >> 24) & 0xffu)

esp_err_t esp_netif_init(void);
esp_netif_t *esp_netif_create_default_wifi_sta(void);
esp_netif_t *esp_netif_create_default_wifi_ap(void);
esp_err_t esp_netif_dhcpc_start(esp_netif_t *netif);
esp_err_t esp_netif_dhcpc_stop(esp_netif_t *netif);
esp_err_t esp_netif_set_ip_info(esp_netif_t *netif, const esp_netif_ip_info_t *ip_info);
esp_err_t esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *ip_info);
uint32_t  esp_ip4addr_aton(const char *cp);
