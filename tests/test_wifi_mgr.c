// tests/test_wifi_mgr.c — wifi_mgr 断线/重连/热点开关的主机回归测试
//
// 重要：ESP-IDF 的 WiFi 驱动是闭源的。tests/stubs/ 下的 WiFi、事件、定时器、
// netif、NVS 桩只是按 IDF v5.4.1 docs/en/api-guides/wifi.rst:258-262 建立的模型，
// 不是驱动本身。这里验证的是 wifi_mgr.c 的状态机逻辑，不能替代真机验证。
//
// wifi_mgr.c 的文件级静态状态不会随 wifi_mgr_init() 重置，因此一个进程只跑一个
// 场景：用法 `test_wifi_mgr <s1|...|s19>`，由 run_tests.py 逐个运行。
//
// 场景：
//   S1  首次配网成功 → 热点自动关闭 → 路由器重启后一直连不上 → 重连并在 8 次失败后重开热点
//   S2  首次配网密码错误 → 持续重试（不是只试一次）→ 网络恢复后连上
//   S3  已连接时重新保存配置（主动断开）→ 8 次真实掉线都能恢复，失败计数不累积
//   S4  一直连不上时清除配网 → 重新配网 → 真实掉线后仍能重连
//   S5  连接过程中又保存一次配置；disconnect 在连接中是否产生事件两种语义各跑一遍
//   S6  已连接时清除配网 → 不重连、热点开启、回到未配网
//   S7  重连退避依次为 1、2、4、8、16、30、30 秒
//   S8  连上后 1.5 秒内掉线 → 热点保持开启；重新连上后过 1.5 秒 → 热点关闭
//   S9  已连接时清除配网 → 重新保存配置并连上 → 真实掉线，行为与直接配网一致
//   S10 热点名校验：32 字节通过；33 字节 / 中文 / 0x7F 拒绝；空串恢复默认
//   S11 NVS 里存着不合法的旧热点名 → 初始化回退默认名
//   S12 NVS 里存着合法的旧热点名 → 初始化原样保留
//   S13 离线关闭、未配网、正常上电 → 热点开启，不启动临时定时器
//   S14 离线开启、未配网、正常上电 → 热点关闭
//   S15 离线开启、未配网、按住上电 → 临时热点；5 分钟后关闭
//   S16 临时热点期间关闭离线使用 → 取消定时，热点保持常开
//   S17 临时热点期间配网成功 → 1.5s 后关热点；掉线 8 次重开热点不受离线影响
//   S18 已配网、离线开启 → 上电行为与离线关闭一致
//   S19 已配网、离线开启、清除配网 → 清除后热点关闭
//
// 编译运行见 tests/run_tests.py。
#include <stdio.h>
#include <string.h>

#include "wifi_mgr.h"
#include "wifi_stub.h"
#include "esp_timer.h"
#include "nvs.h"

static int g_fail = 0;
static int g_pass = 0;

#define CHECK(cond, fmt, ...) do {                                  \
    if (cond) { g_pass++; printf("PASS  " fmt "\n", ##__VA_ARGS__); } \
    else      { g_fail++; printf("FAIL  " fmt "  (%s:%d)\n", ##__VA_ARGS__, __FILE__, __LINE__); } \
} while (0)

// 每个场景进程只调用一次；wifi_mgr 的静态状态不重置，不能重复 init。
static void boot(void)
{
    wifi_stub_reset();
    nvs_stub_reset();
    stub_time_reset();
    stub_timer_set_pump(wifi_stub_dispatch_all);   // 定时器回调返回后先派发积压事件
    wifi_mgr_set_boot_key_held(false);
    wifi_mgr_init();
    wifi_stub_dispatch_all();                       // WIFI_EVENT_STA_START
}

static void save_cfg(const char *ssid, const char *pass)
{
    wifi_cfg_t c;
    memset(&c, 0, sizeof(c));
    strncpy(c.sta_ssid, ssid, sizeof(c.sta_ssid) - 1);
    strncpy(c.sta_pass, pass, sizeof(c.sta_pass) - 1);
    CHECK(wifi_mgr_set_cfg(&c) == true, "保存配置 %s 成功", ssid);
}

// 同上，但初始化前先往 NVS 塞一个旧热点名（模拟旧固件留下的值）
static void boot_with_apname(const char *name)
{
    wifi_stub_reset();
    nvs_stub_reset();
    stub_time_reset();
    nvs_handle_t h;
    if (nvs_open("netcfg", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, "apname", name);
        nvs_commit(h);
        nvs_close(h);
    }
    stub_timer_set_pump(wifi_stub_dispatch_all);
    wifi_mgr_set_boot_key_held(false);
    wifi_mgr_init();
    wifi_stub_dispatch_all();
}

// 初始化前写设置：离线开关 + 可选的已配网 SSID（模拟 NVS 里已有的旧配置）
static void preload_cfg(bool offline, const char *ssid)
{
    nvs_handle_t h;
    if (nvs_open("netcfg", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "offline", offline ? 1 : 0);
    if (ssid) {
        nvs_set_str(h, "ssid", ssid);
        nvs_set_str(h, "pass", "secret123");
    }
    nvs_commit(h);
    nvs_close(h);
}

// 上电：offline=离线使用设置，ssid!=NULL 表示已配网；key_held=上电时旋钮按住
static void boot_ex(bool offline, bool key_held, const char *ssid)
{
    wifi_stub_reset();
    nvs_stub_reset();
    stub_time_reset();
    preload_cfg(offline, ssid);
    stub_timer_set_pump(wifi_stub_dispatch_all);
    wifi_mgr_set_boot_key_held(key_held);
    wifi_mgr_init();
    wifi_stub_dispatch_all();                       // WIFI_EVENT_STA_START / GOT_IP
}

// 直接读 NVS 里的 apname（没有则返回 false）：用来确认被拒绝的名字没落盘
static bool nvs_apname(char *out, size_t cap)
{
    nvs_handle_t h;
    if (nvs_open("netcfg", NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = cap;
    bool ok = nvs_get_str(h, "apname", out, &len) == ESP_OK;
    nvs_close(h);
    return ok;
}

static bool run_timer(void)
{
    return stub_timer_run_next() != 0;
}

// S1：首次配网成功 → 热点自动关闭；路由器重启（真实掉线）后一直连不上
static void scenario_s1(void)
{
    printf("--- S1 配网成功 → 热点关闭 → 掉线后一直连不上 ---\n");
    boot();
    CHECK(wifi_mgr_unprovisioned() == true, "S1 初始为未配网");
    CHECK(wifi_stub_mode() == WIFI_MODE_APSTA,
          "S1 初始化后 mode=APSTA（实际 %d）", (int)wifi_stub_mode());

    save_cfg("home", "secret123");
    wifi_stub_dispatch_all();                       // GOT_IP
    CHECK(wifi_stub_sta_connected() == true, "S1 配网后驱动已连接");
    CHECK(wifi_mgr_sta_connected() == true, "S1 wifi_mgr 报告已连接");
    char ip[16];
    wifi_mgr_get_sta_ip(ip, (int)sizeof(ip));
    CHECK(strcmp(ip, "192.168.1.100") == 0, "S1 STA IP=192.168.1.100（实际 '%s'）", ip);
    CHECK(wifi_stub_ap_enabled() == true, "S1 连上后 1.5s 内 AP 仍开");
    CHECK(run_timer() == true, "S1 关 AP 定时器存在");
    CHECK(wifi_stub_ap_enabled() == false, "S1 连上 1.5s 后 AP 自动关闭");
    CHECK(wifi_stub_mode() == WIFI_MODE_STA,
          "S1 关 AP 后 mode=WIFI_MODE_STA（实际 %d）", (int)wifi_stub_mode());

    wifi_stub_set_net_up(false);                    // 路由器重启后一直连不上
    wifi_stub_drop_link();
    wifi_stub_dispatch_all();
    CHECK(wifi_stub_disconnect_events() == 1,
          "S1 真实掉线派发 1 个 DISCONNECTED（实际 %d）", wifi_stub_disconnect_events());
    CHECK(wifi_stub_connect_calls() == 1,
          "S1 掉线瞬间还没发起重连（实际 %d 次 connect）", wifi_stub_connect_calls());

    for (int i = 0; i < 6; i++) {
        CHECK(run_timer() == true, "S1 第 %d 个重连定时器存在", i + 1);
    }
    CHECK(wifi_stub_connect_calls() == 7,
          "S1 连续失败 7 次共 connect 7 次（实际 %d）", wifi_stub_connect_calls());
    CHECK(wifi_stub_ap_enabled() == false, "S1 连续失败 7 次时 AP 仍关闭（阈值 8）");

    CHECK(run_timer() == true, "S1 第 8 次重连定时器存在");
    CHECK(wifi_stub_connect_calls() == 8,
          "S1 第 8 次 connect 已发起（实际 %d）", wifi_stub_connect_calls());
    CHECK(wifi_stub_ap_enabled() == false, "S1 第 8 次失败后 500ms 内 AP 仍关闭");
    CHECK(run_timer() == true, "S1 重开 AP 定时器存在");
    CHECK(wifi_stub_ap_enabled() == true, "S1 连续失败 8 次后 AP 重新开启");
    CHECK(wifi_stub_mode() == WIFI_MODE_APSTA,
          "S1 重开 AP 后 mode=APSTA（实际 %d）", (int)wifi_stub_mode());
    CHECK(wifi_stub_connect_calls() == 8,
          "S1 重开 AP 不再额外 connect（实际 %d）", wifi_stub_connect_calls());
    CHECK(wifi_stub_disconnect_events() == 8,
          "S1 共派发 8 个 DISCONNECTED（实际 %d）", wifi_stub_disconnect_events());
}

// S2：首次配网密码错误 → 持续重试；之后网络恢复能连上
static void scenario_s2(void)
{
    printf("--- S2 密码错误持续重试 → 恢复后连上 ---\n");
    boot();
    wifi_stub_set_net_up(false);
    save_cfg("home", "wrongpass");
    wifi_stub_dispatch_all();
    CHECK(wifi_stub_disconnect_events() == 1,
          "S2 首次连接失败派发 1 个 DISCONNECTED（实际 %d）", wifi_stub_disconnect_events());
    CHECK(wifi_stub_connect_calls() == 1,
          "S2 首次只连接 1 次（实际 %d）", wifi_stub_connect_calls());

    for (int i = 0; i < 4; i++) {
        CHECK(run_timer() == true, "S2 第 %d 个重连定时器存在", i + 1);
    }
    CHECK(wifi_stub_connect_calls() == 5,
          "S2 密码错误时持续重试到 5 次连接（实际 %d，不是只试一次）", wifi_stub_connect_calls());
    CHECK(wifi_stub_disconnect_events() == 5,
          "S2 累计派发 5 个 DISCONNECTED（实际 %d）", wifi_stub_disconnect_events());
    CHECK(wifi_stub_ap_enabled() == true, "S2 从未连上，AP 保持开启");

    wifi_stub_set_net_up(true);
    CHECK(run_timer() == true, "S2 网络恢复后的第 5 个重连定时器存在");
    CHECK(wifi_stub_connect_calls() == 6,
          "S2 网络恢复后第 6 次连接成功（实际 %d）", wifi_stub_connect_calls());
    CHECK(wifi_mgr_sta_connected() == true, "S2 网络恢复后 STA 连上");
    CHECK(run_timer() == true, "S2 连上后的关 AP 定时器存在");
    CHECK(wifi_stub_ap_enabled() == false, "S2 连上 1.5s 后 AP 关闭");

    int64_t t0 = esp_timer_get_time();
    wifi_stub_drop_link();
    wifi_stub_dispatch_all();
    CHECK(wifi_mgr_sta_connected() == false, "S2 恢复后再掉线，wifi_mgr 报告未连接");
    CHECK(run_timer() == true, "S2 掉线后的重连定时器存在");
    int64_t t1 = esp_timer_get_time();
    CHECK(wifi_stub_connect_calls() == 7,
          "S2 掉线后重新 connect（实际 %d）", wifi_stub_connect_calls());
    CHECK((t1 - t0) == 1000000,
          "S2 连上后再掉线，退避从 1s 重新计（实际 %ld us）", (long)(t1 - t0));
    wifi_stub_dispatch_all();
    CHECK(wifi_mgr_sta_connected() == true, "S2 第二次掉线后重新连上");
}

// S3：已连接时重新保存配置（主动断开），随后多次真实掉线
static void scenario_s3(void)
{
    printf("--- S3 已连接时重新保存配置 → 随后真实掉线 ---\n");
    boot();
    save_cfg("home", "secret123");
    wifi_stub_dispatch_all();
    CHECK(wifi_mgr_sta_connected() == true, "S3 初始已连接");
    CHECK(run_timer() == true, "S3 初始关 AP 定时器存在");
    CHECK(wifi_stub_ap_enabled() == false, "S3 初始连接后 AP 已关闭");

    save_cfg("home", "secret123");                  // 已连接时重新保存
    CHECK(wifi_stub_disconnect_calls() == 2,
          "S3 保存配置共调用 disconnect 2 次（实际 %d）", wifi_stub_disconnect_calls());
    CHECK(wifi_stub_pending_events() == 2,
          "S3 主动断开 + GOT_IP 共 2 个事件待派发（实际 %d）", wifi_stub_pending_events());
    wifi_stub_dispatch_all();
    CHECK(wifi_stub_disconnect_events() == 1,
          "S3 主动断开只派发 1 个 DISCONNECTED（实际 %d）", wifi_stub_disconnect_events());
    CHECK(wifi_mgr_sta_connected() == true, "S3 重新保存后仍连上");
    CHECK(wifi_stub_ap_enabled() == true, "S3 保存配置时 AP 重新开启");

    // 主动断开事件排的重连定时器、GOT_IP 排的关 AP 定时器都走完
    CHECK(run_timer() == true, "S3 主动断开排的重连定时器存在");
    CHECK(run_timer() == true, "S3 保存配置后的关 AP 定时器存在");
    CHECK(wifi_stub_ap_enabled() == false, "S3 重新连上 1.5s 后 AP 再次关闭");

    // 8 次真实掉线 + 每次成功恢复：失败计数每次清零，AP 不应被重开
    int base_connect = wifi_stub_connect_calls();
    for (int i = 1; i <= 8; i++) {
        wifi_stub_drop_link();
        wifi_stub_dispatch_all();
        CHECK(wifi_mgr_sta_connected() == false, "S3 第 %d 次真实掉线后未连接", i);
        CHECK(run_timer() == true, "S3 第 %d 次掉线后的重连定时器存在", i);
        CHECK(wifi_mgr_sta_connected() == true, "S3 第 %d 次掉线后重连成功", i);
        CHECK(wifi_stub_ap_enabled() == false,
              "S3 第 %d 次恢复后 AP 仍关闭（失败计数已清零）", i);
    }
    CHECK(wifi_stub_connect_calls() == base_connect + 8,
          "S3 8 次掉线共重连 8 次（实际 %d）", wifi_stub_connect_calls() - base_connect);
}

// S4：一直连不上时清除配网，再重新配网，随后真实掉线
static void scenario_s4(void)
{
    printf("--- S4 一直连不上 → 清除配网 → 重新配网 → 真实掉线 ---\n");
    boot();
    wifi_stub_set_net_up(false);
    save_cfg("home", "secret123");
    wifi_stub_dispatch_all();
    CHECK(run_timer() == true, "S4 第 1 个重连定时器存在");
    CHECK(run_timer() == true, "S4 第 2 个重连定时器存在");
    CHECK(wifi_stub_connect_calls() == 3,
          "S4 一直连不上时已重试到 3 次连接（实际 %d）", wifi_stub_connect_calls());
    CHECK(wifi_mgr_sta_connected() == false, "S4 一直连不上");

    CHECK(wifi_mgr_clear_cfg() == true, "S4 清除配网成功");
    CHECK(wifi_mgr_unprovisioned() == true, "S4 清除后回到未配网");
    CHECK(wifi_mgr_sta_connected() == false, "S4 清除后未连接");
    CHECK(wifi_stub_sta_ssid()[0] == 0,
          "S4 清除后驱动内 STA SSID 为空（实际 '%s'）", wifi_stub_sta_ssid());
    CHECK(wifi_stub_connect_calls() == 3,
          "S4 清除后不再发起连接（实际 %d）", wifi_stub_connect_calls());
    CHECK(run_timer() == false, "S4 清除后没有待执行的重连定时器");

    // 重新配网；此时网络仍不可达。首个失败事件会撞上主动断开标志，
    // 但重连退避必须照常安排（否则设备停在这里不再重试）。
    save_cfg("home", "secret123");
    wifi_stub_dispatch_all();
    CHECK(wifi_stub_connect_calls() == 4,
          "S4 重新配网发起第 4 次连接（实际 %d）", wifi_stub_connect_calls());
    CHECK(run_timer() == true,
          "S4 重新配网后第一次失败仍安排重连（主动断开标志不能 break 掉重连）");
    CHECK(wifi_stub_connect_calls() == 5,
          "S4 重新配网后已重试 1 次（实际 %d）", wifi_stub_connect_calls());
    CHECK(run_timer() == true, "S4 重新配网后第 2 个重连定时器存在");
    CHECK(wifi_stub_connect_calls() == 6,
          "S4 重新配网后已重试 2 次（实际 %d）", wifi_stub_connect_calls());

    wifi_stub_set_net_up(true);
    CHECK(run_timer() == true, "S4 网络恢复后的重连定时器存在");
    CHECK(wifi_stub_connect_calls() == 7,
          "S4 网络恢复后第 7 次连接成功（实际 %d）", wifi_stub_connect_calls());
    CHECK(wifi_mgr_sta_connected() == true, "S4 重新配网后连上");

    wifi_stub_drop_link();
    wifi_stub_dispatch_all();
    CHECK(wifi_mgr_sta_connected() == false, "S4 真实掉线后未连接");
    CHECK(run_timer() == true, "S4 真实掉线后的重连定时器存在");
    CHECK(wifi_mgr_sta_connected() == true, "S4 真实掉线后重新连上");
    CHECK(wifi_stub_connect_calls() == 8,
          "S4 真实掉线后第 8 次连接成功（实际 %d）", wifi_stub_connect_calls());
    CHECK(wifi_stub_disconnect_events() == 7,
          "S4 共派发 7 个 DISCONNECTED（实际 %d）", wifi_stub_disconnect_events());
}

// S5：连接过程中又保存了一次配置
// alt=false：按 IDF v5.4.1 文档，连接中 disconnect 不产生事件
// alt=true ：另一种驱动语义，连接中 disconnect 也产生事件
static void scenario_s5(bool alt)
{
    printf("--- S5 连接中又保存配置（disconnect 在连接中%s产生事件）---\n",
           alt ? "会" : "不会");
    boot();
    wifi_stub_set_disconnect_event_while_connecting(alt);
    wifi_stub_set_net_up(false);

    save_cfg("home", "secret123");
    CHECK(wifi_stub_pending_events() == 1,
          "S5 首次连接失败事件已入队未派发（实际 %d）", wifi_stub_pending_events());
    CHECK(wifi_stub_connect_calls() == 1,
          "S5 首次连接 1 次（实际 %d）", wifi_stub_connect_calls());

    save_cfg("home", "secret123");                  // 连接过程中再保存
    CHECK(wifi_stub_connect_calls() == 2,
          "S5 保存配置后再发 1 次连接（实际 %d）", wifi_stub_connect_calls());
    CHECK(wifi_stub_disconnect_calls() == 2,
          "S5 保存配置共调用 disconnect 2 次（实际 %d）", wifi_stub_disconnect_calls());

    int expect_pending = alt ? 3 : 2;
    CHECK(wifi_stub_pending_events() == expect_pending,
          "S5 连接中保存后积压 %d 个事件（实际 %d）",
          expect_pending, wifi_stub_pending_events());
    wifi_stub_dispatch_all();
    CHECK(wifi_stub_pending_events() == 0, "S5 事件已全部派发");
    CHECK(wifi_stub_disconnect_events() == expect_pending,
          "S5 共派发 %d 个 DISCONNECTED（实际 %d）",
          expect_pending, wifi_stub_disconnect_events());
    CHECK(wifi_mgr_sta_connected() == false, "S5 一直连不上");

    int base = wifi_stub_connect_calls();
    CHECK(run_timer() == true, "S5 第 1 个重连定时器存在");
    CHECK(wifi_stub_connect_calls() == base + 1,
          "S5 第 1 次重连已发起（实际 %d）", wifi_stub_connect_calls() - base);
    CHECK(run_timer() == true, "S5 第 2 个重连定时器存在");
    CHECK(wifi_stub_connect_calls() == base + 2,
          "S5 第 2 次重连已发起（实际 %d）", wifi_stub_connect_calls() - base);

    wifi_stub_set_net_up(true);
    CHECK(run_timer() == true, "S5 网络恢复后的重连定时器存在");
    CHECK(wifi_mgr_sta_connected() == true, "S5 网络恢复后连上");

    wifi_stub_drop_link();
    wifi_stub_dispatch_all();
    CHECK(wifi_mgr_sta_connected() == false, "S5 真实掉线后未连接");
    CHECK(run_timer() == true, "S5 真实掉线后的重连定时器存在");
    CHECK(wifi_mgr_sta_connected() == true,
          "S5 真实掉线后重新连上（主动断开标志没有残留）");
}

// S6：已连接时清除配网
static void scenario_s6(void)
{
    printf("--- S6 已连接时清除配网 ---\n");
    boot();
    save_cfg("home", "secret123");
    wifi_stub_dispatch_all();
    CHECK(wifi_mgr_sta_connected() == true, "S6 初始已连接");
    CHECK(run_timer() == true, "S6 初始关 AP 定时器存在");
    CHECK(wifi_stub_ap_enabled() == false, "S6 初始连接后 AP 已关闭");

    CHECK(wifi_mgr_clear_cfg() == true, "S6 已连接时清除配网成功");
    CHECK(wifi_stub_pending_events() == 1,
          "S6 清除配网产生 1 个断开事件待派发（实际 %d）", wifi_stub_pending_events());
    CHECK(wifi_stub_mode() == WIFI_MODE_APSTA,
          "S6 清除配网立即重开 AP（实际 mode=%d）", (int)wifi_stub_mode());

    wifi_stub_dispatch_all();
    CHECK(wifi_stub_disconnect_events() == 1,
          "S6 派发 1 个 DISCONNECTED（实际 %d）", wifi_stub_disconnect_events());
    CHECK(wifi_mgr_sta_connected() == false, "S6 清除后 wifi_mgr 未连接");
    CHECK(wifi_mgr_unprovisioned() == true, "S6 回到未配网状态");
    CHECK(wifi_stub_ap_enabled() == true, "S6 AP 已开启");
    CHECK(wifi_stub_connect_calls() == 1,
          "S6 清除后不再重连（实际 %d 次 connect）", wifi_stub_connect_calls());
    CHECK(run_timer() == false, "S6 清除后没有待执行的重连定时器");

    wifi_cfg_t c;
    wifi_mgr_get_cfg(&c);
    CHECK(c.sta_ssid[0] == 0, "S6 NVS 中 STA SSID 已清空（实际 '%s'）", c.sta_ssid);
    CHECK(strcmp(wifi_mgr_ap_ssid(), "Lampas-CDEF") == 0,
          "S6 保留默认 AP 名（实际 '%s'）", wifi_mgr_ap_ssid());

    stub_time_advance_us(60LL * 1000 * 1000);
    wifi_stub_dispatch_all();
    CHECK(wifi_stub_connect_calls() == 1,
          "S6 60s 内没有偷偷重连（实际 %d）", wifi_stub_connect_calls());
    CHECK(wifi_stub_ap_enabled() == true, "S6 60s 后 AP 仍开启");
}

// S7：重连退避 1、2、4、8、16、30、30 秒
static void scenario_s7(void)
{
    printf("--- S7 重连退避间隔 ---\n");
    boot();
    wifi_stub_set_net_up(false);
    save_cfg("home", "secret123");
    wifi_stub_dispatch_all();
    CHECK(wifi_stub_connect_calls() == 1, "S7 首次连接 1 次");

    const int expect_ms[7] = { 1000, 2000, 4000, 8000, 16000, 30000, 30000 };
    int64_t t_prev = esp_timer_get_time();
    for (int i = 0; i < 7; i++) {
        CHECK(run_timer() == true, "S7 第 %d 个退避定时器存在", i + 1);
        int64_t t_now = esp_timer_get_time();
        long gap_ms = (long)((t_now - t_prev) / 1000);
        CHECK(gap_ms == expect_ms[i],
              "S7 第 %d 次退避 %ld ms（期望 %d ms）", i + 1, gap_ms, expect_ms[i]);
        t_prev = t_now;
    }
    CHECK(wifi_stub_connect_calls() == 8,
          "S7 共 8 次连接尝试（实际 %d）", wifi_stub_connect_calls());
    CHECK(wifi_stub_disconnect_events() == 8,
          "S7 共派发 8 个 DISCONNECTED（实际 %d）", wifi_stub_disconnect_events());
}

// S8：连上后 1.5 秒内掉线 → 热点保持开启；重新连上后过 1.5 秒 → 热点关闭
static void scenario_s8(void)
{
    printf("--- S8 连上后 1.5s 内掉线 → AP 保持开启 → 重连后 1.5s 关闭 ---\n");
    boot();
    save_cfg("home", "secret123");
    wifi_stub_dispatch_all();
    CHECK(wifi_mgr_sta_connected() == true, "S8 配网后已连接");
    CHECK(wifi_stub_ap_enabled() == true, "S8 连上后 1.5s 内 AP 仍开");
    CHECK(wifi_mgr_ap_enabled() == true, "S8 查询接口报告 AP 开启");

    // 1.5 秒内掉线，且路由器不再可达：重连失败才不会重新排关 AP 定时器
    wifi_stub_set_net_up(false);
    wifi_stub_drop_link();
    wifi_stub_dispatch_all();
    CHECK(wifi_mgr_sta_connected() == false, "S8 掉线后 wifi_mgr 报告未连接");

    // 越过原本 1.5 秒的时刻：若关 AP 定时器没被撤销，热点会在 1.5s 被关掉。
    // 期间 1s 的重连定时器会先触发并失败（网络不可达），不影响判断。
    stub_time_advance_us(1600 * 1000);
    CHECK(wifi_stub_ap_enabled() == true, "S8 掉线越过 1.5s 后 AP 仍开启");
    CHECK(wifi_mgr_ap_enabled() == true, "S8 查询接口报告 AP 仍开启");
    CHECK(wifi_stub_mode() == WIFI_MODE_APSTA,
          "S8 AP 仍在 APSTA 模式（实际 %d）", (int)wifi_stub_mode());

    // 网络恢复 → 重新连上 → 再等 1.5 秒，热点照常关闭
    wifi_stub_set_net_up(true);
    CHECK(run_timer() == true, "S8 网络恢复后的重连定时器存在");
    CHECK(wifi_mgr_sta_connected() == true, "S8 重新连上");
    CHECK(wifi_stub_ap_enabled() == true, "S8 重新连上后 1.5s 内 AP 仍开");
    CHECK(run_timer() == true, "S8 重连后的关 AP 定时器存在");
    CHECK(wifi_stub_ap_enabled() == false, "S8 重新连上 1.5s 后 AP 关闭");
    CHECK(wifi_mgr_ap_enabled() == false, "S8 查询接口报告 AP 已关闭");
}

// S9：已连接时清除配网 → 重新保存配置并连上 → 真实掉线，行为与直接配网一致
static void scenario_s9(void)
{
    printf("--- S9 已连接时清除配网 → 重新配网 → 真实掉线 ---\n");
    boot();
    save_cfg("home", "secret123");
    wifi_stub_dispatch_all();
    CHECK(wifi_mgr_sta_connected() == true, "S9 初始已连接");
    CHECK(run_timer() == true, "S9 初始关 AP 定时器存在");
    CHECK(wifi_stub_ap_enabled() == false, "S9 初始连接后 AP 已关闭");

    CHECK(wifi_mgr_clear_cfg() == true, "S9 已连接时清除配网成功");
    wifi_stub_dispatch_all();
    CHECK(wifi_mgr_sta_connected() == false, "S9 清除后未连接");
    CHECK(wifi_mgr_unprovisioned() == true, "S9 清除后回到未配网");
    CHECK(wifi_stub_ap_enabled() == true, "S9 清除后 AP 重新开启");
    CHECK(run_timer() == false, "S9 清除后没有待执行的定时器");

    // 重新配网：与直接配网一致 —— 连上后 1.5s 关 AP
    save_cfg("home", "secret123");
    wifi_stub_dispatch_all();
    CHECK(wifi_mgr_sta_connected() == true, "S9 重新配网后连上");
    CHECK(wifi_mgr_unprovisioned() == false, "S9 重新配网后不再是未配网");
    CHECK(run_timer() == true, "S9 重新配网后的关 AP 定时器存在");
    CHECK(wifi_stub_ap_enabled() == false, "S9 重新配网连上 1.5s 后 AP 关闭");

    // 真实掉线：与直接配网一致 —— 计入失败次数、照常重连、8 次失败后重开 AP。
    // 若清除配网留下的「主动断开」标志把这次掉线吞掉，失败计数会差 1，热点不会重开。
    wifi_stub_set_net_up(false);
    wifi_stub_drop_link();
    wifi_stub_dispatch_all();
    CHECK(wifi_mgr_sta_connected() == false, "S9 真实掉线后未连接");
    CHECK(wifi_stub_ap_enabled() == false, "S9 真实掉线后 AP 仍关闭");

    int base = wifi_stub_connect_calls();
    for (int i = 1; i <= 6; i++) {
        CHECK(run_timer() == true, "S9 第 %d 个重连定时器存在", i);
    }
    CHECK(wifi_stub_connect_calls() == base + 6,
          "S9 连续失败 6 次、共重试 6 次（实际 %d）", wifi_stub_connect_calls() - base);
    CHECK(wifi_stub_ap_enabled() == false, "S9 失败 7 次时 AP 仍关闭（阈值 8）");
    CHECK(run_timer() == true, "S9 第 7 个重连定时器存在");
    CHECK(wifi_stub_ap_enabled() == false, "S9 第 8 次失败后 500ms 内 AP 仍关闭");
    CHECK(run_timer() == true, "S9 重开 AP 定时器存在");
    CHECK(wifi_stub_ap_enabled() == true, "S9 连续失败 8 次后 AP 重新开启");
    CHECK(wifi_stub_mode() == WIFI_MODE_APSTA,
          "S9 重开 AP 后 mode=APSTA（实际 %d）", (int)wifi_stub_mode());
}

// S10：热点名校验（可打印 ASCII、≤32 字节；空串恢复默认）
static void scenario_s10(void)
{
    printf("--- S10 热点名校验 ---\n");
    boot();
    CHECK(strcmp(wifi_mgr_ap_ssid(), "Lampas-CDEF") == 0,
          "S10 初始为默认热点名（实际 '%s'）", wifi_mgr_ap_ssid());

    char name32[33];
    memset(name32, 'A', 32);
    name32[32] = 0;
    CHECK(wifi_mgr_ap_name_valid(name32) == true, "S10 32 个可打印 ASCII 合法");
    CHECK(wifi_mgr_set_ap_name(name32) == true, "S10 32 个可打印 ASCII 可保存");
    CHECK(strcmp(wifi_mgr_ap_ssid(), name32) == 0,
          "S10 32 字节名完整生效、没有被截断（实际 '%s'）", wifi_mgr_ap_ssid());
    char stored[40];
    CHECK(nvs_apname(stored, sizeof(stored)) && strcmp(stored, name32) == 0,
          "S10 32 字节名已写入 NVS");

    char name33[34];
    memset(name33, 'B', 33);
    name33[33] = 0;
    CHECK(wifi_mgr_ap_name_valid(name33) == false, "S10 33 个 ASCII 不合法");
    CHECK(wifi_mgr_set_ap_name(name33) == false, "S10 33 个 ASCII 被拒绝");
    stored[0] = 0;
    CHECK(nvs_apname(stored, sizeof(stored)) && strcmp(stored, name32) == 0,
          "S10 拒绝 33 字节后 NVS 未被改写（实际 '%s'）", stored);
    CHECK(strcmp(wifi_mgr_ap_ssid(), name32) == 0, "S10 拒绝后当前热点名不变");

    const char *zh = "台灯";
    CHECK(wifi_mgr_ap_name_valid(zh) == false, "S10 含中文不合法");
    CHECK(wifi_mgr_set_ap_name(zh) == false, "S10 含中文被拒绝");
    stored[0] = 0;
    CHECK(nvs_apname(stored, sizeof(stored)) && strcmp(stored, name32) == 0,
          "S10 拒绝中文后 NVS 未被改写");

    char name7f[2] = { (char)0x7F, 0 };
    CHECK(wifi_mgr_ap_name_valid(name7f) == false, "S10 含 0x7F 不合法");
    CHECK(wifi_mgr_set_ap_name(name7f) == false, "S10 含 0x7F 被拒绝");
    stored[0] = 0;
    CHECK(nvs_apname(stored, sizeof(stored)) && strcmp(stored, name32) == 0,
          "S10 拒绝 0x7F 后 NVS 未被改写");

    CHECK(wifi_mgr_ap_name_valid("") == true, "S10 空串表示恢复默认（合法）");
    CHECK(wifi_mgr_set_ap_name("") == true, "S10 空串可保存");
    CHECK(strcmp(wifi_mgr_ap_ssid(), "Lampas-CDEF") == 0,
          "S10 空串后恢复默认名（实际 '%s'）", wifi_mgr_ap_ssid());
    CHECK(nvs_apname(stored, sizeof(stored)) == false,
          "S10 空串后 NVS 里的 apname 已删除");

    CHECK(wifi_mgr_ap_name_valid(" ~") == true, "S10 边界 0x20 空格与 0x7E 本身合法");
}

// S11：NVS 里的旧热点名不合法（多字节字符）→ init 回退默认名
static void scenario_s11(void)
{
    printf("--- S11 NVS 旧热点名不合法 → 回退默认 ---\n");
    boot_with_apname("台灯");
    CHECK(strcmp(wifi_mgr_ap_ssid(), "Lampas-CDEF") == 0,
          "S11 不合法旧名回退默认（实际 '%s'）", wifi_mgr_ap_ssid());
    CHECK(wifi_stub_ap_enabled() == true, "S11 热点仍正常开启");
}

// S12：NVS 里的旧热点名合法 → init 原样保留
static void scenario_s12(void)
{
    printf("--- S12 NVS 旧热点名合法 → 保留 ---\n");
    char name[33];
    memset(name, 'Z', 32);
    name[32] = 0;
    boot_with_apname(name);
    CHECK(strcmp(wifi_mgr_ap_ssid(), name) == 0,
          "S12 合法的 32 字节旧名原样保留（实际 '%s'）", wifi_mgr_ap_ssid());
}

// S13：离线关闭、未配网、正常上电 → 热点开启，不启动临时定时器
static void scenario_s13(void)
{
    printf("--- S13 离线关闭+未配网+正常上电 → 热点开启，无临时定时器 ---\n");
    boot_ex(false, false, NULL);
    CHECK(wifi_mgr_offline_enabled() == false, "S13 离线使用关闭");
    CHECK(wifi_mgr_offline_mode() == false, "S13 不处于离线状态");
    CHECK(wifi_mgr_unprovisioned() == true, "S13 未配网");
    CHECK(wifi_stub_mode() == WIFI_MODE_APSTA,
          "S13 上电 mode=APSTA（实际 %d）", (int)wifi_stub_mode());
    CHECK(wifi_stub_ap_enabled() == true, "S13 热点开启");
    CHECK(wifi_mgr_config_page() == true, "S13 OLED 显示配网页");

    CHECK(run_timer() == false, "S13 没有启动临时热点定时器");
    stub_time_advance_us(5LL * 60 * 1000 * 1000 + 1000 * 1000);
    CHECK(wifi_stub_ap_enabled() == true, "S13 过 5 分钟热点仍开启");
}

// S14：离线开启、未配网、正常上电 → 热点关闭
static void scenario_s14(void)
{
    printf("--- S14 离线开启+未配网+正常上电 → 热点关闭 ---\n");
    boot_ex(true, false, NULL);
    CHECK(wifi_mgr_offline_enabled() == true, "S14 离线使用开启");
    CHECK(wifi_mgr_unprovisioned() == true, "S14 未配网");
    CHECK(wifi_mgr_offline_mode() == true, "S14 处于离线状态");
    CHECK(wifi_stub_mode() == WIFI_MODE_STA,
          "S14 上电 mode=STA，热点不启动（实际 %d）", (int)wifi_stub_mode());
    CHECK(wifi_stub_ap_enabled() == false, "S14 热点关闭");
    CHECK(wifi_mgr_ap_enabled() == false, "S14 查询接口报告热点关闭");
    CHECK(wifi_mgr_config_page() == false, "S14 OLED 显示正常灯状态页，不显示配网页");

    CHECK(run_timer() == false, "S14 没有临时热点定时器");
    stub_time_advance_us(5LL * 60 * 1000 * 1000);
    CHECK(wifi_stub_ap_enabled() == false, "S14 过 5 分钟热点仍关闭");

    wifi_cfg_t c;
    wifi_mgr_get_cfg(&c);
    CHECK(c.offline == true, "S14 离线设置已持久化到 NVS");
}

// S15：离线开启、未配网、按住上电 → 临时热点；5 分钟后关闭
static void scenario_s15(void)
{
    printf("--- S15 离线开启+未配网+按住上电 → 临时热点 5 分钟后关闭 ---\n");
    boot_ex(true, true, NULL);
    CHECK(wifi_mgr_offline_mode() == true, "S15 处于离线状态");
    CHECK(wifi_stub_mode() == WIFI_MODE_APSTA,
          "S15 按住上电 mode=APSTA（实际 %d）", (int)wifi_stub_mode());
    CHECK(wifi_stub_ap_enabled() == true, "S15 临时热点开启");
    CHECK(wifi_mgr_config_page() == true, "S15 OLED 显示配网页");

    CHECK(run_timer() == true, "S15 临时热点 5 分钟定时器存在");
    CHECK(esp_timer_get_time() == 5LL * 60 * 1000 * 1000,
          "S15 定时器在 5 分钟时触发（实际 %ld us）", (long)esp_timer_get_time());
    CHECK(wifi_stub_mode() == WIFI_MODE_STA,
          "S15 5 分钟后 mode=STA（实际 %d）", (int)wifi_stub_mode());
    CHECK(wifi_stub_ap_enabled() == false, "S15 5 分钟后临时热点关闭");
    CHECK(wifi_mgr_ap_enabled() == false, "S15 查询接口报告热点已关闭");
    CHECK(wifi_mgr_offline_mode() == true, "S15 关闭临时热点后仍是离线状态");
    CHECK(wifi_mgr_config_page() == false, "S15 回到正常灯状态页");
    CHECK(run_timer() == false, "S15 定时器只触发一次");
}

// S16：临时热点期间关闭离线使用 → 取消定时，热点保持常开
static void scenario_s16(void)
{
    printf("--- S16 临时热点期间关闭离线 → 热点转常开 ---\n");
    boot_ex(true, true, NULL);
    CHECK(wifi_stub_ap_enabled() == true, "S16 临时热点已开启");

    wifi_cfg_t c;
    memset(&c, 0, sizeof(c));
    c.offline = false;                       // 关掉离线使用，SSID 仍为空
    CHECK(wifi_mgr_set_cfg(&c) == true, "S16 保存关闭离线使用成功");
    CHECK(wifi_mgr_offline_enabled() == false, "S16 离线使用已关闭");
    CHECK(wifi_mgr_offline_mode() == false, "S16 不再处于离线状态");
    CHECK(wifi_stub_ap_enabled() == true, "S16 热点保持开启");
    CHECK(wifi_mgr_config_page() == true, "S16 显示配网页");

    CHECK(run_timer() == false, "S16 关闭离线后临时定时器已取消");
    stub_time_advance_us(5LL * 60 * 1000 * 1000 + 1000 * 1000);
    CHECK(wifi_stub_ap_enabled() == true, "S16 过 5 分钟热点仍开启");
    CHECK(wifi_stub_mode() == WIFI_MODE_APSTA,
          "S16 热点仍是 APSTA（实际 %d）", (int)wifi_stub_mode());
}

// S17：临时热点期间配网成功并连上 → 1.5s 关热点；之后掉线 8 次重开热点
static void scenario_s17(void)
{
    printf("--- S17 临时热点期间配网成功 → 1.5s 关热点 → 掉线 8 次重开 ---\n");
    boot_ex(true, true, NULL);
    CHECK(wifi_stub_ap_enabled() == true, "S17 临时热点已开启");

    wifi_cfg_t c;
    memset(&c, 0, sizeof(c));
    strncpy(c.sta_ssid, "home", sizeof(c.sta_ssid) - 1);
    c.offline = true;                        // 离线设置仍开着，但已配网 → 不生效
    CHECK(wifi_mgr_set_cfg(&c) == true, "S17 保存配网成功");
    wifi_stub_dispatch_all();
    CHECK(wifi_mgr_sta_connected() == true, "S17 已连上路由器");
    CHECK(wifi_mgr_offline_mode() == false, "S17 已配网，离线状态不生效");
    CHECK(wifi_stub_ap_enabled() == true, "S17 连上后 1.5s 内热点仍开");

    CHECK(run_timer() == true, "S17 连上后的关热点定时器存在");
    CHECK(wifi_stub_ap_enabled() == false, "S17 连上 1.5s 后热点关闭");

    // 掉线后连续失败 8 次：第 8 次排 500ms 重开热点定时器，不受离线设置影响
    wifi_stub_set_net_up(false);
    wifi_stub_drop_link();
    wifi_stub_dispatch_all();
    CHECK(wifi_mgr_sta_connected() == false, "S17 掉线后未连接");
    for (int i = 1; i <= 7; i++) {
        CHECK(run_timer() == true, "S17 第 %d 个重连定时器存在", i);
    }
    CHECK(wifi_stub_ap_enabled() == false, "S17 连续失败 8 次时 500ms 内热点仍关闭");
    CHECK(run_timer() == true, "S17 重开热点定时器存在");
    CHECK(wifi_stub_ap_enabled() == true, "S17 连续失败 8 次后热点重新开启");
    CHECK(wifi_stub_mode() == WIFI_MODE_APSTA,
          "S17 重开热点后 mode=APSTA（实际 %d）", (int)wifi_stub_mode());
    CHECK(wifi_mgr_offline_enabled() == true, "S17 离线设置仍在，但不影响已配网行为");
}

// S18：已配网、离线开启 → 上电行为与离线关闭一致
static void scenario_s18(void)
{
    printf("--- S18 已配网+离线开启 → 上电行为照旧 ---\n");
    boot_ex(true, false, "home");
    CHECK(wifi_mgr_offline_enabled() == true, "S18 离线使用开启");
    CHECK(wifi_mgr_unprovisioned() == false, "S18 已配网");
    CHECK(wifi_mgr_offline_mode() == false, "S18 离线状态不生效");
    CHECK(wifi_stub_mode() == WIFI_MODE_APSTA,
          "S18 上电 mode=APSTA（实际 %d）", (int)wifi_stub_mode());
    CHECK(wifi_stub_ap_enabled() == true, "S18 上电热点开启");
    CHECK(wifi_mgr_sta_connected() == true, "S18 已连上路由器");
    CHECK(wifi_mgr_config_page() == false, "S18 显示正常灯状态页");

    CHECK(run_timer() == true, "S18 连上后的关热点定时器存在");
    CHECK(wifi_stub_ap_enabled() == false, "S18 连上 1.5s 后热点关闭");
    CHECK(wifi_stub_mode() == WIFI_MODE_STA,
          "S18 关热点后 mode=STA（实际 %d）", (int)wifi_stub_mode());
    CHECK(run_timer() == false, "S18 没有残留定时器");
}

// S19：已配网、离线开启、清除配网 → 清除后热点关闭
static void scenario_s19(void)
{
    printf("--- S19 已配网+离线开启+清除配网 → 热点关闭 ---\n");
    boot_ex(true, false, "home");
    CHECK(wifi_mgr_sta_connected() == true, "S19 初始已连接");
    CHECK(run_timer() == true, "S19 初始关热点定时器存在");
    CHECK(wifi_stub_ap_enabled() == false, "S19 初始连接后热点已关闭");

    CHECK(wifi_mgr_clear_cfg() == true, "S19 清除配网成功");
    wifi_stub_dispatch_all();
    CHECK(wifi_mgr_unprovisioned() == true, "S19 清除后回到未配网");
    CHECK(wifi_mgr_offline_enabled() == true, "S19 离线设置保留");
    CHECK(wifi_mgr_offline_mode() == true, "S19 清除后进入离线状态");
    CHECK(wifi_stub_mode() == WIFI_MODE_STA,
          "S19 清除后不重开热点（实际 %d）", (int)wifi_stub_mode());
    CHECK(wifi_stub_ap_enabled() == false, "S19 清除后热点保持关闭");
    CHECK(wifi_mgr_config_page() == false, "S19 显示正常灯状态页");
    CHECK(run_timer() == false, "S19 清除后没有待执行定时器");

    stub_time_advance_us(5LL * 60 * 1000 * 1000);
    CHECK(wifi_stub_ap_enabled() == false, "S19 过 5 分钟热点仍关闭");
}

// S20：热点关闭态修改 AP 名后，通过重连失败 8 次 / clear_cfg / set_cfg 重开 AP 时驱动收到新 SSID
static void scenario_s20(void)
{
    printf("--- S20 热点关闭态改 AP 名 → 重开 AP 同步下发新 SSID ---\n");
    boot_ex(false, false, "home");
    CHECK(run_timer() == true, "S20 初始关热点定时器存在");
    CHECK(wifi_stub_ap_enabled() == false, "S20 初始 AP 已关闭");

    CHECK(wifi_mgr_set_ap_name("Lampas-NewName") == true, "S20 关闭态修改 AP 名成功");
    CHECK(strcmp(wifi_mgr_ap_ssid(), "Lampas-NewName") == 0, "S20 内存 AP 名已更新");

    // 路径 1：clear_cfg 重开 AP
    CHECK(wifi_mgr_clear_cfg() == true, "S20 clear_cfg 成功");
    wifi_stub_dispatch_all();
    CHECK(wifi_stub_ap_enabled() == true, "S20 clear_cfg 后 AP 已重开");
    CHECK(strcmp(wifi_stub_ap_ssid(), "Lampas-NewName") == 0,
          "S20 clear_cfg 重开 AP 后驱动 SSID 同步为 Lampas-NewName（实际 '%s'）",
          wifi_stub_ap_ssid());

    // 路径 2：重新连上并关 AP → 再改名 → set_cfg 重开 AP
    wifi_cfg_t cfg = {0};
    strcpy(cfg.sta_ssid, "home2");
    CHECK(wifi_mgr_set_cfg(&cfg) == true, "S20 重配 home2 成功");
    wifi_stub_dispatch_all();
    CHECK(run_timer() == true, "S20 连上 home2 后关 AP 定时器存在");
    CHECK(wifi_stub_ap_enabled() == false, "S20 AP 再次关闭");
    CHECK(wifi_mgr_set_ap_name("Lampas-SetCfg") == true, "S20 再次关闭态改名");
    CHECK(wifi_mgr_set_cfg(&cfg) == true, "S20 set_cfg 重开 AP");
    wifi_stub_dispatch_all();
    CHECK(wifi_stub_ap_enabled() == true, "S20 set_cfg 后 AP 已重开");
    CHECK(strcmp(wifi_stub_ap_ssid(), "Lampas-SetCfg") == 0,
          "S20 set_cfg 重开 AP 后驱动 SSID 同步为 Lampas-SetCfg（实际 '%s'）",
          wifi_stub_ap_ssid());

    // 路径 3：连上并关 AP → 再改名 → 连续失败 8 次触发 reopen_ap_timer 重开 AP
    // 注：set_cfg 主动断开会残留一次 1s 重连定时器，推完待执行定时器确保 AP 已关闭
    for (int i = 0; i < 4 && wifi_stub_ap_enabled(); i++) {
        if (!run_timer()) break;
        wifi_stub_dispatch_all();
    }
    CHECK(wifi_stub_ap_enabled() == false, "S20 AP 第三次关闭");
    CHECK(wifi_mgr_set_ap_name("Lampas-Reopen") == true, "S20 第三次关闭态改名");
    wifi_stub_set_net_up(false);
    wifi_stub_drop_link();
    wifi_stub_dispatch_all();
    for (int i = 0; i < 8; i++) {
        run_timer();
        wifi_stub_dispatch_all();
    }
    CHECK(wifi_stub_ap_enabled() == true, "S20 连续失败 8 次后 AP 重开");
    CHECK(strcmp(wifi_stub_ap_ssid(), "Lampas-Reopen") == 0,
          "S20 8 次失败重开 AP 后驱动 SSID 同步为 Lampas-Reopen（实际 '%s'）",
          wifi_stub_ap_ssid());
}

// S21：32 字节满长 STA SSID 不被截断；8 次失败后的 reopen_ap_timer 在切离线时被取消
static void scenario_s21(void)
{
    printf("--- S21 32 字节 STA SSID 保留 + 离线切回取消 reopen_ap_timer ---\n");
    boot();
    char ssid32[33];
    memset(ssid32, 'A', 32);
    ssid32[32] = '\0';
    wifi_cfg_t cfg = {0};
    memcpy(cfg.sta_ssid, ssid32, 33);
    strcpy(cfg.sta_pass, "secret123");
    CHECK(wifi_mgr_set_cfg(&cfg) == true, "S21 保存 32 字节 SSID 成功");
    CHECK(memcmp(wifi_stub_sta_ssid(), ssid32, 32) == 0,
          "S21 驱动收到完整 32 字节 STA SSID（实际长度 %u）",
          (unsigned)strlen(wifi_stub_sta_ssid()));
    wifi_stub_dispatch_all();
    CHECK(run_timer() == true, "S21 连上后关 AP 定时器存在");
    CHECK(wifi_stub_ap_enabled() == false, "S21 AP 已关闭");

    // 触发连续 8 次失败，挂起 500ms 的 s_ap_reopen_timer（不推进定时器）
    wifi_stub_set_net_up(false);
    wifi_stub_drop_link();
    wifi_stub_dispatch_all();
    for (int i = 0; i < 7; i++) {
        CHECK(run_timer() == true, "S21 第 %d 次重试定时器触发", i + 1);
        wifi_stub_dispatch_all();
    }
    // 此时 fail_count == 8，s_ap_reopen_timer (500ms) 已挂起、AP 仍关闭
    CHECK(wifi_stub_ap_enabled() == false, "S21 第 8 次失败瞬间 AP 尚未重开");

    // 立刻切离线 + 空 SSID，s_ap_reopen_timer 必须被取消
    wifi_cfg_t off = {0};
    off.offline = true;
    CHECK(wifi_mgr_set_cfg(&off) == true, "S21 切离线使用成功");
    wifi_stub_dispatch_all();
    // 推进超过 500ms，确认不会再重开热点
    stub_time_advance_us(1000 * 1000);
    while (run_timer()) wifi_stub_dispatch_all();
    CHECK(wifi_stub_ap_enabled() == false, "S21 切离线后 s_ap_reopen_timer 已取消，热点保持关闭");
}

// S22：NVS 中损坏的静态 IP 上电忽略并保留 DHCP；静态 IP 配网后设空 SSID 恢复 DHCP
static void scenario_s22(void)
{
    printf("--- S22 启动静态 IP 校验 + 空 SSID 恢复 DHCP ---\n");
    wifi_stub_reset();
    nvs_stub_reset();
    stub_time_reset();
    nvs_handle_t h;
    if (nvs_open("netcfg", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "stat", 1);
        nvs_set_str(h, "sip", "999.1.2.3");
        nvs_set_str(h, "gw", "192.168.1.1");
        nvs_set_str(h, "nm", "255.255.255.0");
        nvs_commit(h);
        nvs_close(h);
    }
    stub_timer_set_pump(wifi_stub_dispatch_all);
    wifi_mgr_set_boot_key_held(false);
    wifi_mgr_init();
    wifi_stub_dispatch_all();

    char ip[16];
    wifi_mgr_get_sta_ip(ip, (int)sizeof(ip));
    CHECK(ip[0] == '\0', "S22 NVS 非法静态 IP 未写入 netif（实际 '%s'）", ip);
    CHECK(wifi_stub_dhcpc_enabled() == true, "S22 NVS 非法静态 IP 回退保持 DHCP 开启");

    // 正常设置静态 IP → 再传空 SSID，必须恢复 DHCP
    wifi_cfg_t st = {0};
    strcpy(st.sta_ssid, "home");
    strcpy(st.sta_pass, "secret123");
    st.use_static = true;
    strcpy(st.static_ip, "192.168.1.50");
    strcpy(st.gateway, "192.168.1.1");
    strcpy(st.netmask, "255.255.255.0");
    CHECK(wifi_mgr_set_cfg(&st) == true, "S22 设置合法静态 IP 成功");
    CHECK(wifi_stub_dhcpc_enabled() == false, "S22 静态 IP 期间 DHCP 已停止");

    wifi_cfg_t empty = {0};
    CHECK(wifi_mgr_set_cfg(&empty) == true, "S22 空 SSID 保存成功");
    CHECK(wifi_stub_dhcpc_enabled() == true, "S22 空 SSID 后恢复 DHCP 客户端");
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "用法: %s <s1|s2|s3|s4|s5a|s5b|s6|s7|s8|s9|s10|s11|s12|s13|s14|s15|s16|s17|s18|s19|s20|s21|s22>\n", argv[0]);
        return 2;
    }

    printf("=== wifi_mgr 场景 %s ===\n", argv[1]);
    if (strcmp(argv[1], "s1") == 0)      scenario_s1();
    else if (strcmp(argv[1], "s2") == 0) scenario_s2();
    else if (strcmp(argv[1], "s3") == 0) scenario_s3();
    else if (strcmp(argv[1], "s4") == 0) scenario_s4();
    else if (strcmp(argv[1], "s5a") == 0) scenario_s5(false);
    else if (strcmp(argv[1], "s5b") == 0) scenario_s5(true);
    else if (strcmp(argv[1], "s6") == 0) scenario_s6();
    else if (strcmp(argv[1], "s7") == 0) scenario_s7();
    else if (strcmp(argv[1], "s8") == 0) scenario_s8();
    else if (strcmp(argv[1], "s9") == 0) scenario_s9();
    else if (strcmp(argv[1], "s10") == 0) scenario_s10();
    else if (strcmp(argv[1], "s11") == 0) scenario_s11();
    else if (strcmp(argv[1], "s12") == 0) scenario_s12();
    else if (strcmp(argv[1], "s13") == 0) scenario_s13();
    else if (strcmp(argv[1], "s14") == 0) scenario_s14();
    else if (strcmp(argv[1], "s15") == 0) scenario_s15();
    else if (strcmp(argv[1], "s16") == 0) scenario_s16();
    else if (strcmp(argv[1], "s17") == 0) scenario_s17();
    else if (strcmp(argv[1], "s18") == 0) scenario_s18();
    else if (strcmp(argv[1], "s19") == 0) scenario_s19();
    else if (strcmp(argv[1], "s20") == 0) scenario_s20();
    else if (strcmp(argv[1], "s21") == 0) scenario_s21();
    else if (strcmp(argv[1], "s22") == 0) scenario_s22();
    else {
        fprintf(stderr, "未知场景: %s\n", argv[1]);
        return 2;
    }

    printf("--- %s: %d passed, %d failed ---\n", argv[1], g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
