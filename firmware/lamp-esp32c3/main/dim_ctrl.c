// dim_ctrl.c — 感知空间平滑调光渐变引擎 + 速度自适应步进（纯 C11，零 IDF 依赖）
#include "dim_ctrl.h"
#include <math.h>
#include <string.h>

// ---------- 渐变参数 ----------
#define DIM_FOLLOW_TAU_S      0.060f   // 连续调光指数追随时间常数（~180ms 达 95%）
#define DIM_RAMP_ON_S         0.360f   // 开灯渐亮时长（0 -> >=8%）
#define DIM_RAMP_OFF_MIN_S    0.100f   // 低亮关灯最短渐灭时长（避免 1% 夜灯关灯迟滞）
#define DIM_RAMP_OFF_MAX_S    0.420f   // 正常/高亮关灯渐灭时长
#define DIM_RAMP_ON_MIN_PCT   8.0f     // 低于此值从 0 起亮直接走 FOLLOW，保证低档旋钮跟手
#define DIM_SNAP_EPS          0.08f    // 收敛吸附阈值（%）
#define DIM_CUTOFF_PCT        0.05f    // 低于此值彻底切断占空比为 0
#define DIM_TOE_LINEAR        0.04f    // 低端 4% 线性趾部，保证 1..100% 占空比严格单调递增

// ---------- 步进速度参数 ----------
#define STEP_PAUSE_RESET_MS   450      // 停顿超过 450ms 视为新一次微调，重置速度
#define STEP_MIN_DT_MS        20       // 单步最小时间间隔钳位，防 BLE 抖动过冲
#define STEP_BURST_WIN_S      0.080f   // 聚合多格首包（如 BLE 65ms 窗）估算速率基准
#define STEP_RATE_MAX_SPS     60.0f
#define STEP_EMA_ALPHA        0.55f

static float clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float ease_out_cubic(float t)
{
    float m = 1.0f - clampf(t, 0.0f, 1.0f);
    return 1.0f - m * m * m;
}

static float ease_inout_cubic(float t)
{
    t = clampf(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

uint32_t dim_pct_to_duty(float pct_f, uint32_t duty_min, uint32_t duty_max, float gamma)
{
    if (pct_f <= DIM_CUTOFF_PCT) return 0;
    if (duty_min > duty_max) duty_min = duty_max;
    if (pct_f <= 1.0f) return duty_min;
    if (pct_f >= 100.0f) return duty_max;

    float u = (pct_f - 1.0f) / 99.0f;
    float curve = DIM_TOE_LINEAR * u + (1.0f - DIM_TOE_LINEAR) * powf(u, gamma);
    uint32_t span = duty_max - duty_min;
    uint32_t duty = duty_min + (uint32_t)(curve * (float)span + 0.5f);
    if (duty > duty_max) duty = duty_max;
    return duty;
}

void dim_fader_init(dim_fader_t *f)
{
    if (!f) return;
    memset(f, 0, sizeof(*f));
}

void dim_fader_set_target(dim_fader_t *f, int idx, float target_pct)
{
    if (!f || idx < 0 || idx >= LAMP_COUNT) return;
    target_pct = clampf(target_pct, 0.0f, 100.0f);

    dim_fader_ch_t *c = &f->ch[idx];

    // 幂等保护：另一路变动触发全局 on_state_changed() 时，不打断本路进行中的过渡
    if (fabsf(target_pct - c->target_pct) < 1e-4f &&
        (c->mode != DIM_FADE_IDLE || fabsf(target_pct - c->cur_pct) < DIM_SNAP_EPS)) {
        return;
    }

    if (fabsf(target_pct - c->cur_pct) < DIM_SNAP_EPS) {
        c->cur_pct = target_pct;
        c->target_pct = target_pct;
        c->mode = DIM_FADE_IDLE;
        return;
    }

    if (target_pct <= 0.0f) {
        // 关灯渐灭：按当前亮度自适应时长（1~2% 夜灯 100ms 干脆收尾，50%+ 完整 420ms 柔灭）
        c->start_pct = c->cur_pct;
        c->target_pct = 0.0f;
        c->elapsed_s = 0.0f;
        float k = clampf((c->start_pct - 2.0f) / 48.0f, 0.0f, 1.0f);
        c->duration_s = DIM_RAMP_OFF_MIN_S + k * (DIM_RAMP_OFF_MAX_S - DIM_RAMP_OFF_MIN_S);
        c->mode = DIM_FADE_RAMP_OFF;
    } else if (c->cur_pct <= DIM_CUTOFF_PCT && target_pct >= DIM_RAMP_ON_MIN_PCT) {
        // 熄灭态开灯到正常亮度：Ease-Out 渐亮
        c->start_pct = 0.0f;
        c->target_pct = target_pct;
        c->elapsed_s = 0.0f;
        c->duration_s = DIM_RAMP_ON_S;
        c->mode = DIM_FADE_RAMP_ON;
    } else {
        // 已点亮调光 / 从 0 拧到 1..7% 低档 / 渐亮途中改目标：无缝切入指数追随
        c->target_pct = target_pct;
        c->mode = DIM_FADE_FOLLOW;
    }
}

void dim_fader_sync_external(dim_fader_t *f, int idx, float cur_pct)
{
    if (!f || idx < 0 || idx >= LAMP_COUNT) return;
    cur_pct = clampf(cur_pct, 0.0f, 100.0f);
    dim_fader_ch_t *c = &f->ch[idx];
    c->cur_pct = cur_pct;
    c->start_pct = cur_pct;
    c->target_pct = cur_pct;
    c->elapsed_s = 0.0f;
    c->duration_s = 0.0f;
    c->mode = DIM_FADE_IDLE;
}

bool dim_fader_is_active(const dim_fader_t *f)
{
    if (!f) return false;
    for (int i = 0; i < LAMP_COUNT; i++) {
        if (f->ch[i].mode != DIM_FADE_IDLE) return true;
    }
    return false;
}

float dim_fader_current(const dim_fader_t *f, int idx)
{
    if (!f || idx < 0 || idx >= LAMP_COUNT) return 0.0f;
    return f->ch[idx].cur_pct;
}

bool dim_fader_tick(dim_fader_t *f, float dt_s)
{
    if (!f) return false;
    if (dt_s <= 0.0f) return dim_fader_is_active(f);
    if (dt_s > 0.20f) dt_s = 0.20f;

    bool any_active = false;
    for (int i = 0; i < LAMP_COUNT; i++) {
        dim_fader_ch_t *c = &f->ch[i];
        switch (c->mode) {
        case DIM_FADE_IDLE:
            break;

        case DIM_FADE_RAMP_ON:
        case DIM_FADE_RAMP_OFF: {
            c->elapsed_s += dt_s;
            if (c->duration_s <= 0.0f || c->elapsed_s >= c->duration_s) {
                c->cur_pct = c->target_pct;
                c->mode = DIM_FADE_IDLE;
            } else {
                float t = c->elapsed_s / c->duration_s;
                float p = (c->mode == DIM_FADE_RAMP_ON)
                              ? ease_out_cubic(t)
                              : ease_inout_cubic(t);
                c->cur_pct = c->start_pct + (c->target_pct - c->start_pct) * p;
                any_active = true;
            }
            break;
        }

        case DIM_FADE_FOLLOW: {
            float alpha = 1.0f - expf(-dt_s / DIM_FOLLOW_TAU_S);
            c->cur_pct += (c->target_pct - c->cur_pct) * alpha;
            if (fabsf(c->target_pct - c->cur_pct) < DIM_SNAP_EPS) {
                c->cur_pct = c->target_pct;
                c->mode = DIM_FADE_IDLE;
            } else {
                any_active = true;
            }
            break;
        }
        }
    }
    return any_active;
}

// ---------- 速度自适应步进器 ----------

void dim_stepper_init(dim_stepper_t *s)
{
    if (!s) return;
    memset(s, 0, sizeof(*s));
}

float dim_stepper_record(dim_stepper_t *s, int delta, int64_t now_ms)
{
    if (!s || delta == 0) return 0.0f;

    int8_t dir = (delta > 0) ? 1 : -1;
    int count = (delta > 0) ? delta : -delta;
    if (count > 20) count = 20;

    int64_t dt_ms = s->has_prev ? (now_ms - s->last_ms) : (STEP_PAUSE_RESET_MS + 1);
    if (!s->has_prev || dir != s->last_dir || dt_ms < 0 || dt_ms > STEP_PAUSE_RESET_MS) {
        // 首次旋转 / 停顿后起步 / 反向微调：单格按最细档起步，多格聚合首包按窗口估算
        if (count <= 1) {
            s->rate_sps = 1.5f;
        } else {
            float est = (float)count / STEP_BURST_WIN_S;
            s->rate_sps = clampf(est, 1.5f, 40.0f);
        }
    } else {
        int64_t clamped_ms = (dt_ms < STEP_MIN_DT_MS) ? STEP_MIN_DT_MS : dt_ms;
        float inst = (float)count / ((float)clamped_ms * 0.001f);
        inst = clampf(inst, 0.0f, STEP_RATE_MAX_SPS);
        s->rate_sps = STEP_EMA_ALPHA * inst + (1.0f - STEP_EMA_ALPHA) * s->rate_sps;
    }

    s->last_ms = now_ms;
    s->last_dir = dir;
    s->has_prev = true;
    return s->rate_sps;
}

int dim_stepper_apply(int cur_pct, int delta, float rate_sps)
{
    if (cur_pct < 0) cur_pct = 0;
    if (cur_pct > 100) cur_pct = 100;
    if (delta == 0) return cur_pct;

    int dir = (delta > 0) ? 1 : -1;
    int steps = (delta > 0) ? delta : -delta;
    if (steps > 20) steps = 20;

    for (int i = 0; i < steps; i++) {
        int step;
        if (rate_sps < 5.0f) {
            step = 1;
        } else if (rate_sps < 11.0f) {
            step = (cur_pct < 15) ? 2 : 3;
        } else if (rate_sps < 20.0f) {
            step = (cur_pct < 10) ? 3 : 5;
        } else {
            step = 7;
        }

        cur_pct += dir * step;
        if (cur_pct < 0) cur_pct = 0;
        if (cur_pct > 100) cur_pct = 100;
    }
    return cur_pct;
}

static int clamp_pct_i(int v)
{
    if (v < 0) return 0;
    if (v > 100) return 100;
    return v;
}

void dim_stepper_apply_dual(dim_stepper_t *s, int pct0, int pct1, int delta,
                            float rate_sps, int *out0, int *out1)
{
    pct0 = clamp_pct_i(pct0);
    pct1 = clamp_pct_i(pct1);
    if (!out0 || !out1) return;

    if (delta == 0) {
        *out0 = pct0;
        *out1 = pct1;
        return;
    }

    // 1) 两路均熄灭：正向同起步，反向保持 0
    if (pct0 == 0 && pct1 == 0) {
        int next = (delta > 0) ? dim_stepper_apply(0, delta, rate_sps) : 0;
        *out0 = next;
        *out1 = next;
        if (s) s->has_dual_ref = false;
        return;
    }

    // 2) 仅一路点亮：另一路保持 0（避免夜灯调亮时误带亮关闭通道）
    if (pct0 == 0 || pct1 == 0) {
        *out0 = (pct0 > 0) ? dim_stepper_apply(pct0, delta, rate_sps) : 0;
        *out1 = (pct1 > 0) ? dim_stepper_apply(pct1, delta, rate_sps) : 0;
        if (s) s->has_dual_ref = false;
        return;
    }

    // 3) 两路均点亮：锚定初始比例，按较亮路步进并等比例缩放较暗路，消除逐格取整漂移
    int ref0 = pct0;
    int ref1 = pct1;
    if (s) {
        if (s->has_dual_ref &&
            s->dual_last[0] == (uint8_t)pct0 &&
            s->dual_last[1] == (uint8_t)pct1) {
            ref0 = s->dual_ref[0];
            ref1 = s->dual_ref[1];
        } else {
            s->dual_ref[0] = (uint8_t)pct0;
            s->dual_ref[1] = (uint8_t)pct1;
            s->has_dual_ref = true;
        }
    }

    bool ch0_dom = (ref0 >= ref1);
    int cur_hi = ch0_dom ? pct0 : pct1;
    int ref_hi = ch0_dom ? ref0 : ref1;
    int ref_lo = ch0_dom ? ref1 : ref0;

    int next_hi = dim_stepper_apply(cur_hi, delta, rate_sps);
    int next_lo;
    if (next_hi == 0) {
        next_lo = 0;
    } else {
        float scaled = ((float)ref_lo * (float)next_hi) / (float)ref_hi;
        next_lo = (int)(scaled + 0.5f);
        if (next_lo < 1) next_lo = 1;     // 主路仍亮时保持辅路 >=1，不丢失色温比
        if (next_lo > 100) next_lo = 100;
    }

    int r0 = ch0_dom ? next_hi : next_lo;
    int r1 = ch0_dom ? next_lo : next_hi;
    *out0 = r0;
    *out1 = r1;

    if (s) {
        if (r0 == 0 && r1 == 0) {
            s->has_dual_ref = false;
        } else {
            s->dual_last[0] = (uint8_t)r0;
            s->dual_last[1] = (uint8_t)r1;
        }
    }
}

void dim_step_warm_shift(int y_pct, int w_pct, int delta, float rate_sps,
                         int *out_y, int *out_w)
{
    y_pct = clamp_pct_i(y_pct);
    w_pct = clamp_pct_i(w_pct);
    if (!out_y || !out_w) return;

    if (delta == 0) {
        *out_y = y_pct;
        *out_w = w_pct;
        return;
    }

    int steps = (delta > 0) ? delta : -delta;
    if (steps > 20) steps = 20;

    int per_step;
    if (rate_sps < 5.0f)       per_step = 1;
    else if (rate_sps < 11.0f) per_step = 2;
    else if (rate_sps < 20.0f) per_step = 4;
    else                       per_step = 6;

    int req = steps * per_step;
    if (delta > 0) {
        // 偏暖：Y+ W-，受限于 (100 - Y) 与 W，保证 Y+W 严格守恒
        int room_y = 100 - y_pct;
        int actual = req;
        if (actual > room_y) actual = room_y;
        if (actual > w_pct)  actual = w_pct;
        *out_y = y_pct + actual;
        *out_w = w_pct - actual;
    } else {
        // 偏冷：Y- W+，受限于 Y 与 (100 - W)，保证 Y+W 严格守恒
        int room_w = 100 - w_pct;
        int actual = req;
        if (actual > y_pct)  actual = y_pct;
        if (actual > room_w) actual = room_w;
        *out_y = y_pct - actual;
        *out_w = w_pct + actual;
    }
}
