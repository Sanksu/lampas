// test_dim_ctrl.c — 感知空间平滑渐变与速度自适应步进主机测试（零 IDF 依赖）
#include <stdio.h>
#include <math.h>
#include "dim_ctrl.h"

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, ...) do {                       \
    if (cond) { g_pass++; printf("PASS  "); }       \
    else      { g_fail++; printf("FAIL  "); }       \
    printf(__VA_ARGS__);                            \
    printf("\n");                                   \
} while (0)

#define FADE_DT 0.005f   // 5ms (200Hz)

// 1) 占空比映射：0% 干脆切断、1% 严守 LED_DUTY_MIN、1..100% 严格单调递增、100% 满占空比
static void test_pct_to_duty_monotonic(void)
{
    uint32_t d0 = dim_pct_to_duty(0.0f, LED_DUTY_MIN, LED_PWM_MAX_DUTY, LED_GAMMA);
    uint32_t d_tiny = dim_pct_to_duty(0.04f, LED_DUTY_MIN, LED_PWM_MAX_DUTY, LED_GAMMA);
    uint32_t d1 = dim_pct_to_duty(1.0f, LED_DUTY_MIN, LED_PWM_MAX_DUTY, LED_GAMMA);
    uint32_t d100 = dim_pct_to_duty(100.0f, LED_DUTY_MIN, LED_PWM_MAX_DUTY, LED_GAMMA);

    CHECK(d0 == 0 && d_tiny == 0, "pct<=0.05%% 彻底切断占空比为 0（实际 %u/%u）", d0, d_tiny);
    CHECK(d1 == LED_DUTY_MIN, "1%% 严守 LED_DUTY_MIN=%u（实际 %u）", LED_DUTY_MIN, d1);
    CHECK(d100 == LED_PWM_MAX_DUTY, "100%% 达到 MAX_DUTY=%u（实际 %u）", LED_PWM_MAX_DUTY, d100);

    bool strict_mono = true;
    int bad_pct = -1;
    uint32_t prev = d1;
    for (int p = 2; p <= 100; p++) {
        uint32_t cur = dim_pct_to_duty((float)p, LED_DUTY_MIN, LED_PWM_MAX_DUTY, LED_GAMMA);
        if (cur <= prev) {
            strict_mono = false;
            bad_pct = p;
            break;
        }
        prev = cur;
    }
    CHECK(strict_mono, "1..100%% 每 1%% 占空比严格单调递增（无死区台阶，首个异常=%d）", bad_pct);
}

// 2) 开灯渐亮（0 -> 80%）：Ease-Out 约 360ms 完成、前快后慢、不过冲
static void test_fade_power_on(void)
{
    dim_fader_t f;
    dim_fader_init(&f);
    dim_fader_set_target(&f, 0, 80.0f);

    CHECK(f.ch[0].mode == DIM_FADE_RAMP_ON, "0->80%% 进入开灯渐亮模式 (mode=%d)", f.ch[0].mode);

    float half_val = 0.0f;
    float prev = 0.0f;
    bool mono = true;
    bool overshoot = false;
    int ticks = 0;

    while (dim_fader_is_active(&f) && ticks < 400) {
        dim_fader_tick(&f, FADE_DT);
        ticks++;
        float v = dim_fader_current(&f, 0);
        if (v < prev - 1e-4f) mono = false;
        if (v > 80.001f) overshoot = true;
        if (ticks == 36) half_val = v;   // 180ms（约一半时长）
        prev = v;
    }

    CHECK(!dim_fader_is_active(&f), "开灯渐亮正常收敛静止（耗时 %d ms）", ticks * 5);
    CHECK(ticks >= 60 && ticks <= 85, "开灯时长落在 ~360ms 区间（实际 %d ms）", ticks * 5);
    CHECK(fabsf(dim_fader_current(&f, 0) - 80.0f) < 0.01f, "最终精准落位 80%%");
    CHECK(mono && !overshoot, "开灯过程严格单调递增且零过冲");
    CHECK(half_val > 55.0f, "Ease-Out 前半程已过半（180ms 处 %.1f%% > 55%%）", half_val);
}

// 3) 关灯渐灭（80% -> 0 与 1% -> 0）：高亮度柔灭 ~420ms，极低亮快速收尾 ~100ms
static void test_fade_power_off(void)
{
    dim_fader_t f;
    dim_fader_init(&f);
    dim_fader_sync_external(&f, 0, 80.0f);
    dim_fader_set_target(&f, 0, 0.0f);

    CHECK(f.ch[0].mode == DIM_FADE_RAMP_OFF, "80->0%% 进入关灯渐灭模式");
    float prev = 80.0f;
    bool mono = true;
    bool under = false;
    int ticks = 0;
    while (dim_fader_is_active(&f) && ticks < 400) {
        dim_fader_tick(&f, FADE_DT);
        ticks++;
        float v = dim_fader_current(&f, 0);
        if (v > prev + 1e-4f) mono = false;
        if (v < -1e-4f) under = true;
        prev = v;
    }
    CHECK(!dim_fader_is_active(&f) && fabsf(dim_fader_current(&f, 0)) < 1e-4f,
          "高亮度关灯收敛到 0%%（耗时 %d ms）", ticks * 5);
    CHECK(ticks >= 75 && ticks <= 95, "高亮度关灯时长约 420ms（实际 %d ms）", ticks * 5);
    CHECK(mono && !under, "关灯过程单调递减且不跌破 0");

    // 1% 夜灯关灯应快速收尾（~100ms，不拖泥带水）
    dim_fader_sync_external(&f, 0, 1.0f);
    dim_fader_set_target(&f, 0, 0.0f);
    int low_ticks = 0;
    while (dim_fader_is_active(&f) && low_ticks < 200) {
        dim_fader_tick(&f, FADE_DT);
        low_ticks++;
    }
    CHECK(low_ticks >= 15 && low_ticks <= 28,
          "1%% 夜灯关灯自适应缩短至 ~100ms（实际 %d ms）", low_ticks * 5);
}

// 4) 连续调光追随 + 无线 65ms 连发包平滑插值 + 立即反向零过冲
static void test_fade_continuous_follow_and_reverse(void)
{
    dim_fader_t f;
    dim_fader_init(&f);
    dim_fader_sync_external(&f, 0, 20.0f);

    // 模拟 BLE 无线方块每 65ms 连发 5 帧目标 22 -> 24 -> 26 -> 28 -> 30
    float prev = 20.0f;
    bool mono_up = true;
    for (int pkt = 1; pkt <= 5; pkt++) {
        dim_fader_set_target(&f, 0, 20.0f + (float)pkt * 2.0f);
        CHECK(f.ch[0].mode == DIM_FADE_FOLLOW, "连续调光包 #%d 保持 FOLLOW 模式", pkt);
        for (int t = 0; t < 13; t++) {   // 13 * 5ms = 65ms
            dim_fader_tick(&f, FADE_DT);
            float v = dim_fader_current(&f, 0);
            if (v < prev - 1e-4f) mono_up = false;
            prev = v;
        }
    }
    CHECK(mono_up && prev > 26.0f && prev <= 30.0f,
          "连发包期间亮度连续平滑爬升（当前 %.2f%%）", prev);

    // 立即反向调到 22%：不滞后、不过冲，最终精准落位 22%
    dim_fader_set_target(&f, 0, 22.0f);
    dim_fader_tick(&f, FADE_DT);
    float after_rev = dim_fader_current(&f, 0);
    CHECK(after_rev < prev, "反向首帧立即开始下降（%.2f -> %.2f）", prev, after_rev);

    int ticks = 0;
    while (dim_fader_is_active(&f) && ticks < 400) {
        dim_fader_tick(&f, FADE_DT);
        ticks++;
    }
    CHECK(!dim_fader_is_active(&f) && fabsf(dim_fader_current(&f, 0) - 22.0f) < 0.01f,
          "反向后收敛到 22%%（耗时 %d ms）", ticks * 5);
}

// 5) 多路幂等保护 + 渐亮途中改关灯 + 呼吸灯无缝交接
static void test_fade_idempotent_and_interrupt(void)
{
    dim_fader_t f;
    dim_fader_init(&f);

    // 通道 0 开始开灯渐亮，中途通道 1 改目标触发重复调用通道 0 同目标：不得重置通道 0 进度
    dim_fader_set_target(&f, 0, 80.0f);
    for (int t = 0; t < 30; t++) dim_fader_tick(&f, FADE_DT);   // 150ms
    float elapsed_before = f.ch[0].elapsed_s;
    dim_fader_set_target(&f, 0, 80.0f);   // 重复下发相同目标
    dim_fader_set_target(&f, 1, 40.0f);
    CHECK(fabsf(f.ch[0].elapsed_s - elapsed_before) < 1e-6f,
          "相同目标重复 set 不重置进行中的渐亮计时");

    // 渐亮中途突然关灯：必须从当前中间亮度平滑递减，而非先跳到 80%
    float mid = dim_fader_current(&f, 0);
    dim_fader_set_target(&f, 0, 0.0f);
    dim_fader_tick(&f, FADE_DT);
    float next = dim_fader_current(&f, 0);
    CHECK(next <= mid && next >= 0.0f,
          "渐亮中途关灯从当前亮度平滑回落（%.2f -> %.2f）", mid, next);

    // 呼吸灯交接：同步外部亮度 22.5% 后切到目标 60%，首帧应紧贴 22.5% 起步
    dim_fader_sync_external(&f, 1, 22.5f);
    dim_fader_set_target(&f, 1, 60.0f);
    dim_fader_tick(&f, FADE_DT);
    float handoff = dim_fader_current(&f, 1);
    CHECK(handoff > 22.5f && handoff < 27.0f,
          "呼吸灯交接从实际亮度 22.5%% 平滑起步（首帧 %.2f%%）", handoff);
}

// 6) 速度自适应步进：慢拧 1%、中速 2~3%、快拧 5%、极速 7%、反向与停顿立即回落 1%
static void test_stepper_speed_adaptive(void)
{
    dim_stepper_t s;
    dim_stepper_init(&s);

    // 慢拧（每 300ms 一格）：全程 1% 精调
    int pct = 0;
    int64_t t = 1000;
    for (int i = 0; i < 4; i++) {
        float r = dim_stepper_record(&s, 1, t);
        pct = dim_stepper_apply(pct, 1, r);
        t += 300;
    }
    CHECK(pct == 4, "慢拧 4 格（300ms/格）每格 +1%% → 4%%（实际 %d%%）", pct);

    // 停顿后中速（每 120ms 一格 ≈ 8.3 格/秒）：低亮区 2%、15% 以上 3%
    dim_stepper_init(&s);
    t = 1000;
    float r_med = 0.0f;
    for (int i = 0; i < 5; i++) {
        r_med = dim_stepper_record(&s, 1, t);
        t += 120;
    }
    int med_low = dim_stepper_apply(10, 1, r_med);
    int med_hi  = dim_stepper_apply(30, 1, r_med);
    CHECK(med_low == 12 && med_hi == 33,
          "中速（~8.3 格/秒）低亮 +2%%、中亮 +3%%（实际 10->%d, 30->%d, rate=%.1f）",
          med_low, med_hi, r_med);

    // 快速连拧（每 65ms 一格 ≈ 15.4 格/秒）：中亮 +5%
    dim_stepper_init(&s);
    t = 1000;
    float r_fast = 0.0f;
    for (int i = 0; i < 6; i++) {
        r_fast = dim_stepper_record(&s, 1, t);
        t += 65;
    }
    int fast_hi = dim_stepper_apply(40, 1, r_fast);
    CHECK(fast_hi == 45, "快速（~15.4 格/秒）每格 +5%%（实际 40->%d, rate=%.1f）", fast_hi, r_fast);

    // 极速快甩（每 35ms 一格 ≈ 28.5 格/秒）：每格 +7%
    dim_stepper_init(&s);
    t = 1000;
    float r_spin = 0.0f;
    for (int i = 0; i < 6; i++) {
        r_spin = dim_stepper_record(&s, 1, t);
        t += 35;
    }
    int spin_hi = dim_stepper_apply(50, 1, r_spin);
    CHECK(spin_hi == 57, "极速（~28.5 格/秒）每格 +7%%（实际 50->%d, rate=%.1f）", spin_hi, r_spin);

    // 极速中突然反向：立刻重置为 1% 精调（绝不因为惯性反冲 7%）
    float r_rev = dim_stepper_record(&s, -1, t + 35);
    int rev_pct = dim_stepper_apply(57, -1, r_rev);
    CHECK(rev_pct == 56, "极速中反向首格立即回落 1%% 精调（实际 57->%d, rate=%.1f）", rev_pct, r_rev);

    // 停顿超过 450ms 后再次同向：重置为 1% 精调
    float r_pause = dim_stepper_record(&s, -1, t + 35 + 600);
    int pause_pct = dim_stepper_apply(56, -1, r_pause);
    CHECK(pause_pct == 55, "停顿 600ms 后同向重置为 1%% 精调（实际 56->%d）", pause_pct);

    // BLE 聚合多格突发（delta=+3）与 0..100 边界钳位
    dim_stepper_init(&s);
    float r_burst = dim_stepper_record(&s, 3, 2000);
    int burst_pct = dim_stepper_apply(95, 3, r_burst);
    int zero_pct  = dim_stepper_apply(2, -5, r_burst);
    CHECK(burst_pct == 100 && zero_pct == 0,
          "多格聚合包正确加速并严格钳位 [0, 100]（实际 %d / %d）", burst_pct, zero_pct);
}

// 7) 双路同步调亮（零路不误带亮 + 锚点保比例无整数取整漂移 + 外部改值自动重锚）
static void test_stepper_dual_bright(void)
{
    dim_stepper_t s;
    dim_stepper_init(&s);
    int p0 = 0, p1 = 0;

    // 7a) 夜灯 (5, 0) 双路调亮：关闭的白光必须保持 0，不误带亮
    dim_stepper_apply_dual(&s, 5, 0, 1, 2.0f, &p0, &p1);
    CHECK(p0 == 6 && p1 == 0, "夜灯 (5,0) 双路调亮不带亮白光（实际 %d/%d）", p0, p1);

    // 7b) 全灭 (0, 0)：反向保持 0，正向双路同起步
    dim_stepper_apply_dual(&s, 0, 0, -1, 2.0f, &p0, &p1);
    CHECK(p0 == 0 && p1 == 0, "全灭 (0,0) 逆时针保持全灭");
    dim_stepper_apply_dual(&s, 0, 0, 1, 2.0f, &p0, &p1);
    CHECK(p0 == 1 && p1 == 1, "全灭 (0,0) 顺时针双路同起步（实际 %d/%d）", p0, p1);

    // 7c) 暖光 (80, 15) 慢速 1%/格 升到 100 → 降到 10 → 升回 80：零漂移精确还原
    dim_stepper_init(&s);
    p0 = 80; p1 = 15;
    for (int i = 0; i < 20; i++) {
        dim_stepper_apply_dual(&s, p0, p1, 1, 2.0f, &p0, &p1);
    }
    CHECK(p0 == 100 && p1 == 19, "暖光 (80,15) 逐格升满保比例 → (100,19)（实际 %d/%d）", p0, p1);

    for (int i = 0; i < 90; i++) {
        dim_stepper_apply_dual(&s, p0, p1, -1, 2.0f, &p0, &p1);
    }
    CHECK(p0 == 10 && p1 == 2, "暖光逐格降到 10%% 仍保比例 → (10,2)（实际 %d/%d）", p0, p1);

    // 继续降到主路 1% 时辅路保持 >=1 不丢比例，再降 1 格双路同归 0
    for (int i = 0; i < 9; i++) {
        dim_stepper_apply_dual(&s, p0, p1, -1, 2.0f, &p0, &p1);
    }
    CHECK(p0 == 1 && p1 == 1, "主路降至 1%% 时辅路保持 >=1 不丢比例（实际 %d/%d）", p0, p1);

    // 从 (1,1) 升回 80%：锚点仍在，精确还原 (80,15)
    for (int i = 0; i < 79; i++) {
        dim_stepper_apply_dual(&s, p0, p1, 1, 2.0f, &p0, &p1);
    }
    CHECK(p0 == 80 && p1 == 15, "大范围往返调光后精确还原 (80,15) 无漂移（实际 %d/%d）", p0, p1);

    // 降到 0：两路同归 0
    dim_stepper_apply_dual(&s, 1, 1, -1, 2.0f, &p0, &p1);
    CHECK(p0 == 0 && p1 == 0, "最低档再减 1 格双路同归 (0,0)（实际 %d/%d）", p0, p1);

    // 7d) 外部切预设到冷光 (20, 80) 后自动重锚（ch1 为主路）
    dim_stepper_apply_dual(&s, 20, 80, 1, 15.0f, &p0, &p1);
    CHECK(p0 == 21 && p1 == 85, "外部切换 (20,80) 自动重锚冷光比例（实际 %d/%d）", p0, p1);
}

// 8) 倾斜调色温（总亮度 Y+W 严格守恒 + 边界联动夹紧）
static void test_warm_shift_conserves_brightness(void)
{
    int ny = 0, nw = 0;

    // 正常中段偏暖/偏冷
    dim_step_warm_shift(50, 50, 1, 2.0f, &ny, &nw);
    CHECK(ny == 51 && nw == 49, "慢速偏暖 1 格 (50,50)->(51,49)（实际 %d/%d）", ny, nw);

    dim_step_warm_shift(50, 50, -2, 15.0f, &ny, &nw);
    CHECK(ny == 42 && nw == 58 && (ny + nw == 100),
          "快速偏冷 2 格 (50,50)->(42,58) 总亮度守恒（实际 %d/%d）", ny, nw);

    // 边界 1：纯暖 (60, 0) 继续偏暖 → 不增亮、严格保持 (60, 0)
    dim_step_warm_shift(60, 0, 3, 15.0f, &ny, &nw);
    CHECK(ny == 60 && nw == 0, "纯暖 (60,0) 触底继续偏暖不增亮（实际 %d/%d）", ny, nw);

    // 边界 2：高亮 (95, 85) 偏暖请求 +16 → 仅移动 +5 至 (100, 80)，Y+W=180 守恒
    dim_step_warm_shift(95, 85, 4, 15.0f, &ny, &nw);
    CHECK(ny == 100 && nw == 80 && (ny + nw == 180),
          "高亮 (95,85) 偏暖触顶夹紧 (100,80) 总亮度守恒（实际 %d/%d）", ny, nw);

    // 边界 3：纯冷 (0, 70) 偏暖 → 正常滑向暖光且 Y+W=70
    dim_step_warm_shift(0, 70, 5, 8.0f, &ny, &nw);
    CHECK(ny == 10 && nw == 60 && (ny + nw == 70),
          "纯冷 (0,70) 偏暖正常移动且总亮度守恒（实际 %d/%d）", ny, nw);
}

int main(void)
{
    printf("=== dim_ctrl 平滑渐变与自适应步进测试 ===\n\n");
    test_pct_to_duty_monotonic();
    test_fade_power_on();
    test_fade_power_off();
    test_fade_continuous_follow_and_reverse();
    test_fade_idempotent_and_interrupt();
    test_stepper_speed_adaptive();
    test_stepper_dual_bright();
    test_warm_shift_conserves_brightness();
    printf("\n=== 结果: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
