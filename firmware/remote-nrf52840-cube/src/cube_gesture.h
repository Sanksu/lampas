// cube_gesture.h — 扁方块台灯遥控手势状态机（纯 C11，零 Zephyr 依赖，支持 PC 主机测试）
//
// 动作映射（对接 main/ble_remote_proto.h 物理事件码，网页可自定义动作）：
//   1. 大正面朝上 / 倒扣背面（稳定 300ms）          -> FLIP_UP / FLIP_DOWN (开灯 / 关灯)
//   2. 正面平放顺/逆时针旋转（起步 16° 破静摩擦，连续每 12° 一格） -> FLAT_ROT (±delta，默认调选中路亮度)
//   3. 捏起倾斜旋转（起步 16° 破静摩擦，连续每 12° 一格）          -> TILT_ROT (±delta，默认调冷暖色温)
//   4. 单手掀边一下（正面翘起 ~45°~80° 并在 0.9s 内放平）-> EDGE_FLICK (0x24，默认切换单路 Y <-> W)
//   5. 4 条窄边立放（稳定 600ms，网页默认关闭）     -> EDGE_STAND (0..3)
//   6. 倒扣状态快速摇晃 3 下                       -> PAIR (触发配对广播)
//   （外加 main.c 中 P0.06 按键：短按 -> BTN_CLICK 切单/双路；双击 -> BTN_DBLCLICK 切预设；长按 5s -> PAIR）
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    CUBE_FACE_NONE = 0,
    CUBE_FACE_TOP,      // +Z 朝上（大正面）
    CUBE_FACE_BOTTOM,   // -Z 朝上（大背面/倒扣）
    CUBE_FACE_EDGE_0,   // +X 朝上（窄边 0 -> 预设 0）
    CUBE_FACE_EDGE_1,   // -X 朝上（窄边 1 -> 预设 1）
    CUBE_FACE_EDGE_2,   // +Y 朝上（窄边 2 -> 预设 2）
    CUBE_FACE_EDGE_3,   // -Y 朝上（窄边 3 -> 预设 3）
} cube_face_t;

typedef struct {
    float   ax, ay, az;     // 加速度 (g)
    float   gx, gy, gz;     // 角速度 (dps)
    bool    single_tap;     // 保留字段（当前由单手掀边替代，不再依赖敲击）
    int64_t now_ms;         // 单调毫秒时间戳
} cube_sample_t;

typedef struct {
    uint8_t cmd;            // ble_remote_cmd_t
    int8_t  arg;
} cube_action_t;

typedef struct {
    bool        inited;
    int64_t     last_ms;
    cube_face_t stable_face;        // 当前已确认的稳定面
    cube_face_t cand_face;          // 正在防抖计时的候选面
    int64_t     cand_since_ms;
    float       rot_accum_deg;      // 旋转角度积分器（度）
    float       rot_prev_gz;        // 上一有效旋转帧的去偏 gz（dps，用于梯形积分）
    bool        rot_has_prev_gz;    // rot_prev_gz 是否有效
    bool        rot_mode_warm;      // false=平放, true=倾斜
    int64_t     rot_active_until;   // 连续旋转活跃窗口截止时间（窗口内 12°/格，超时恢复 16° 起步）
    int64_t     rot_last_move_ms;   // 最近一次有效旋转采样时刻（停转超 400ms 清零残留积分）
    int64_t     rot_suppress_until; // 面切换/掀边后的旋转抑制截止时间
    uint8_t     flick_state;        // 0=平放就绪, 1=已掀边等待回平, 2=已取消等落稳复位, 3=已回平待落稳确认
    int64_t     flick_start_ms;     // 掀边开始时刻
    int64_t     flick_settle_since; // 态 3 回平落稳计时起点
    int64_t     flick_cooldown_until;// 掀边触发后防连发冷却
    float       ax_lpf, ay_lpf, az_lpf; // 三轴加速度低通滤波（滤除桌面敲击瞬态震动）
    // 陀螺仪静止在线零偏自校准（ZUPT：消除贴片焊接应力零偏与缓慢温漂）
    float       gx_bias, gy_bias, gz_bias;
    bool        bias_ready;         // 是否已完成首次静止窗收敛
    int64_t     still_since_ms;     // 当前静止窗起始时刻
    int         still_cnt;          // 静止窗累计样本数
    float       still_sum_gx, still_sum_gy, still_sum_gz;
    float       still_min_gx, still_max_gx;
    float       still_min_gy, still_max_gy;
    float       still_min_gz, still_max_gz;
    float       still_min_amag, still_max_amag;
    int         shake_peaks;        // 倒扣摇晃计数
    int64_t     shake_last_ms;      // 上次摇晃峰值时间
    bool        shake_armed;        // 迟滞防连计
    int64_t     last_activity_ms;   // 最近一次明显运动时间（用于判定进入休眠）
} cube_gesture_t;

void cube_gesture_init(cube_gesture_t *g);

// 输入一帧 IMU 采样；若识别出控制动作则填充 *out 并返回 true
bool cube_gesture_update(cube_gesture_t *g, const cube_sample_t *s, cube_action_t *out);

// 距离最近一次明显运动已静止的毫秒数（供主循环决定何时让 MCU 进入低功耗）
int64_t cube_gesture_idle_ms(const cube_gesture_t *g, int64_t now_ms);
