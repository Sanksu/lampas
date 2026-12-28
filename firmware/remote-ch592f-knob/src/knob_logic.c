// knob_logic.c — CH592F 无线 EC11 旋钮纯 C11 交互状态机实现
#include "knob_logic.h"
#include "ble_remote_proto.h"
#include <string.h>

// 标准 Gray 码正交解码查表：索引 = (prev_ab << 2) | cur_ab
// 顺时针（00 -> 01 -> 11 -> 10 -> 00）为 +1，逆时针为 -1，非法跳变为 0
static const int8_t QUAD_LUT[16] = {
     0, +1, -1,  0,
    -1,  0,  0, +1,
    +1,  0,  0, -1,
     0, -1, +1,  0
};

static int8_t clamp_delta(int v)
{
    if (v >  KNOB_MAX_DELTA) return  KNOB_MAX_DELTA;
    if (v < -KNOB_MAX_DELTA) return -KNOB_MAX_DELTA;
    return (int8_t)v;
}

void knob_logic_init(knob_logic_t *k, uint8_t init_ab, int64_t now_ms)
{
    if (!k) return;
    memset(k, 0, sizeof(*k));
    k->inited = true;
    k->prev_ab = (uint8_t)(init_ab & 0x03u);
    k->last_activity_ms = now_ms;
}

void knob_logic_on_step(knob_logic_t *k, int8_t delta, int64_t now_ms)
{
    if (!k || delta == 0) return;
    if (!k->inited) knob_logic_init(k, 0, now_ms);
    k->last_activity_ms = now_ms;

    if (k->btn_pressed) {
        k->btn_rotated = true;
        if (k->press_rot_accum == 0) k->press_rot_window_ms = now_ms;
        k->press_rot_accum += delta;
    } else {
        if (k->rot_accum == 0) k->rot_window_start_ms = now_ms;
        k->rot_accum += delta;
    }
}

void knob_logic_on_ab(knob_logic_t *k, uint8_t ab, int64_t now_ms)
{
    if (!k) return;
    ab &= 0x03u;
    if (!k->inited) {
        knob_logic_init(k, ab, now_ms);
        return;
    }
    if (ab == k->prev_ab) return;

    int8_t q = QUAD_LUT[(k->prev_ab << 2) | ab];
    k->prev_ab = ab;
    if (q == 0) return;

    k->last_activity_ms = now_ms;
    k->q_accum += q;
    if (k->q_accum >= 4) {
        k->q_accum = 0;
        knob_logic_on_step(k, +1, now_ms);
    } else if (k->q_accum <= -4) {
        k->q_accum = 0;
        knob_logic_on_step(k, -1, now_ms);
    }
}

bool knob_logic_on_btn(knob_logic_t *k, bool pressed, int64_t now_ms, knob_action_t *out)
{
    if (!k || !out) return false;
    if (!k->inited) knob_logic_init(k, 0, now_ms);

    if (pressed == k->btn_pressed) return false;
    k->btn_pressed = pressed;
    k->last_activity_ms = now_ms;

    if (pressed) {
        k->btn_down_ms = now_ms;
        k->btn_rotated = false;
        k->btn_pair_fired = false;
        return false;
    }

    // 释放边沿：若期间发生过按住旋转或已触发 5s 配对，不再重复发短/长按
    if (k->btn_rotated || k->btn_pair_fired) return false;

    int64_t held = now_ms - k->btn_down_ms;
    if (held < KNOB_DEBOUNCE_MIN_MS) return false;

    if (held >= KNOB_LONG_PRESS_MS) {
        out->cmd = BLE_REMOTE_CMD_LONG_PRESS;
        out->arg = 0;
        return true;
    }

    out->cmd = BLE_REMOTE_CMD_SHORT_PRESS;
    out->arg = 0;
    return true;
}

bool knob_logic_tick(knob_logic_t *k, int64_t now_ms, knob_action_t *out)
{
    if (!k || !out || !k->inited) return false;

    // 1) 超长按 5 秒配对（按住即触发，免去释放才知是否到位）
    if (k->btn_pressed && !k->btn_rotated && !k->btn_pair_fired) {
        if ((now_ms - k->btn_down_ms) >= KNOB_PAIR_HOLD_MS) {
            k->btn_pair_fired = true;
            k->last_activity_ms = now_ms;
            out->cmd = BLE_REMOTE_CMD_PAIR;
            out->arg = 0;
            return true;
        }
    }

    // 2) 45ms 聚合窗口到期：优先发出按住旋转，再发普通旋转（各自独立计时）
    if (k->press_rot_accum != 0 && (now_ms - k->press_rot_window_ms) >= KNOB_ROT_WINDOW_MS) {
        out->cmd = BLE_REMOTE_CMD_PRESS_ROTATE;
        out->arg = clamp_delta(k->press_rot_accum);
        k->press_rot_accum = 0;
        k->last_activity_ms = now_ms;
        return true;
    }

    if (k->rot_accum != 0 && (now_ms - k->rot_window_start_ms) >= KNOB_ROT_WINDOW_MS) {
        out->cmd = BLE_REMOTE_CMD_ROTATE;
        out->arg = clamp_delta(k->rot_accum);
        k->rot_accum = 0;
        k->last_activity_ms = now_ms;
        return true;
    }

    return false;
}

bool knob_logic_can_sleep(const knob_logic_t *k, int64_t now_ms)
{
    if (!k || !k->inited) return false;
    if (k->btn_pressed) return false;
    if (k->rot_accum != 0 || k->press_rot_accum != 0) return false;
    return (now_ms - k->last_activity_ms) >= KNOB_SLEEP_IDLE_MS;
}
