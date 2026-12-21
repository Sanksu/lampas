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
#define ROT_START_DEG           16.0f   // 静止起步首格破静摩擦阈值（防轻触/搭手误触发）
#define ROT_STEP_DEG            12.0f   // 连续旋转每 12° 输出 1 格（配合主板速度自适应步进与平滑插值）
#define ROT_ACTIVE_MS           400     // 末格后 400ms 内保持连续旋转态（12°/格），停转后恢复 16° 起步
#define ROT_SUPPRESS_MS         500     // 翻面/立边后抑制误旋转
// 姿态倾角单调分区（az 从竖直到平放）：ROT_TILT_MAX_AZ(0.72) < FLICK_ENTER_AZ(0.82) < ROT_FLAT_MIN_AZ(0.85) < FLICK_RETURN_AZ(0.90)
#define ROT_FLAT_MIN_AZ         FACE_MAIN_THRESH_G // 平放旋转窗口（与大面判定同源，消除 0.80..0.85 缝隙与掀边重叠）
#define ROT_TILT_MAX_AZ         0.72f   // 捏起倾斜旋转窗口（~43.9° 以上，与平转留足 0.13 迟滞死区）
#define FLICK_ENTER_AZ          0.82f   // 单手掀边判定：低通 az < 0.82 (~35° 倾角即可进入，敲桌/平转绝不到)
#define FLICK_RETURN_AZ         0.90f   // 掀边回平判定：低通 az >= 0.90 (~26° 以内回稳，留足 0.08 迟滞带)
#define FLICK_CANCEL_AZ         0.12f   // 低通 az <= 0.12 (~83° 接近垂直，属翻面意图而非掀边)，取消掀边
#define FLICK_MIN_MS            60      // 最短掀边时长（支持利落快掀，同时结合低通滤除 20ms 敲桌震动）
#define FLICK_MAX_MS            900     // 最长掀边时长（超过 0.9s 视为拿在手里而非掀边）
#define FLICK_SETTLE_MS         60      // 回平后须平放静止 60ms 才确认触发，彻底杜绝翻面空中加速误判
#define FLICK_SETTLE_MAX_GYRO   60.0f   // 落稳判定角速度上限（允许硬壳落桌微颤，拦截翻面 150~400dps 旋转）
#define FLICK_COOLDOWN_MS       400     // 掀边触发后冷却，防回弹连发
#define SHAKE_DELTA_G           0.65f   // 倒扣摇晃合加速度偏差阈值
#define SHAKE_REARM_G           0.25f   // 摇晃迟滞复位阈值
#define SHAKE_WINDOW_MS         1200    // 3 次摇晃脉冲窗口
#define SHAKE_MIN_GAP_MS        80      // 两次摇晃脉冲最小间隔
#define SHAKE_REQUIRED_PEAKS    3
#define ACTIVITY_GYRO_DPS       12.0f   // 判定活跃的最小角速度
#define ACTIVITY_ACC_DELTA_G    0.15f   // 判定活跃的最小加速度变化
// 陀螺仪静止在线零偏自校准（ZUPT）参数
#define BIAS_MAX_ABS_DPS        15.0f   // 首次允许学习的芯片零偏上限（兼作最终限幅）
#define BIAS_DRIFT_MAX_DPS      4.0f    // 已收敛后允许缓慢温漂跟踪的偏差窗口（防止匀速慢拧被误学成零偏）
#define BIAS_STILL_SPAN_DPS     2.0f    // 静止窗内三轴角速度峰峰值上限
#define BIAS_STILL_ACC_DELTA_G  0.05f   // 静止窗内 |amag - 1g| 上限
#define BIAS_STILL_ACC_SPAN_G   0.04f   // 静止窗内合加速度峰峰值上限
#define BIAS_STILL_WIN_MS       600     // 静止窗时长（ms）
#define BIAS_STILL_MIN_SAMPLES  20      // 静止窗最少样本数（防稀疏长间隔跳帧误学习）
#define BIAS_EMA_ALPHA          0.20f   // 已收敛后的慢速温漂跟踪系数（每 600ms 静止窗）

static float clampf_sym(float v, float lim)
{
    if (v >  lim) return  lim;
    if (v < -lim) return -lim;
    return v;
}

static void update_gyro_bias(cube_gesture_t *g, const cube_sample_t *s, float amag, float acc_delta)
{
    bool acc_ok = (acc_delta <= BIAS_STILL_ACC_DELTA_G);
    bool range_ok;
    if (!g->bias_ready) {
        range_ok = (fabsf(s->gx) <= BIAS_MAX_ABS_DPS
                    && fabsf(s->gy) <= BIAS_MAX_ABS_DPS
                    && fabsf(s->gz) <= BIAS_MAX_ABS_DPS);
    } else {
        range_ok = (fabsf(s->gx - g->gx_bias) <= BIAS_DRIFT_MAX_DPS
                    && fabsf(s->gy - g->gy_bias) <= BIAS_DRIFT_MAX_DPS
                    && fabsf(s->gz - g->gz_bias) <= BIAS_DRIFT_MAX_DPS);
    }
    if (!acc_ok || !range_ok) {
        g->still_cnt = 0;
        return;
    }

    if (g->still_cnt == 0) {
        g->still_since_ms = s->now_ms;
        g->still_sum_gx = g->still_min_gx = g->still_max_gx = s->gx;
        g->still_sum_gy = g->still_min_gy = g->still_max_gy = s->gy;
        g->still_sum_gz = g->still_min_gz = g->still_max_gz = s->gz;
        g->still_min_amag = g->still_max_amag = amag;
        g->still_cnt = 1;
        return;
    }

    if (s->gx < g->still_min_gx) g->still_min_gx = s->gx;
    if (s->gx > g->still_max_gx) g->still_max_gx = s->gx;
    if (s->gy < g->still_min_gy) g->still_min_gy = s->gy;
    if (s->gy > g->still_max_gy) g->still_max_gy = s->gy;
    if (s->gz < g->still_min_gz) g->still_min_gz = s->gz;
    if (s->gz > g->still_max_gz) g->still_max_gz = s->gz;
    if (amag < g->still_min_amag) g->still_min_amag = amag;
    if (amag > g->still_max_amag) g->still_max_amag = amag;

    bool span_ok = ((g->still_max_gx - g->still_min_gx) <= BIAS_STILL_SPAN_DPS
                    && (g->still_max_gy - g->still_min_gy) <= BIAS_STILL_SPAN_DPS
                    && (g->still_max_gz - g->still_min_gz) <= BIAS_STILL_SPAN_DPS
                    && (g->still_max_amag - g->still_min_amag) <= BIAS_STILL_ACC_SPAN_G);
    if (!span_ok) {
        g->still_cnt = 0;
        return;
    }

    g->still_sum_gx += s->gx;
    g->still_sum_gy += s->gy;
    g->still_sum_gz += s->gz;
    g->still_cnt++;

    if (g->still_cnt >= BIAS_STILL_MIN_SAMPLES
        && (s->now_ms - g->still_since_ms) >= BIAS_STILL_WIN_MS) {
        float inv = 1.0f / (float)g->still_cnt;
        float mx = g->still_sum_gx * inv;
        float my = g->still_sum_gy * inv;
        float mz = g->still_sum_gz * inv;
        if (!g->bias_ready) {
            g->gx_bias = mx;
            g->gy_bias = my;
            g->gz_bias = mz;
            g->bias_ready = true;
        } else {
            g->gx_bias += BIAS_EMA_ALPHA * (mx - g->gx_bias);
            g->gy_bias += BIAS_EMA_ALPHA * (my - g->gy_bias);
            g->gz_bias += BIAS_EMA_ALPHA * (mz - g->gz_bias);
        }
        g->gx_bias = clampf_sym(g->gx_bias, BIAS_MAX_ABS_DPS);
        g->gy_bias = clampf_sym(g->gy_bias, BIAS_MAX_ABS_DPS);
        g->gz_bias = clampf_sym(g->gz_bias, BIAS_MAX_ABS_DPS);
        g->still_cnt = 0;
    }
}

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

    // 刚从休眠恢复（采样间隔 > 500ms）：重同步低通基线、清零残留旋转积分与静止窗（保留既有零偏估计），首帧不积分休眠空窗
    if (raw_dt_ms > 500) {
        g->ax_lpf = s->ax;
        g->ay_lpf = s->ay;
        g->az_lpf = s->az;
        g->rot_accum_deg = 0.0f;
        g->rot_has_prev_gz = false;
        g->rot_active_until = 0;
        g->rot_last_move_ms = s->now_ms;
        g->still_cnt = 0;
        if (g->stable_face == CUBE_FACE_TOP && s->az >= FLICK_ENTER_AZ) {
            g->flick_state = 0u;
        } else if (g->stable_face == CUBE_FACE_TOP && s->az > FLICK_CANCEL_AZ) {
            // 休眠中直接掀边唤醒：首帧已倾斜 35°~85°，直接承接态 1（若实为翻面会在态 3 被拦截）
            g->flick_state = 1u;
            g->flick_start_ms = s->now_ms - 30;
        } else {
            g->flick_state = 2u;
        }
        g->flick_settle_since = 0;
        dt_ms = 0;
    }

    float amag = sqrtf(s->ax * s->ax + s->ay * s->ay + s->az * s->az);
    float acc_delta = fabsf(amag - 1.0f);
    update_gyro_bias(g, s, amag, acc_delta);

    // 统一使用扣除在线零偏后的角速度（兼顾顺/逆对称性、休眠空闲判定与温漂鲁棒性）
    float gx = s->gx - g->gx_bias;
    float gy = s->gy - g->gy_bias;
    float gz = s->gz - g->gz_bias;

    float gmax = fmaxf(fabsf(gx), fmaxf(fabsf(gy), fabsf(gz)));
    if (gmax > ACTIVITY_GYRO_DPS || acc_delta > ACTIVITY_ACC_DELTA_G) {
        g->last_activity_ms = s->now_ms;
    }

    // 低通滤波（alpha=0.25 @ 100Hz，时间常数 ~35ms）：彻底滤除敲桌子等 5~20ms 瞬态震动
    g->ax_lpf += 0.25f * (s->ax - g->ax_lpf);
    g->ay_lpf += 0.25f * (s->ay - g->ay_lpf);
    g->az_lpf += 0.25f * (s->az - g->az_lpf);

    // 1) 单手掀边一下四态状态机（0=平放就绪, 1=已掀边等待回平, 2=已取消等落稳复位, 3=回平待落稳确认）
    //    全部基于低通 az_lpf 判断倾角（免疫松手自由落体与硬壳落桌碰撞的单帧负尖峰），
    //    配合 60ms 静态落稳确认，做到轻掀好触发、翻面开关零误判。
    bool flat_still = (g->az_lpf >= FLICK_RETURN_AZ
                       && gmax <= FLICK_SETTLE_MAX_GYRO);
    if (g->stable_face != CUBE_FACE_TOP || s->now_ms < g->rot_suppress_until) {
        g->flick_state = flat_still ? 0u : 2u;
        g->flick_settle_since = 0;
    } else if (g->flick_state == 0u) {
        if (g->az_lpf <= FLICK_CANCEL_AZ) {
            g->flick_state = 2u;
        } else if (s->now_ms >= g->flick_cooldown_until
                   && g->az_lpf < FLICK_ENTER_AZ) {
            g->flick_state = 1u;
            g->flick_start_ms = s->now_ms;
            g->flick_settle_since = 0;
        }
    } else if (g->flick_state == 1u) {
        int64_t elapsed = s->now_ms - g->flick_start_ms;
        if (g->az_lpf <= FLICK_CANCEL_AZ || elapsed > FLICK_MAX_MS) {
            // 翻过 ~85° 准备翻面关灯，或长拿超过 0.9s -> 锁死到态 2，必须平放静止后才能重新就绪
            g->flick_state = 2u;
            g->flick_settle_since = 0;
        } else if (g->az_lpf >= FLICK_RETURN_AZ) {
            if (elapsed >= FLICK_MIN_MS) {
                // 不在空中/高速旋转中立刻触发，进入态 3 等待 60ms 平放落稳确认
                g->flick_state = 3u;
                g->flick_settle_since = flat_still ? s->now_ms : 0;
            } else {
                g->flick_state = 0u;
            }
        }
    } else if (g->flick_state == 3u) {
        int64_t elapsed = s->now_ms - g->flick_start_ms;
        if (g->az_lpf < FLICK_ENTER_AZ || elapsed > (FLICK_MAX_MS + 350)) {
            // 实际仍在翻面或再次抬起/超时未落稳 -> 取消本次掀边
            g->flick_state = 2u;
            g->flick_settle_since = 0;
        } else if (flat_still) {
            if (g->flick_settle_since == 0) {
                g->flick_settle_since = s->now_ms;
            } else if ((s->now_ms - g->flick_settle_since) >= FLICK_SETTLE_MS) {
                g->flick_state = 0u;
                g->flick_settle_since = 0;
                g->flick_cooldown_until = s->now_ms + FLICK_COOLDOWN_MS;
                g->rot_suppress_until = s->now_ms + 300;
                g->rot_accum_deg = 0.0f;
                g->rot_has_prev_gz = false;
                g->rot_active_until = 0;
                out->cmd = BLE_REMOTE_EVT_EDGE_FLICK;
                out->arg = 0;
                return true;
            }
        } else {
            // 刚落桌短暂微弹时重置静止计时，待彻底落稳 60ms 后再触发
            g->flick_settle_since = 0;
        }
    } else {
        // 态 2：必须回到正面平放且静止才解除锁定，杜绝翻面/倾斜调色温途中二次误入掀边
        if (flat_still) {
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
    //    大面正/反仅校验俯仰与横滚角速度 (gx/gy)，允许平放桌面旋转调光或落桌沿 Z 轴微旋滑行，
    //    避免翻面落桌后因桌面水平微旋延迟或阻塞 FLIP_DOWN / FLIP_UP。
    cube_face_t cur_face = detect_face(s->ax, s->ay, s->az);
    bool is_main = (cur_face == CUBE_FACE_TOP || cur_face == CUBE_FACE_BOTTOM);
    float tilt_gyro = fmaxf(fabsf(gx), fabsf(gy));
    bool still_ok = is_main ? (tilt_gyro <= FACE_MAIN_MAX_GYRO_DPS)
                            : (gmax <= FACE_EDGE_MAX_GYRO_DPS);
    if (cur_face != g->cand_face || !still_ok) {
        g->cand_face = still_ok ? cur_face : CUBE_FACE_NONE;
        g->cand_since_ms = s->now_ms;
    } else if (cur_face != CUBE_FACE_NONE && cur_face != g->stable_face) {
        int64_t need_ms = is_main ? FACE_DEBOUNCE_MAIN_MS : FACE_DEBOUNCE_EDGE_MS;
        if ((s->now_ms - g->cand_since_ms) >= need_ms) {
            g->stable_face = cur_face;
            g->flick_state = 0;
            g->flick_settle_since = 0;
            g->rot_accum_deg = 0.0f;
            g->rot_has_prev_gz = false;
            g->rot_active_until = 0;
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
        g->rot_has_prev_gz = false;
        return false;
    }

    bool flat_top = (s->az > ROT_FLAT_MIN_AZ);
    bool tilted   = (fabsf(s->az) < ROT_TILT_MAX_AZ);
    if (!flat_top && !tilted) {
        g->rot_accum_deg = 0.0f;
        g->rot_has_prev_gz = false;
        return false;
    }

    bool want_warm = tilted;
    if (want_warm != g->rot_mode_warm) {
        g->rot_mode_warm = want_warm;
        g->rot_accum_deg = 0.0f;
        g->rot_has_prev_gz = false;
        g->rot_active_until = 0;
        return false; // 模式切换首帧仅重置基准，避免把静止/过渡期 dt 计入新模式
    }

    // 仅在绕大面法向 Z 轴旋转为主、非大幅翻滚时积分（倾斜态适当放宽比例更易触发）
    float axis_ratio = want_warm ? 1.1f : 1.5f;
    if (fabsf(gz) >= ROT_DEADBAND_DPS
        && fabsf(gz) > fabsf(gx) * axis_ratio
        && fabsf(gz) > fabsf(gy) * axis_ratio) {
        // 停转超 400ms 后残留的零星角度清零，避免陈旧残角叠加造成轻触误触发
        if ((s->now_ms - g->rot_last_move_ms) > ROT_ACTIVE_MS) {
            g->rot_accum_deg = 0.0f;
            g->rot_has_prev_gz = false;
        }
        g->rot_last_move_ms = s->now_ms;
        // 桌面视角顺时针旋转对应 -gz（右手定则 +Z 朝上），故取 -gz 使顺时针为正
        float cur_w = -gz;
        // 反向旋转时立即清零残留积分，消除反向滞后手感
        if ((cur_w > 0.0f && g->rot_accum_deg < 0.0f)
            || (cur_w < 0.0f && g->rot_accum_deg > 0.0f)) {
            g->rot_accum_deg = 0.0f;
            g->rot_has_prev_gz = false;
        }
        // 连续同向旋转使用梯形积分降低线性加减速截断误差；起步/反向首帧按当前帧积分
        float prev_w = -g->rot_prev_gz;
        bool same_dir = g->rot_has_prev_gz
                        && ((cur_w > 0.0f && prev_w > 0.0f)
                            || (cur_w < 0.0f && prev_w < 0.0f));
        float eff_w = same_dir ? (0.5f * (prev_w + cur_w)) : cur_w;
        float delta_deg = eff_w * ((float)dt_ms * 0.001f);
        g->rot_prev_gz = gz;
        g->rot_has_prev_gz = true;
        g->rot_accum_deg += delta_deg;

        // 静止起步需跨过 ROT_START_DEG (16°) 破静摩擦，进入连续旋转窗后按 ROT_STEP_DEG (12°) 输出
        bool active = (s->now_ms < g->rot_active_until);
        float first_thresh = active ? ROT_STEP_DEG : ROT_START_DEG;
        float mag = fabsf(g->rot_accum_deg);
        if (mag >= first_thresh) {
            float sign = (g->rot_accum_deg > 0.0f) ? 1.0f : -1.0f;
            int total = 1 + (int)((mag - first_thresh) / ROT_STEP_DEG);
            if (total > 10) total = 10;
            g->rot_accum_deg -= sign * (first_thresh + (float)(total - 1) * ROT_STEP_DEG);
            g->rot_active_until = s->now_ms + ROT_ACTIVE_MS;
            if (want_warm) {
                g->flick_state = 2u; // 已进入倾斜调色温旋转 -> 锁到态 2 等放平解锁，绝不误切路
                if (g->stable_face == CUBE_FACE_BOTTOM) {
                    g->stable_face = CUBE_FACE_TOP;
                }
            } else if (sign > 0.0f && g->stable_face == CUBE_FACE_BOTTOM) {
                // 背面翻正后不足 300ms 即顺时针调亮（主板会自动开灯），同步基准面为正面，
                // 保证调完光立刻倒扣时 cur_face(BOTTOM) != stable_face(TOP)，可靠触发 FLIP_DOWN。
                g->stable_face = CUBE_FACE_TOP;
            }
            out->cmd = want_warm ? BLE_REMOTE_EVT_TILT_ROT : BLE_REMOTE_EVT_FLAT_ROT;
            out->arg = (int8_t)((sign > 0.0f) ? total : -total);
            return true;
        }
    } else {
        g->rot_has_prev_gz = false;
    }

    return false;
}
