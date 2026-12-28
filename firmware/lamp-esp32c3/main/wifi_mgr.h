// wifi_mgr.h — AP+STA 双模 WiFi 管理
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// 网络配置（存 NVS）
typedef struct {
    char sta_ssid[33];
    char sta_pass[65];
    bool use_static;      // true=静态 IP，false=DHCP
    char static_ip[16];   // "192.168.1.50"
    char gateway[16];
    char netmask[16];
    bool offline;         // 离线使用：不配 WiFi，关闭配网提示和热点
} wifi_cfg_t;

// 须在 wifi_mgr_init() 之前调用：上电时旋钮按键是否被按住。
// 只有「按住 + 离线使用已开启 + 未配网」才生效：临时开 5 分钟配网热点。
void wifi_mgr_set_boot_key_held(bool held);

void wifi_mgr_init(void);

// 读取/保存配置
void wifi_mgr_get_cfg(wifi_cfg_t *out);
bool wifi_mgr_set_cfg(const wifi_cfg_t *cfg);   // 保存并存并行重连

// 状态查询
bool wifi_mgr_sta_connected(void);
const char *wifi_mgr_ap_ssid(void);             // 当前 AP 名（自定义 或 Lampas-XXXX）
void wifi_mgr_get_ap_ssid(char *buf, size_t len); // 线程安全拷贝当前 AP 名（跨任务读取优先使用）
bool wifi_mgr_ap_enabled(void);                 // AP 热点当前是否开启（STA 连上后会自动关闭）
void wifi_mgr_get_sta_ip(char *buf, int len);   // STA 模式 IP 字符串
// AP 名合法性：空串=恢复默认（合法）；非空时要求每个字节在 0x20~0x7E、长度不超过 32 字节。
// SSID 上限就是 32 字节，按字节截断会把多字节字符切成半个，所以非 ASCII 名直接拒绝。
bool wifi_mgr_ap_name_valid(const char *name);
// 设置自定义 AP 名（NVS 持久化，并即时应用到 AP）。name 为空则恢复默认 Lampas-XXXX。
// 名字不合法（见 wifi_mgr_ap_name_valid）时返回 false，不写 NVS、不改当前名字。
bool wifi_mgr_set_ap_name(const char *name);

// 扫描周边 WiFi。返回：>=0 找到的 AP 数；-1 扫描出错（可与「确实没有」区分）。
// 每个结果：ssid、rssi(dBm)、auth(0=开放,1=加密)
typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t auth;   // 0=开放，1=加密
} wifi_scan_ap_t;
int wifi_mgr_scan(wifi_scan_ap_t *out, int max);

// 是否「未配网」：没有保存任何 STA SSID。结果在 init / set_cfg 时更新，可高频调用。
bool wifi_mgr_unprovisioned(void);

// 「离线使用」设置项本身（不配 WiFi，关闭配网提示和热点）。
bool wifi_mgr_offline_enabled(void);
// 当前是否真正处于离线状态：离线使用已开启且未配网。
// 已配网时开关不起作用，本函数返回 false。
bool wifi_mgr_offline_mode(void);
// OLED 是否应显示配网提示页：未配网且配网热点正在开启。
// 离线状态热点关闭时为 false（改显正常灯状态页）；按住旋钮上电的 5 分钟临时热点期间为 true。
bool wifi_mgr_config_page(void);

// 清除配网信息（SSID/密码/静态IP/网关/掩码），并断开 STA。
// 离线使用关闭时重新开启 AP；开启时保持热点关闭（进入离线状态）。
// 保留自定义 AP 名和离线设置。成功后设备回到「未配网」状态。
bool wifi_mgr_clear_cfg(void);

// 可选：注册“延迟关闭 AP”判断回调（返回 true 时顺延关闭，避免单核开屏动画被 Wi-Fi 切模式打断）
typedef bool (*wifi_defer_cb_t)(void);
void wifi_mgr_set_ap_close_defer_cb(wifi_defer_cb_t cb);
