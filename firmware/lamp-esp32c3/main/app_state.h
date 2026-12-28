// app_state.h — 设备唯一状态真源（多路灯，当前 LAMP_COUNT=2）
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "app_config.h"

// 单路灯光状态
typedef struct {
    bool    on;        // 该路开关意愿（实际点亮还需 master 开且 pct > 0）
    uint8_t pct;       // 感知亮度 0..100（0 表示该路不亮）
    uint8_t prev_pct;  // 原亮度记忆：pct 调到 0 时保留。仅单路开灯 app_state_set_on() 会用它恢复
                       // （记忆为 0 时给 50）；开总开关不看它，只按当前 pct > 0 决定亮不亮。
} lamp_t;

#define LAMP_SEL_BOTH LAMP_COUNT  // 两路同时选中（selected == 2）

// 全局状态：多路灯 + 当前选中灯路（EC11 旋钮 / 无线遥控作用对象）
typedef struct {
    lamp_t lamp[LAMP_COUNT];
    int    selected;   // 0..LAMP_COUNT-1 单路，LAMP_SEL_BOTH(2) 表示两路同时选中
    bool   master;     // 总开关：某路实际点亮 = master && lamp.on && pct > 0。
                       // 调亮度(>0)/单路开灯/开总开关都会置真；两路 pct 都调到 0 会自动置假。
} app_state_t;

// 上电行为策略
typedef enum {
    BOOT_RESTORE = 0,   // 恢复上次状态（默认，兼容旧行为）
    BOOT_ALL_ON  = 1,   // 上电自动打开总开关
    BOOT_ALL_OFF = 2,   // 上电默认关闭总开关
} app_boot_mode_t;

// 初始化：从 NVS 读取上次状态；无则默认（灯灭、50%）
void app_state_init(void);

// 取只读快照（线程安全语义：内部加锁拷贝）
void app_state_snapshot(app_state_t *out);

// 设置某路亮度（0..100）：>0 时更新记忆亮度、点亮该路并打开总开关（即使目标等于缓存 pct 也会重新点亮）；
// 调到 0 时置该路不亮（on=false）并保留 prev_pct。两路 pct 都为 0 时自动关总开关。
bool app_state_set_pct(int idx, int pct);
// 原子设置两路亮度（0..100）：单次加锁、单次回调（双路同步渐变 + 单次 WS 广播）；
// 任一路 >0 会打开总开关（即使关灯前原 pct 恰与目标相同也会点亮），全 0 则自动关总开关。
bool app_state_set_both_pct(int pct0, int pct1);
// 开/关某路；开时若 master 关则一并打开 master，并恢复记忆亮度
bool app_state_set_on(int idx, bool on);
// 切换开/关
bool app_state_toggle(int idx);
// 总开关：设置 master 并一次性开/关两路；两路都为 0 时开总开关会各给 1% 默认亮度
bool app_state_set_all(bool on);
// 查询总开关状态（独立字段）
bool app_state_master_on(void);
// 设置当前选中路
bool app_state_select(int idx);

// 上电行为策略：读取/设置（存 NVS 独立键）。设置后下一次上电生效。设置返回是否成功。
app_boot_mode_t app_state_get_boot_mode(void);
bool app_state_set_boot_mode(app_boot_mode_t mode);

// 通道位置调换（Y/W 标签互换，存 NVS 独立键，默认 false：0=Y, 1=W；true：0=W, 1=Y）
bool app_state_get_lamp_swap(void);
bool app_state_set_lamp_swap(bool swap);

// OLED 180° 上下翻转（存 NVS 独立键，默认 false：正常方向；true：旋转 180°）
bool app_state_get_oled_flip(void);
bool app_state_set_oled_flip(bool flip);

// OLED 开屏动画风格（存 NVS 独立键，0=极简光束，1=反色胶囊扫光，2=机械翻牌解码）
#define APP_BOOT_STYLE_COUNT 3
uint8_t app_state_get_boot_style(void);
bool    app_state_set_boot_style(uint8_t style);

// OLED 自动熄屏时间（秒，存 NVS 独立键 "osleep"；0=常亮不熄屏，5..3600=秒数，默认 15s）
#define APP_OLED_SLEEP_DEFAULT_SEC 15
#define APP_OLED_SLEEP_MIN_SEC     5
#define APP_OLED_SLEEP_MAX_SEC     3600
uint16_t app_state_get_oled_sleep_sec(void);
bool     app_state_set_oled_sleep_sec(uint16_t sec);

// 快捷场景预设（存 NVS 独立键，最多 8 个，按 Y/W 亮度保存）
#define APP_PRESET_MAX      8
#define APP_PRESET_NAME_MAX 24

typedef struct {
    char    name[APP_PRESET_NAME_MAX];
    uint8_t y;   // 0..100
    uint8_t w;   // 0..100
} app_preset_t;

// 读取预设列表（返回数量 0..APP_PRESET_MAX；NVS 无记录时返回内置 4 个默认预设）
int  app_state_get_presets(app_preset_t *out, int max_count);
// 保存预设列表到 NVS（count 须在 0..APP_PRESET_MAX，每项 name 非空且 y/w <= 100）
bool app_state_set_presets(const app_preset_t *items, int count);

// 已绑定的无线遥控器（CH592F 旋钮 / nRF52840 手势方块等）设备 ID 列表（存 NVS 独立键）
#define APP_REMOTE_MAX 4
int      app_state_get_remote_ids(uint32_t *out, int max_count);
bool     app_state_set_remote_ids(const uint32_t *ids, int count);
uint32_t app_state_get_remote_id(void);
bool     app_state_set_remote_id(uint32_t dev_id);

// 无线遥控物理事件动作映射配置（存 NVS 独立键 "rem_cfg"，供网页在线修改）
typedef enum {
    APP_REM_ROT_NONE       = 0,  // 禁用
    APP_REM_ROT_SELECTED   = 1,  // 调节当前选中单路 (Y 或 W)
    APP_REM_ROT_BRIGHT_ALL = 2,  // 两路同步调总亮度
    APP_REM_ROT_WARM_SHIFT = 3,  // 调冷暖色温 (Y+ W- / W+ Y-)
    APP_REM_ROT_PRESET     = 4,  // 循环切换场景预设
    APP_REM_ROT_COUNT
} app_rem_rot_act_t;

typedef enum {
    APP_REM_BTN_NONE        = 0, // 禁用
    APP_REM_BTN_SWITCH_CH   = 1, // 切换单路 (Y <-> W)
    APP_REM_BTN_NEXT_PRESET = 2, // 循环切换场景预设
    APP_REM_BTN_TOGGLE      = 3, // 翻转总开关
    APP_REM_BTN_TOGGLE_BOTH = 4, // 切换单路 / 双路模式（不改变 Y/W）
    APP_REM_BTN_COUNT
} app_rem_btn_act_t;

typedef struct {
    uint8_t flip_power;   // 0=禁用, 1=正面开/倒扣关
    uint8_t flat_rot;     // app_rem_rot_act_t
    uint8_t tilt_rot;     // app_rem_rot_act_t
    uint8_t edge_flick;   // app_rem_btn_act_t（单手掀边；NVS 字节偏移与旧 double_tap 一致）
    uint8_t btn_click;    // app_rem_btn_act_t
    uint8_t edge_preset;  // 0=禁用, 1=4窄边直达预设 0..3
    uint8_t btn_dblclick; // app_rem_btn_act_t（按键双击；NVS 字节偏移与旧 triple_tap 一致）
} app_remote_cfg_t;

void app_state_get_remote_cfg(app_remote_cfg_t *out);
bool app_state_set_remote_cfg(const app_remote_cfg_t *cfg);

// 设备名（存 NVS，默认 "Lampas"）。写入后立即生效返回 true。
// 限制：最多 21 个可打印 ASCII（0x20–0x7E），超限或含非 ASCII 会被拒绝（返回 false）。
// 该限制来自 OLED：字体只覆盖 ASCII，屏宽 128px ÷ 6px = 21 字符。
void app_state_get_device_name(char *buf, int len);
bool app_state_set_device_name(const char *name);
// 校验设备名是否合法（空串视为"恢复默认"，返回 false，调用方需单独处理空串）
bool app_state_device_name_valid(const char *name);

// 立即把当前状态写入 NVS（关机/长按时调用）
void app_state_flush_now(void);

// 延迟指定毫秒后在主循环落盘（用于开关灯渐亮/渐灭期间，避免 Flash 写入阻塞导致渐变首帧卡顿）
void app_state_flush_soon(uint32_t delay_ms);

// 由主循环周期调用：状态有改动且稳定超过 5s 时到期落盘（失败带退避重试）
void app_state_persist_tick(void);

// 注册"状态变化"回调（用于唤醒 WebSocket 广播 / OLED 刷新）
typedef void (*state_change_cb_t)(void);
void app_state_set_change_cb(state_change_cb_t cb);
