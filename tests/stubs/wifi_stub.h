// tests/stubs/wifi_stub.h — WiFi 桩的测试侧控制接口
// 事件都是异步入队，测试用 wifi_stub_dispatch_all() 显式派发。
#pragma once
#include <stdbool.h>
#include "esp_wifi.h"

void wifi_stub_reset(void);

// 路由器是否可达：true 时 esp_wifi_connect() 成功并产生 GOT_IP，false 时产生 DISCONNECTED
void wifi_stub_set_net_up(bool up);

// 模拟真实掉线：只有已连接时才产生 WIFI_EVENT_STA_DISCONNECTED（与驱动文档一致）
void wifi_stub_drop_link(void);

// 驱动语义开关：连接尝试中调用 esp_wifi_disconnect() 是否也产生 DISCONNECTED。
// IDF v5.4.1 文档语义为 false（只在已连接时产生），测试两种都跑。
void wifi_stub_set_disconnect_event_while_connecting(bool enabled);

void wifi_stub_dispatch_all(void);
int  wifi_stub_pending_events(void);

int  wifi_stub_connect_calls(void);
int  wifi_stub_disconnect_calls(void);
int  wifi_stub_disconnect_events(void);   // 已派发的 DISCONNECTED 事件数
int  wifi_stub_got_ip_events(void);       // 已派发的 GOT_IP 事件数
int  wifi_stub_dhcpc_start_calls(void);
bool wifi_stub_dhcpc_enabled(void);
bool wifi_stub_sta_connected(void);       // 驱动视角的连接状态
wifi_mode_t wifi_stub_mode(void);
bool wifi_stub_ap_enabled(void);          // 当前 mode 是否包含 AP
const char *wifi_stub_sta_ssid(void);
const char *wifi_stub_ap_ssid(void);
