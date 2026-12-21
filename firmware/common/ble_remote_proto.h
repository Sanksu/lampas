// ble_remote_proto.h — Lampas 无线遥控器（CH592F 旋钮 / nRF52840 手势魔杖等）BLE 无连接广播协议
//
// 纯 C11，零 ESP-IDF / WCH / Zephyr SDK 依赖：
//   - ESP32-C3 接收端、各类 BLE 发射端、PC 主机测试可直接共用本头文件与 .c 实现。
//
// 广播载体：Legacy BLE ADV_NONCONN_IND 中的 Manufacturer Specific Data（AD Type 0xFF）。
// 净荷长度固定 14 字节（小端序）：
//   [0..1]   company_id  uint16_t = 0xFFFF（自定义/测试厂商 ID）
//   [2]      version     uint8_t  = 0x01
//   [3..6]   dev_id      uint32_t（发射端芯片唯一 ID 低 32 位，非 0）
//   [7..8]   seq         uint16_t（每次新动作自增 1；同动作连发多帧保持相同 seq）
//   [9]      cmd         uint8_t  （ble_remote_cmd_t）
//   [10]     arg         int8_t   （指令参数，无参数指令填 0）
//   [11..13] mic         uint8_t[3]（SipHash-2-4 截断 24-bit 认证码，防伪造与误控）
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BLE_REMOTE_COMPANY_ID   0xFFFFu
#define BLE_REMOTE_PROTO_VER    0x01u
#define BLE_REMOTE_PAYLOAD_LEN  14u
#define BLE_REMOTE_MAX_BOUND    4u

typedef enum {
    // 旋钮基础指令（0x01..0x05）
    BLE_REMOTE_CMD_ROTATE       = 0x01,  // arg: int8_t delta（正顺负逆，调当前选中路亮度）
    BLE_REMOTE_CMD_SHORT_PRESS  = 0x02,  // 短按：切换 Y / W
    BLE_REMOTE_CMD_LONG_PRESS   = 0x03,  // 长按（~0.8s）：切换总开关
    BLE_REMOTE_CMD_PRESS_ROTATE = 0x04,  // 按住并旋转：arg: int8_t delta（循环切换预设）
    BLE_REMOTE_CMD_PAIR         = 0x05,  // 配对广播（配对窗口内生效）

    // 幂等/手势扩展指令（0x10..0x16，直接执行固定行为）
    BLE_REMOTE_CMD_POWER_ON     = 0x10,  // 明确开灯（Lumos）并落盘 NVS
    BLE_REMOTE_CMD_POWER_OFF    = 0x11,  // 明确关灯（Nox）并落盘 NVS
    BLE_REMOTE_CMD_PRESET_IDX   = 0x12,  // arg: 0..7 直接应用指定编号预设
    BLE_REMOTE_CMD_BRIGHT_ALL   = 0x13,  // arg: int8_t delta 同时增减两路亮度（步进同 ROTATE）
    BLE_REMOTE_CMD_WARM_SHIFT   = 0x14,  // arg: int8_t delta 色温偏移（正=更暖 Y+W-，负=更冷 W+Y-）
    BLE_REMOTE_CMD_SET_PCT_Y    = 0x15,  // arg: 0..100 直接设置暖光 Y 亮度百分比
    BLE_REMOTE_CMD_SET_PCT_W    = 0x16,  // arg: 0..100 直接设置白光 W 亮度百分比

    // 方块物理事件码（0x20..0x27，由台灯端 Web 可配置映射表决定最终控灯动作）
    BLE_REMOTE_EVT_FLIP_UP      = 0x20,  // 翻至正面朝上
    BLE_REMOTE_EVT_FLIP_DOWN    = 0x21,  // 翻至背面倒扣
    BLE_REMOTE_EVT_FLAT_ROT     = 0x22,  // arg: int8_t delta 桌面平放旋转
    BLE_REMOTE_EVT_TILT_ROT     = 0x23,  // arg: int8_t delta 捏起倾斜旋转
    BLE_REMOTE_EVT_EDGE_FLICK   = 0x24,  // 单手掀边一下（原 DOUBLE_TAP 槽位，线协议值保持 0x24）
    BLE_REMOTE_EVT_BTN_CLICK    = 0x25,  // 实体按键短按（SW0）
    BLE_REMOTE_EVT_EDGE_STAND   = 0x26,  // arg: 0..3 立在 4 条窄边上
    BLE_REMOTE_EVT_BTN_DBLCLICK = 0x27,  // 实体按键双击（SW0，原 TRIPLE_TAP 槽位，线协议值保持 0x27）
} ble_remote_cmd_t;

typedef struct {
    uint32_t dev_id;
    uint16_t seq;
    uint8_t  cmd;
    int8_t   arg;
} ble_remote_frame_t;

// 单个已绑定设备的去重槽位
typedef struct {
    uint32_t dev_id;            // 0 = 空槽
    bool     has_last_seq;      // 上电后是否已收到过第一帧
    uint16_t last_seq;          // 最近接受的 seq
    int64_t  last_rx_ms;        // 最近一次接受帧的时刻（用于遥控器重启后自动重同步）
} ble_remote_slot_t;

// 接收端过滤器（多设备绑定校验 + 配对窗口 + 每设备独立 seq 去重）
typedef struct {
    ble_remote_slot_t slots[BLE_REMOTE_MAX_BOUND];
    bool     pairing_active;    // 是否处于配对窗口
    int64_t  pairing_end_ms;    // 配对窗口截止时刻（单调毫秒）
} ble_remote_rx_t;

typedef enum {
    BLE_REMOTE_RES_IGNORE = 0,  // 非本协议帧 / MIC 错 / 未绑定 / 重复 seq
    BLE_REMOTE_RES_CMD,         // 合法控制指令（*out_frame 已填充）
    BLE_REMOTE_RES_PAIRED,      // 配对成功（新设备已加入或刷新绑定表）
    BLE_REMOTE_RES_FULL,        // 配对窗口内收到新设备，但绑定表已满（BLE_REMOTE_MAX_BOUND）
} ble_remote_res_t;

// 编码一帧 14 字节 Manufacturer Specific Data（供发射端与测试使用）
void ble_remote_encode(const ble_remote_frame_t *f, uint8_t out14[BLE_REMOTE_PAYLOAD_LEN]);

// 解码并校验 14 字节 Manufacturer Specific Data（校验 company_id、version、dev_id!=0、MIC）
bool ble_remote_decode(const uint8_t *mfg, size_t mfg_len, ble_remote_frame_t *out);

// 从原始 BLE 广播包（AD 结构序列）中提取 AD Type 0xFF 的净荷指针与长度
bool ble_remote_extract_mfg(const uint8_t *adv, size_t adv_len,
                            const uint8_t **out_mfg, size_t *out_len);

// 初始化接收状态机（单设备便捷入口，bound_id=0 表示未绑定）
void ble_remote_rx_init(ble_remote_rx_t *rx, uint32_t bound_id);

// 初始化接收状态机（多设备列表，忽略 0 与重复 ID，最多加载 BLE_REMOTE_MAX_BOUND 个）
void ble_remote_rx_init_list(ble_remote_rx_t *rx, const uint32_t *ids, size_t count);

// 查询已绑定设备 ID 列表与数量
size_t   ble_remote_rx_count(const ble_remote_rx_t *rx);
size_t   ble_remote_rx_get_ids(const ble_remote_rx_t *rx, uint32_t *out_ids, size_t max_count);
uint32_t ble_remote_rx_first_id(const ble_remote_rx_t *rx);

// 开启/查询/关闭配对窗口
void ble_remote_rx_start_pairing(ble_remote_rx_t *rx, int64_t now_ms, int duration_sec);
bool ble_remote_rx_is_pairing(ble_remote_rx_t *rx, int64_t now_ms);
int  ble_remote_rx_pairing_remain_sec(ble_remote_rx_t *rx, int64_t now_ms);

// 解除指定设备绑定（返回是否找到并移除）；解除全部绑定（同时关闭配对窗口）
bool ble_remote_rx_unbind_id(ble_remote_rx_t *rx, uint32_t dev_id);
void ble_remote_rx_unbind(ble_remote_rx_t *rx);

// 处理一帧 14 字节 Manufacturer Data，返回动作结果
ble_remote_res_t ble_remote_rx_process(ble_remote_rx_t *rx,
                                       const uint8_t *mfg, size_t mfg_len,
                                       int64_t now_ms,
                                       ble_remote_frame_t *out_frame);
