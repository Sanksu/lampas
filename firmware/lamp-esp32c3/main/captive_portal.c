// captive_portal.c — 极简 captive portal：DNS 应答 + HTTP 探测路径 302 + DHCP Option 114
//
// 只用 IDF 自带的 httpd / lwip / esp_netif，不引入第三方组件。
// DNS 只应答 A 查询并把域名一律指向热点 IP，让手机/电脑的联网探测落到本机 HTTP 服务；
// 报文构造在 dns_answer.c（纯函数，主机可测）。DNS 只在热点开启期间运行。
#include "captive_portal.h"
#include "dns_answer.h"
#include "wifi_mgr.h"

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const char *TAG = "portal";

#define DNS_PORT             53
#define DNS_BUF_SIZE         512   // DNS over UDP 的常规上限；查询+16 必须放得下
#define DNS_RECV_TIMEOUT_MS  200   // 收包超时：任务的停止标志靠它被周期性检查
#define DNS_STOP_TIMEOUT_MS  1000  // 等任务退出的上限
#define DNS_TASK_STACK       4096
#define AP_IFKEY             "WIFI_AP_DEF"

// 热点 IP：AP 启动时从 netif 读取。HTTP 重定向与 DNS 应答共用。
static char s_ap_ip[16];
static uint8_t s_ap_ip_bytes[4];

// DNS 任务：socket 由任务独占（退出时由任务自己关闭），句柄 s_dns_task 由 s_lock 保护
static TaskHandle_t s_dns_task;
static SemaphoreHandle_t s_dns_done;   // 任务退出时给出
static SemaphoreHandle_t s_lock;       // 串行化 启停 + s_active/s_dns_task
static volatile bool s_dns_run;
static bool s_active;                  // 已为「本次热点开启」做过初始化（防重复启动）

// ---------- HTTP：各系统的联网探测路径 ----------
// 最后一条带 * 通配，要求 httpd_config_t.uri_match_fn = httpd_uri_match_wildcard。
// 不注册「拦截全部未知路径」的通配规则：普通接口照常 404，避免掩盖路径写错。
static const char *const k_probe_paths[] = {
    "/hotspot-detect.html",        // iOS / macOS
    "/library/test/success.html",  // iOS / macOS 旧版
    "/generate_204",               // Android
    "/generate204",                // Android 部分机型
    "/gen_204",                    // Android 部分 App
    "/connecttest.txt",            // Windows 10/11
    "/ncsi.txt",                   // Windows NCSI
    "/wpad.dat",                   // 代理自动发现
    "/success.txt",                // Firefox
    "/redirect",                   // 部分系统
    "/browsernetworktime/*",       // Windows 网络时间探测
};

static esp_err_t probe_redirect(httpd_req_t *req)
{
    if (!wifi_mgr_ap_enabled()) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
    }
    char ap_ip[sizeof(s_ap_ip)];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strncpy(ap_ip, s_ap_ip, sizeof(ap_ip) - 1);
    ap_ip[sizeof(ap_ip) - 1] = '\0';
    xSemaphoreGive(s_lock);
    if (ap_ip[0] == 0) {
        // 只有热点开着客户端才连得上，走到这里说明 AP 启动时没读到 IP
        ESP_LOGE(TAG, "AP IP unknown, cannot redirect");
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no AP IP");
    }
    char loc[32];
    snprintf(loc, sizeof(loc), "http://%s/", ap_ip);
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", loc);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");   // 别让系统缓存 302，配完网还弹配网页
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, NULL, 0);
}

static void register_probe_handlers(httpd_handle_t server)
{
    for (size_t i = 0; i < sizeof(k_probe_paths) / sizeof(k_probe_paths[0]); i++) {
        httpd_uri_t uri = { .uri = k_probe_paths[i], .method = HTTP_GET, .handler = probe_redirect };
        esp_err_t e = httpd_register_uri_handler(server, &uri);
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", k_probe_paths[i], esp_err_to_name(e));
        }
    }
}

// ---------- DHCP Option 114：告诉客户端配网页地址 ----------
static void apply_dhcp_uri(void)
{
    // 静态存储：esp_netif_dhcps_option 对 ESP_NETIF_CAPTIVEPORTAL_URI 只保存指针，
    // 必须保证在 DHCP 服务器整个生命周期内有效（见 components/esp_netif/include/esp_netif.h）。
    static char uri[32];
    snprintf(uri, sizeof(uri), "http://%s/", s_ap_ip);

    esp_netif_t *ap = esp_netif_get_handle_from_ifkey(AP_IFKEY);
    if (!ap) {
        ESP_LOGE(TAG, "AP netif not found");
        return;
    }

    // DHCP 服务器运行时不允许改选项：先停、设置、再启动
    esp_err_t e = esp_netif_dhcps_stop(ap);
    if (e != ESP_OK && e != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGW(TAG, "dhcps stop failed: %s", esp_err_to_name(e));
    }
    e = esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI,
                               uri, strlen(uri));
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "set DHCP option 114 failed: %s", esp_err_to_name(e));
    }
    e = esp_netif_dhcps_start(ap);
    if (e != ESP_OK && e != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
        ESP_LOGW(TAG, "dhcps start failed: %s", esp_err_to_name(e));
    }
}

// ---------- DNS 应答 ----------
static bool read_ap_ip(void)
{
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey(AP_IFKEY);
    if (!ap) {
        ESP_LOGE(TAG, "AP netif not found");
        return false;
    }
    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(ap, &ip) != ESP_OK || ip.ip.addr == 0) {
        ESP_LOGE(TAG, "get AP IP failed");
        return false;
    }
    snprintf(s_ap_ip, sizeof(s_ap_ip), IPSTR, IP2STR(&ip.ip));
    memcpy(s_ap_ip_bytes, &ip.ip.addr, sizeof(s_ap_ip_bytes));   // ip4_addr.addr 本身就是网络字节序
    return true;
}

static void dns_task(void *arg)
{
    int sock = (int)(intptr_t)arg;
    uint8_t query[DNS_BUF_SIZE];
    uint8_t answer[DNS_BUF_SIZE];

    for (;;) {
        if (!s_dns_run) break;
        struct sockaddr_in from;
        socklen_t fromlen = sizeof(from);
        int n = recvfrom(sock, query, sizeof(query), 0, (struct sockaddr *)&from, &fromlen);
        if (n < 0) {
            if (!s_dns_run) break;
            // 超时是正常现象（靠它检查停止标志），其余错误也只到 DEBUG，避免手机一连上就刷屏
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                ESP_LOGD(TAG, "recvfrom: errno %d", errno);
            }
            continue;
        }
        size_t rlen = dns_build_a_answer(query, (size_t)n, s_ap_ip_bytes, answer, sizeof(answer));
        if (rlen == 0) continue;   // 非 A 查询 / 本身是应答 / 超长：丢弃
        if (sendto(sock, answer, rlen, 0, (struct sockaddr *)&from, fromlen) < 0) {
            ESP_LOGD(TAG, "sendto: errno %d", errno);
        }
    }

    close(sock);
    xSemaphoreGive(s_dns_done);
    vTaskDelete(NULL);
}

// 以下两个函数都要求已持有 s_lock。
static bool dns_task_start(void)
{
    if (s_dns_task) {
        // 只会在上次 stop 等到超时后出现：任务可能只是退出得晚，先收一下迟到的退出信号
        if (xSemaphoreTake(s_dns_done, 0) != pdTRUE) {
            // 仍在运行：拒绝再建一个任务，避免两个任务抢 53 端口
            ESP_LOGE(TAG, "previous dns task still running, refuse to start");
            return false;
        }
        s_dns_task = NULL;   // 已确认退出，旧句柄作废
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "dns socket failed: errno %d", errno);
        return false;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(DNS_PORT);
    // 仅绑定热点 IP，避免 APSTA 模式下劫持 STA 局域网侧的 UDP 53 查询
    memcpy(&addr.sin_addr.s_addr, s_ap_ip_bytes, sizeof(s_ap_ip_bytes));
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "dns bind udp/%d failed: errno %d", DNS_PORT, errno);
        close(sock);
        return false;
    }

    // UDP 不能 shutdown，跨任务 close 又会引入 fd 复用风险：用收包超时让任务定期检查停止标志。
    struct timeval tv = { .tv_sec = 0, .tv_usec = DNS_RECV_TIMEOUT_MS * 1000 };
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        ESP_LOGE(TAG, "dns setsockopt SO_RCVTIMEO failed: errno %d", errno);
        close(sock);
        return false;
    }

    xSemaphoreTake(s_dns_done, 0);   // 清掉上一次可能残留的退出信号
    s_dns_run = true;
    if (xTaskCreate(dns_task, "dns_srv", DNS_TASK_STACK, (void *)(intptr_t)sock, 4, &s_dns_task) != pdPASS) {
        ESP_LOGE(TAG, "create dns task failed");
        s_dns_run = false;
        s_dns_task = NULL;
        close(sock);
        return false;
    }
    ESP_LOGD(TAG, "DNS responder started");
    return true;
}

static void dns_task_stop(void)
{
    if (!s_dns_task) return;
    s_dns_run = false;

    // 任务在 200ms 内从 recvfrom 超时返回，自行关闭 socket 后才给出信号：
    // 等到信号就说明 socket 已关闭、任务已退出，此时才允许下一次启动。
    if (xSemaphoreTake(s_dns_done, pdMS_TO_TICKS(DNS_STOP_TIMEOUT_MS)) != pdTRUE) {
        // 保留句柄：宁可 DNS 不工作，也不让两个任务抢 53 端口 / 泄漏 socket
        ESP_LOGE(TAG, "dns task did not exit in %d ms", DNS_STOP_TIMEOUT_MS);
        return;
    }
    s_dns_task = NULL;
    ESP_LOGD(TAG, "DNS responder stopped");
}

// 热点开/关：两个函数都要求已持有 s_lock。
static void ap_start(void)
{
    if (s_active) return;            // 事件与 init 的补启动可能撞车，只做一次
    if (!read_ap_ip()) return;       // 拿不到热点 IP 就不启动（应答也没有意义）
    apply_dhcp_uri();
    if (!dns_task_start()) return;
    s_active = true;
}

static void ap_stop(void)
{
    if (!s_active) return;
    dns_task_stop();
    s_ap_ip[0] = '\0';
    memset(s_ap_ip_bytes, 0, sizeof(s_ap_ip_bytes));
    s_active = false;
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base != WIFI_EVENT) return;
    if (id != WIFI_EVENT_AP_START && id != WIFI_EVENT_AP_STOP) return;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (id == WIFI_EVENT_AP_START) ap_start();
    else ap_stop();
    xSemaphoreGive(s_lock);
}

// ---------- 初始化 ----------
void captive_portal_init(httpd_handle_t server)
{
    if (!server) {
        ESP_LOGE(TAG, "no http server, captive portal disabled");
        return;
    }
    s_lock = xSemaphoreCreateMutex();
    s_dns_done = xSemaphoreCreateBinary();
    if (!s_lock || !s_dns_done) {
        ESP_LOGE(TAG, "create semaphore failed, captive portal disabled");
        return;
    }

    register_probe_handlers(server);
    esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_AP_START, wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_AP_STOP, wifi_event_handler, NULL, NULL);

    // http_server_start() 在 wifi_mgr_init() 之后调用，热点的 AP_START 事件可能已经派发过，
    // 补一次启动（若事件随后才到，ap_start 的 s_active 判断会挡住重复初始化）。
    if (wifi_mgr_ap_enabled()) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        ap_start();
        xSemaphoreGive(s_lock);
    }
}
