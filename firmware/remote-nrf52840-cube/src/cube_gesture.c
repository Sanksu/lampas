// cube_gesture.c — 扁方块台灯遥控手势状态机实现（纯 C11，零外部依赖）
#include "cube_gesture.h"
#include "ble_remote_proto.h"
#include <math.h>
#include <string.h>

// 参数常量（A+B 正交交互：翻面开关 / 平转调亮 / 倾转调色温 / 单手掀边切路，0% 敲桌误触）
#define FACE_MAIN_THRESH_G      0.85f   // 大面正/反判定阈值
#define FACE_EDGE_THRESH_G      0.92f   // 窄边立放判定阈值（必须真正竖直立稳，防斜拿误触）
#define FACE_MAIN_MAX_GYRO_DPS  45.0f   // 翻面落地基本静止判定
#define FACE_EDGE_MAX_GYRO_DPS  15.0f   // 窄边立稳静止判定（转动/捏起调色温时绝不误触发）
#define FACE_DEBOUNCE_MAIN_MS   300     // 大面翻转防抖时间
#define FACE_DEBOUNCE_EDGE_MS   600     // 窄边立放防抖时间（需明显立稳半秒以上）
#define ROT_DEADBAND_DPS        12.0f   // 过滤零偏与微颤，同时支持慢速细腻调光
#define ROT_STEP_DEG            18.0f   // 每旋转 18° 输出 1 格
#define ROT_SUPPRESS_MS         500     // 翻面/立边后抑制误旋转
#define FLICK_ENTER_AZ          0.76f   // 单手掀边判定：低通 az < 0.76 (~40° 倾角，敲桌/平转绝不到)
#define FLICK_RETURN_AZ         0.86f   // 掀边回平判定：低通 az > 0.86 (~30° 以内回稳)
#define FLICK_CANCEL_AZ        -0.20f   // 掀过头超过 ~101°（进入翻面关灯流程），取消掀边
#define FLICK_MIN_MS            100     // 最短掀边时长（滤除任何 20~60ms 桌面冲击瞬态）
#define FLICK_MAX_MS            900     // 最长掀边时长（超过 0.9s 视为拿在手里而非掀边）
#define FLICK_COOLDOWN_MS       450     // 掀边触发后冷却，防回弹连发
#define SHAKE_DELTA_G           0.65f   // 倒扣摇晃合加速度偏差阈值
#define SHAKE_REARM_G           0.25f   // 摇晃迟滞复位阈值
#define SHAKE_WINDOW_MS         1200    // 3 次摇晃脉冲窗口
#define SHAKE_MIN_GAP_MS        80      // 两次摇晃脉冲最小间隔
#define SHAKE_REQUIRED_PEAKS    3
#define ACTIVITY_GYRO_DPS       12.0f   // 判定活跃的最小角速度
#define ACTIVITY_ACC_DELTA_G    0.15f   // 判定活跃的最小加速度变化

static cube_face_t detect_face(float ax, float ay, float az)
{
    if (az >  FACE_MAIN_THRESH_G) return CUBE_FACE_TOP;
    if (az < -FACE_MAIN_THRESH_G) return CUBE_FACE_BOTTOM;
    if (ax >  FACE_EDGE_THRESH_G) return CUBE_FACE_EDGE_0;
    if (ax < -FACE_EDGE_THRESH_G) return CUBE_FACE_EDGE_1;
    if (ay >  FACE_EDGE_THRESH_G) return CUBE_FACE_EDGE_2;
    if (ay < -FACE_EDGE_THRESH_G) return CUBE_FACE_EDGE_3;
    return CUBE_FACE_NONE;
}

void cube_gesture_init(cube_gesture_t *g)
{
    memset(g, 0, sizeof(*g));
    g->shake_armed = true;
}

int64_t cube_gesture_idle_ms(const cube_gesture_t *g, int64_t now_ms)
{
    if (!g->inited || now_ms <= g->last_activity_ms) return 0;
    return now_ms - g->last_activity_ms;
}

bool cube_gesture_update(cube_gesture_t *g, const cube_sample_t *s, cube_action_t *out)
{
    if (!g || !s || !out) return false;

    if (!g->inited) {
        g->inited = true;
        g->last_ms = s->now_ms;
        g->last_activity_ms = s->now_ms;
        // 上电首帧直接记录当前朝向，不触发误开关灯
        g->stable_face = detect_face(s->ax, s->ay, s->az);
        g->cand_face = g->stable_face;
        g->cand_since_ms = s->now_ms;
        g->ax_lpf = s->ax;
        g->ay_lpf = s->ay;
        g->az_lpf = s->az;
        return false;
    }

    int64_t raw_dt_ms = s->now_ms - g->last_ms;
    g->last_ms = s->now_ms;
    int64_t dt_ms = raw_dt_ms;
    if (dt_ms < 0) dt_ms = 0;
    if (dt_ms > 200) dt_ms = 200;   // 防止休眠唤醒首帧积分跳变

    // 刚从休眠恢复（采样间隔 > 500ms）：重同步低通基线并清零残留旋转积分
    if (raw_dt_ms > 500) {
        g->ax_lpf = s->ax;
        g->ay_lpf = s->ay;
        g->az_lpf = s->az;
        g->rot_accum_deg = 0.0f;
        g->flick_state = (s->az >= FLICK_RETURN_AZ) ? 0u : 2u;
    }

    float amag = sqrtf(s->ax * s->ax + s->ay * s->ay + s->az * s->az);
    float acc_delta = fabsf(amag - 1.0f);
    float gmax = fmaxf(fabsf(s->gx), fmaxf(fabsf(s->gy), fabsf(s->gz)));
    if (gmax > ACTIVITY_GYRO_DPS || acc_delta > ACTIVITY_ACC_DELTA_G) {
        g->last_activity_ms = s->now_ms;
    }

    // 低通滤波（alpha=0.25 @ 100Hz，时间常数 ~35ms）：彻底滤除敲桌子等 5~20ms 瞬态震动
    g->ax_lpf += 0.25f * (s->ax - g->ax_lpf);
    g->ay_lpf += 0.25f * (s->ay - g->ay_lpf);
    g->az_lpf += 0.25f * (s->az - g->az_lpf);

    // 1) 单手掀边一下三态状态机（0=平放就绪, 1=已掀边等待回平, 2=已取消等彻底放平再复位）
    //    与平放旋转(<15°)、敲桌面(<5°)、翻面关灯(>101°)、倾斜调色温(有 Z 旋转)完全正交，绝不打架！
    if (g->stable_face != CUBE_FACE_TOP || s->now_ms < g->rot_suppress_until) {
        g->flick_state = (g->az_lpf >= FLICK_RETURN_AZ) ? 0u : 2u;
    } else if (g->flick_state == 0u) {
        if (s->now_ms >= g->flick_cooldown_until
            && g->az_lpf < FLICK_ENTER_AZ
            && g->az_lpf > FLICK_CANCEL_AZ) {
            g->flick_state = 1u;
            g->flick_start_ms = s->now_ms;
        }
    } else if (g->flick_state == 1u) {
        int64_t elapsed = s->now_ms - g->flick_start_ms;
        if (g->az_lpf <= FLICK_CANCEL_AZ || elapsed > FLICK_MAX_MS) {
            // 翻过头准备倒扣关灯，或长拿超过 0.9s -> 锁死到态 2，必须放平后才能重新就绪
            g->flick_state = 2u;
        } else if (g->az_lpf >= FLICK_RETURN_AZ) {
            g->flick_state = 0u;
            if (elapsed >= FLICK_MIN_MS) {
                g->flick_cooldown_until = s->now_ms + FLICK_COOLDOWN_MS;
                g->rot_suppress_until = s->now_ms + 300;
                g->rot_accum_deg = 0.0f;
                out->cmd = BLE_REMOTE_EVT_DOUBLE_TAP;
                out->arg = 0;
                return true;
            }
        }
    } else {
        // 态 2：必须回到平放区才解除锁定，杜绝倾斜调色温/久拿后放下瞬间二次误入掀边
        if (g->az_lpf >= FLICK_RETURN_AZ) {
            g->flick_state = 0u;
        }
    }

    // 2) 倒扣状态快速摇晃 3 下 -> 触发零按键配对
    if (s->az < -0.50f) {
        if (g->shake_peaks > 0 && (s->now_ms - g->shake_last_ms) > SHAKE_WINDOW_MS) {
            g->shake_peaks = 0;
        }
        if (g->shake_armed && acc_delta > SHAKE_DELTA_G) {
            if (g->shake_peaks == 0 || (s->now_ms - g->shake_last_ms) >= SHAKE_MIN_GAP_MS) {
                g->shake_peaks++;
                g->shake_last_ms = s->now_ms;
                g->shake_armed = false;
                if (g->shake_peaks >= SHAKE_REQUIRED_PEAKS) {
                    g->shake_peaks = 0;
                    g->rot_suppress_until = s->now_ms + 800;
                    out->cmd = BLE_REMOTE_CMD_PAIR;
                    out->arg = 0;
                    return true;
                }
            }
        } else if (!g->shake_armed && acc_delta < SHAKE_REARM_G) {
            g->shake_armed = true;
        }
    } else {
        g->shake_peaks = 0;
        g->shake_armed = true;
    }

    // 3) 6 面姿态检测（翻面开关灯 / 4 条窄边直达预设 0..3，窄边要求静止立稳 600ms）
    cube_face_t cur_face = detect_face(s->ax, s->ay, s->az);
    bool is_main = (cur_face == CUBE_FACE_TOP || cur_face == CUBE_FACE_BOTTOM);
    bool still_ok = is_main ? (gmax <= FACE_MAIN_MAX_GYRO_DPS)
                            : (gmax <= FACE_EDGE_MAX_GYRO_DPS);
    if (cur_face != g->cand_face || !still_ok) {
        g->cand_face = still_ok ? cur_face : CUBE_FACE_NONE;
        g->cand_since_ms = s->now_ms;
    } else if (cur_face != CUBE_FACE_NONE && cur_face != g->stable_face) {
        int64_t need_ms = is_main ? FACE_DEBOUNCE_MAIN_MS : FACE_DEBOUNCE_EDGE_MS;
        if ((s->now_ms - g->cand_since_ms) >= need_ms) {
            g->stable_face = cur_face;
            g->flick_state = 0;
            g->rot_accum_deg = 0.0f;
            g->rot_suppress_until = s->now_ms + ROT_SUPPRESS_MS;

            if (cur_face == CUBE_FACE_TOP) {
                out->cmd = BLE_REMOTE_EVT_FLIP_UP;
                out->arg = 0;
                return true;
            }
            if (cur_face == CUBE_FACE_BOTTOM) {
                out->cmd = BLE_REMOTE_EVT_FLIP_DOWN;
                out->arg = 0;
                return true;
            }
            out->cmd = BLE_REMOTE_EVT_EDGE_STAND;
            out->arg = (int8_t)(cur_face - CUBE_FACE_EDGE_0);
            return true;
        }
    }

    // 4) 旋转调光 / 调色温（面切换/掀边回平抑制期内不积分）
    if (s->now_ms < g->rot_suppress_until || dt_ms == 0) {
        g->rot_accum_deg = 0.0f;
        return false;
    }

    bool flat_top = (s->az > 0.80f);
    bool tilted   = (fabsf(s->az) < 0.72f);
    if (!flat_top && !tilted) {
        g->rot_accum_deg = 0.0f;
        return false;
    }

    bool want_warm = tilted;
    if (want_warm != g->rot_mode_warm) {
        g->rot_mode_warm = want_warm;
        g->rot_accum_deg = 0.0f;
        return false; // 模式切换首帧仅重置基准，避免把静止/过渡期 dt 计入新模式
    }

    // 仅在绕大面法向 Z 轴旋转为主、非大幅翻滚时积分（倾斜态适当放宽比例更易触发）
    float axis_ratio = want_warm ? 1.1f : 1.5f;
    if (fabsf(s->gz) >= ROT_DEADBAND_DPS
        && fabsf(s->gz) > fabsf(s->gx) * axis_ratio
        && fabsf(s->gz) > fabsf(s->gy) * axis_ratio) {
        // 桌面视角顺时针旋转对应 -gz（右手定则 +Z 朝上），故取 -gz 使顺时针为正
        float delta_deg = (-s->gz) * ((float)dt_ms * 0.001f);
        // 反向旋转时立即清零残留积分，消除反向滞后手感
        if ((delta_deg > 0.0f && g->rot_accum_deg < 0.0f)
            || (delta_deg < 0.0f && g->rot_accum_deg > 0.0f)) {
            g->rot_accum_deg = 0.0f;
        }
        g->rot_accum_deg += delta_deg;

        int steps = (int)(g->rot_accum_deg / ROT_STEP_DEG);
        if (steps != 0) {
            if (steps > 10) steps = 10;
            if (steps < -10) steps = -10;
            g->rot_accum_deg -= (float)steps * ROT_STEP_DEG;
            if (want_warm) {
                g->flick_state = 2u; // 已进入倾斜调色温旋转 -> 锁到态 2 等放平解锁，绝不误切路
            }
            out->cmd = want_warm ? BLE_REMOTE_EVT_TILT_ROT : BLE_REMOTE_EVT_FLAT_ROT;
            out->arg = (int8_t)steps;
            return true;
        }
    }

    return false;
}
