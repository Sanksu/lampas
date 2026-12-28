// knob_logic.h — CH592F 无线 EC11 旋钮纯 C11 交互状态机（零 SDK 依赖，支持 PC 主机测试）
//
// 动作映射（对接 firmware/common/ble_remote_proto.h）：
//   1. 顺/逆时针旋转（45ms 聚合窗口）   -> BLE_REMOTE_CMD_ROTATE (±delta)
//   2. 短按释放（30~799ms，无旋转）     -> BLE_REMOTE_CMD_SHORT_PRESS (切换单路 Y <-> W)
//   3. 长按释放（800~4999ms，无旋转）   -> BLE_REMOTE_CMD_LONG_PRESS  (翻转总开关)
//   4. 按住并旋转（45ms 聚合窗口）      -> BLE_REMOTE_CMD_PRESS_ROTATE (±delta，循环预设)
//   5. 超长按 5 秒（按住满 5000ms）     -> BLE_REMOTE_CMD_PAIR        (发出配对广播，不误触发长按开关)
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define KNOB_ROT_WINDOW_MS      45      // 旋转步进聚合窗口（防快拧丢包/堵塞）
#define KNOB_DEBOUNCE_MIN_MS    30      // 最短有效短按时长
#define KNOB_LONG_PRESS_MS      800     // 长按开关灯门槛（释放触发，避免 5s 配对误开关灯）
#define KNOB_PAIR_HOLD_MS       5000    // 超长按配对门槛（按住即触发）
#define KNOB_SLEEP_IDLE_MS      200     // 动作与聚合清空后空闲 200ms 即可进入低功耗休眠
#define KNOB_MAX_DELTA          20      // 单帧最大步进限幅（与接收端一致）

typedef struct {
    uint8_t cmd;    // ble_remote_cmd_t
    int8_t  arg;
} knob_action_t;

typedef struct {
    bool    inited;
    uint8_t prev_ab;                // EC11 A/B 上一次 2-bit 状态 (bit1=A, bit0=B)
    int8_t  q_accum;                // 四分之一格积分（全定位 EC11 每 4 步 = 1 定位格）
    int     rot_accum;              // 普通旋转待发步数
    int     press_rot_accum;        // 按住旋转待发步数
    int64_t rot_window_start_ms;    // 普通旋转聚合窗口起点
    int64_t press_rot_window_ms;    // 按住旋转聚合窗口起点
    bool    btn_pressed;
    bool    btn_rotated;            // 本次按住期间是否发生过旋转（屏蔽短/长按与配对）
    bool    btn_pair_fired;         // 本次按住是否已触发 5s 配对
    int64_t btn_down_ms;
    int64_t last_activity_ms;
} knob_logic_t;

// 初始化状态机；init_ab 为上电瞬间 EC11 A/B 的初始 2-bit 电平（bit1=A, bit0=B）
void knob_logic_init(knob_logic_t *k, uint8_t init_ab, int64_t now_ms);

// 输入 EC11 正交引脚最新 2-bit 状态（bit1=A, bit0=B）；内部自动解码全定位格并聚合
void knob_logic_on_ab(knob_logic_t *k, uint8_t ab, int64_t now_ms);

// 直接输入已解码的旋转定位格增量（+1 顺时针 / -1 逆时针），供硬件解码器或测试使用
void knob_logic_on_step(knob_logic_t *k, int8_t delta, int64_t now_ms);

// 输入按键状态变化（pressed=true 表示按下）；短按/长按在释放瞬间若产生动作则返回 true
bool knob_logic_on_btn(knob_logic_t *k, bool pressed, int64_t now_ms, knob_action_t *out);

// 周期/定时推进（建议活跃态每 5~15ms 调用）：结算 45ms 旋转聚合与 5s 超长按配对
bool knob_logic_tick(knob_logic_t *k, int64_t now_ms, knob_action_t *out);

// 当前是否无待结算状态且已空闲足够久，可安全进入 CH592F Sleep (~1.5 uA)
bool knob_logic_can_sleep(const knob_logic_t *k, int64_t now_ms);
