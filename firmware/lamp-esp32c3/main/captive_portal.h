// captive_portal.h — 连上热点后自动弹出配网页（极简自研，不引入第三方组件）
#pragma once

#include "esp_http_server.h"

// 在 HTTP 服务器注册完全部接口之后调用：
//   1) 注册各系统联网探测路径 → 302 到 http://<热点IP>/
//   2) 注册 WIFI_EVENT_AP_START/AP_STOP，在热点开启期间跑 DNS 应答（UDP 53，A 查询全部指向热点 IP）
//   3) 在热点 DHCP 服务器上声明配网页地址（DHCP Option 114）
// 无返回值：失败只打日志，不影响已有接口。
void captive_portal_init(httpd_handle_t server);
