// test_anim.c — 动画数值内核的主机测试（无 IDF 依赖）
// 重点：弹簧必须收敛、不发散、不过冲失控；缓动必须单调贴合 0..1 端点。
#include <stdio.h>
#include <math.h>
#include "anim.h"

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, ...) do {                       \
    if (cond) { g_pass++; printf("PASS  "); }       \
    else      { g_fail++; printf("FAIL  "); }       \
    printf(__VA_ARGS__);                            \
    printf("\n");                                   \
} while (0)

#define DT (1.f / 60.f)

// 1) 弹簧从 0 追到 100，必须收敛到目标且速度归零
static void test_spring_converge(void)
{
    anim_spring_t s;
    anim_spring_init(&s, 0.f, 2.4f, 0.82f, 1.f);
    anim_spring_set(&s, 100.f);

    int frames = 0;
    while (!anim_spring_rest(&s) && frames < 600) {   // 最多 10 秒
        anim_spring_update(&s, DT);
        frames++;
    }
    CHECK(anim_spring_rest(&s), "弹簧最终静止（用 %d 帧）", frames);
    CHECK(fabsf(s.value - 100.f) < 0.01f, "弹簧收敛到目标值（实际 %.3f）", s.value);
    CHECK(fabsf(s.vel) < 0.01f, "静止时速度归零（实际 %.3f）", s.vel);
    // 阻尼比 0.82 < 1，应当有可感知的过冲；但不能失控
    CHECK(frames > 3, "不是瞬间跳变（%d 帧 > 3）", frames);
}

// 2) 过冲幅度必须在合理范围：超过目标但不离谱
static void test_spring_overshoot_bounded(void)
{
    anim_spring_t s;
    anim_spring_init(&s, 0.f, 2.4f, 0.82f, 1.f);
    anim_spring_set(&s, 100.f);

    float peak = 0.f;
    for (int i = 0; i < 600 && !anim_spring_rest(&s); i++) {
        anim_spring_update(&s, DT);
        if (s.value > peak) peak = s.value;
    }
    CHECK(peak > 100.f, "有可见过冲（峰值 %.2f）", peak);
    CHECK(peak < 140.f, "过冲不超过 40%%（峰值 %.2f）", peak);
}

// 3) 目标反向变化时也要能追回来（连续转旋钮的场景）
static void test_spring_retarget(void)
{
    anim_spring_t s;
    anim_spring_init(&s, 0.f, 2.4f, 0.82f, 1.f);
    anim_spring_set(&s, 80.f);
    for (int i = 0; i < 30; i++) anim_spring_update(&s, DT);
    float mid = s.value;
    CHECK(mid > 0.f && mid < 120.f, "中途值在合理范围（%.2f）", mid);

    anim_spring_set(&s, 20.f);
    for (int i = 0; i < 600 && !anim_spring_rest(&s); i++) anim_spring_update(&s, DT);
    CHECK(fabsf(s.value - 20.f) < 0.01f, "改目标后收敛到新值（实际 %.3f）", s.value);
}

// 4) 同一目标重复 set 不应重新唤醒（否则每帧都会动，永不休眠）
static void test_spring_idempotent_set(void)
{
    anim_spring_t s;
    anim_spring_init(&s, 50.f, 2.4f, 0.82f, 1.f);
    CHECK(anim_spring_rest(&s), "初始化后即静止");
    anim_spring_set(&s, 50.f);
    CHECK(anim_spring_rest(&s), "设成相同目标保持静止");
    anim_spring_set(&s, 60.f);
    CHECK(!anim_spring_rest(&s), "设成不同目标开始运动");
}

// 5) 大 dt（任务被长时间抢占）不能发散成 NaN/Inf
static void test_spring_large_dt_stable(void)
{
    anim_spring_t s;
    anim_spring_init(&s, 0.f, 2.4f, 0.82f, 1.f);
    anim_spring_set(&s, 100.f);
    for (int i = 0; i < 20; i++) anim_spring_update(&s, 0.2f);   // 每帧 200ms
    bool finite = isfinite(s.value) && isfinite(s.vel);
    CHECK(finite, "大步长下不发散（value=%.3f vel=%.3f）", s.value, s.vel);
    CHECK(fabsf(s.value - 100.f) < 5.f, "大步长下仍收敛到目标附近（%.3f）", s.value);
}

// 6) snap 直接到位
static void test_spring_snap(void)
{
    anim_spring_t s;
    anim_spring_init(&s, 0.f, 2.4f, 0.82f, 1.f);
    anim_spring_set(&s, 100.f);
    anim_spring_update(&s, DT);
    anim_spring_snap(&s, 33.f);
    CHECK(fabsf(s.value - 33.f) < 1e-6f, "snap 立即到位（%.3f）", s.value);
    CHECK(anim_spring_rest(&s), "snap 后处于静止");
}

// 7) 缓动端点与单调性
static void test_ease_endpoints(void)
{
    for (int e = 0; e < ANIM_EASE_COUNT; e++) {
        CHECK(fabsf(anim_ease((anim_ease_t)e, 0.f) - 0.f) < 1e-6f,
              "ease[%d] t=0 → 0", e);
        CHECK(fabsf(anim_ease((anim_ease_t)e, 1.f) - 1.f) < 1e-6f,
              "ease[%d] t=1 → 1", e);
        // 越界输入被夹取
        CHECK(fabsf(anim_ease((anim_ease_t)e, -0.5f) - 0.f) < 1e-6f,
              "ease[%d] t<0 夹到 0", e);
        CHECK(fabsf(anim_ease((anim_ease_t)e, 1.5f) - 1.f) < 1e-6f,
              "ease[%d] t>1 夹到 1", e);
    }
}

// 8) OUT 曲线：前段涨得比线性快（"快进慢出"的定义）
static void test_ease_out_front_loaded(void)
{
    float mid = anim_ease(ANIM_EASE_OUT, 0.25f);
    CHECK(mid > 0.25f, "EASE_OUT 前 25%% 时间已走完 %.1f%% 路程", mid * 100.f);
}

// 9) IN 曲线：前段比线性慢
static void test_ease_in_back_loaded(void)
{
    float mid = anim_ease(ANIM_EASE_IN, 0.25f);
    CHECK(mid < 0.25f, "EASE_IN 前 25%% 时间只走完 %.1f%% 路程", mid * 100.f);
}

// 10) OVERSHOOT 必须真的过冲（这是它存在的理由）
static void test_ease_overshoot_exceeds_one(void)
{
    float peak = 0.f;
    for (int i = 1; i < 100; i++) {
        float v = anim_ease(ANIM_EASE_OVERSHOOT, (float)i / 100.f);
        if (v > peak) peak = v;
    }
    CHECK(peak > 1.0f, "OVERSHOOT 峰值超过 1（%.3f）", peak);
    CHECK(peak < 1.2f, "过冲幅度克制（%.3f < 1.2）", peak);
}

// 11) remap 边界与夹取
static void test_remap(void)
{
    CHECK(fabsf(anim_remap(0.f, 0.f, 1.f, 10.f, 20.f) - 10.f) < 1e-6f, "remap 起点");
    CHECK(fabsf(anim_remap(1.f, 0.f, 1.f, 10.f, 20.f) - 20.f) < 1e-6f, "remap 终点");
    CHECK(fabsf(anim_remap(0.5f, 0.f, 1.f, 10.f, 20.f) - 15.f) < 1e-6f, "remap 中点");
    CHECK(fabsf(anim_remap(-1.f, 0.f, 1.f, 10.f, 20.f) - 10.f) < 1e-6f, "remap 下越界夹取");
    CHECK(fabsf(anim_remap(2.f, 0.f, 1.f, 10.f, 20.f) - 20.f) < 1e-6f, "remap 上越界夹取");
    // 时间窗口用于编排：早于窗口返回起点
    CHECK(fabsf(anim_remap(0.5f, 0.6f, 1.0f, 0.f, 1.f) - 0.f) < 1e-6f, "窗口未到返回起点");
    CHECK(fabsf(anim_remap(1.2f, 0.6f, 1.0f, 0.f, 1.f) - 1.f) < 1e-6f, "窗口已过返回终点");
}

// 12) 通用贝塞尔：与 CSS cubic-bezier 语义一致（linear 控制点应近似线性）
static void test_bezier_linear(void)
{
    float v = anim_bezier(0.33f, 0.33f, 0.67f, 0.67f, 0.5f);
    CHECK(fabsf(v - 0.5f) < 0.02f, "对称控制点在中点接近 0.5（实际 %.3f）", v);
}

// 13) 静止阈值随 scale 缩放：scale 越大（单位对应的像素越多），阈值越小
static void test_spring_eps_scales(void)
{
    anim_spring_t a, b;
    anim_spring_init(&a, 0.f, 2.4f, 0.82f, 1.f);
    anim_spring_init(&b, 0.f, 2.4f, 0.82f, 10.f);
    CHECK(b.eps < a.eps, "scale 大则静止阈值更严（%.4f < %.4f）", b.eps, a.eps);
}

int main(void)
{
    printf("=== anim 动画内核测试 ===\n\n");
    test_spring_converge();
    test_spring_overshoot_bounded();
    test_spring_retarget();
    test_spring_idempotent_set();
    test_spring_large_dt_stable();
    test_spring_snap();
    test_ease_endpoints();
    test_ease_out_front_loaded();
    test_ease_in_back_loaded();
    test_ease_overshoot_exceeds_one();
    test_remap();
    test_bezier_linear();
    test_spring_eps_scales();
    printf("\n=== 结果: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
