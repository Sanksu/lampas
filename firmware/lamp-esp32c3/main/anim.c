// anim.c — 见 anim.h 的说明
#include "anim.h"
#include <math.h>

#define ANIM_TAU 6.2831853f

void anim_spring_init(anim_spring_t *s, float value, float f_hz, float zeta, float scale)
{
    s->value = s->target = value;
    s->vel = 0.f;
    s->f_hz = f_hz > 0.01f ? f_hz : 0.01f;
    s->zeta = zeta > 0.f ? zeta : 0.f;
    // 阈值 0.35px：残留小于 1/3 像素时人眼在 1bit 屏上看不出，再算就是白烧 CPU
    float sc = scale > 1e-6f ? scale : 1e-6f;
    s->eps = 0.35f / sc;
    s->rest = true;
}

void anim_spring_set(anim_spring_t *s, float target)
{
    if (target == s->target) return;
    s->target = target;
    s->rest = false;
}

void anim_spring_snap(anim_spring_t *s, float value)
{
    s->value = s->target = value;
    s->vel = 0.f;
    s->rest = true;
}

void anim_spring_update(anim_spring_t *s, float dt)
{
    if (dt <= 0.f || s->rest) return;

    float x = s->target;

    float w = ANIM_TAU * s->f_hz;
    float k1 = 2.f * s->zeta / w;          // 阻尼项系数
    float k2 = 1.f / (w * w);              // 刚度项系数

    // 显式积分在 k2 太小时会发散。按频率把这一帧切成若干子步，
    // 并给 k2 兜一个下界（h²/2 + h·k1/2 与 h·k1 的较大者）。
    int steps = (int)(dt * 240.f + 0.999f);
    if (steps < 1) steps = 1;
    float h = dt / (float)steps;
    float k2min = h * h * 0.5f + h * k1 * 0.5f;
    float k2floor = h * k1;
    if (k2min < k2floor) k2min = k2floor;
    if (k2 < k2min) k2 = k2min;

    float y = s->value;
    float v = s->vel;
    for (int i = 0; i < steps; i++) {
        y += h * v;
        v += h * (x - y - k1 * v) / k2;
    }
    s->value = y;
    s->vel = v;

    // 吸附：残差和速度都够小就锁死在目标上并休眠。
    // 不做这步的话阻尼尾巴会无限逼近，1bit 屏上就是持续闪烁。
    if (fabsf(y - x) < s->eps && fabsf(v) < s->eps * 8.f) {
        s->value = x;
        s->vel = 0.f;
        s->rest = true;
    }
}

float anim_remap(float t, float in0, float in1, float out0, float out1)
{
    if (in1 == in0) return out0;
    float p = (t - in0) / (in1 - in0);
    if (p < 0.f) p = 0.f;
    if (p > 1.f) p = 1.f;
    return out0 + (out1 - out0) * p;
}

static float bz1(float u, float p1, float p2)
{
    float m = 1.f - u;
    return 3.f * m * m * u * p1 + 3.f * m * u * u * p2 + u * u * u;
}

float anim_bezier(float x1, float y1, float x2, float y2, float t)
{
    if (t <= 0.f) return 0.f;
    if (t >= 1.f) return 1.f;

    // 贝塞尔给的是参数 u 上的曲线，而我们要的是「给定时间 t 求值」，
    // 所以先反解 x(u) = t。牛顿法起步，再用二分兜底（x'(u) 可能接近 0）。
    float u = t;
    for (int i = 0; i < 6; i++) {
        float m = 1.f - u;
        float dx = 3.f * m * m * x1 + 6.f * m * u * (x2 - x1) + 3.f * u * u * (1.f - x2);
        float ex = bz1(u, x1, x2) - t;
        if (fabsf(ex) < 1e-4f) break;
        if (fabsf(dx) < 1e-5f) break;
        float nu = u - ex / dx;
        if (nu < 0.f) nu = 0.f;
        if (nu > 1.f) nu = 1.f;
        u = nu;
    }
    float lo = 0.f, hi = 1.f;
    for (int i = 0; i < 8 && fabsf(bz1(u, x1, x2) - t) > 1e-4f; i++) {
        if (bz1(u, x1, x2) < t) lo = u; else hi = u;
        u = 0.5f * (lo + hi);
    }
    return bz1(u, y1, y2);
}

float anim_ease(anim_ease_t e, float t)
{
    if (t <= 0.f) return 0.f;
    if (t >= 1.f) return 1.f;
    switch (e) {
    case ANIM_EASE_LINEAR:    return t;
    case ANIM_EASE_OUT:       return anim_bezier(0.05f, 0.70f, 0.10f, 1.00f, t);
    case ANIM_EASE_IN:        return anim_bezier(0.30f, 0.00f, 0.80f, 0.15f, t);
    case ANIM_EASE_INOUT:     return anim_bezier(0.65f, 0.00f, 0.35f, 1.00f, t);
    case ANIM_EASE_OVERSHOOT: return anim_bezier(0.34f, 1.45f, 0.64f, 1.00f, t);
    default:                  return t;
    }
}
