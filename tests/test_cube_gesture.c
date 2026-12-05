// test_cube_gesture.c — nRF52840 扁方块手势状态机主机测试
#include <stdio.h>
#include "cube_gesture.h"
#include "ble_remote_proto.h"

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, ...) do {                       \
    if (cond) { g_pass++; printf("PASS  "); }       \
    else      { g_fail++; printf("FAIL  "); }       \
    printf(__VA_ARGS__);                            \
    printf("\n");                                   \
} while (0)

static void test_boot_and_flip_power(void)
{
    cube_gesture_t g;
    cube_gesture_init(&g);
    cube_action_t act = {0};

    // 上电首帧正面朝上：只记录朝向，不触发误开关
    cube_sample_t s0 = { 0, 0, 1.0f, 0, 0, 0, false, 100 };
    CHECK(!cube_gesture_update(&g, &s0, &act), "上电首帧记录初始朝向不误触发");

    // 倒扣至背面朝上：未满 300ms 不触发，满 300ms 触发 POWER_OFF
    cube_sample_t sb1 = { 0, 0, -1.0f, 0, 0, 0, false, 200 };
    CHECK(!cube_gesture_update(&g, &sb1, &act), "倒扣刚开始不立即触发");
    cube_sample_t sb2 = { 0, 0, -1.0f, 0, 0, 0, false, 450 };
    CHECK(!cube_gesture_update(&g, &sb2, &act), "倒扣 250ms 未达防抖时间");
    cube_sample_t sb3 = { 0, 0, -1.0f, 0, 0, 0, false, 510 };
    CHECK(cube_gesture_update(&g, &sb3, &act) && act.cmd == BLE_REMOTE_EVT_FLIP_DOWN,
          "倒扣稳定 310ms 触发 FLIP_DOWN");

    // 翻回正面：稳定 300ms 触发 FLIP_UP
    cube_sample_t st1 = { 0, 0, 1.0f, 0, 0, 0, false, 1000 };
    CHECK(!cube_gesture_update(&g, &st1, &act), "翻回正面开始计时");
    cube_sample_t st2 = { 0, 0, 1.0f, 0, 0, 0, false, 1320 };
    CHECK(cube_gesture_update(&g, &st2, &act) && act.cmd == BLE_REMOTE_EVT_FLIP_UP,
          "翻回正面稳定 320ms 触发 FLIP_UP");
}

static void test_four_edges_presets(void)
{
    cube_gesture_t g;
    cube_gesture_init(&g);
    cube_action_t act = {0};

    cube_sample_t init_s = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g, &init_s, &act);

    // 倾斜但不垂直（0.85g < 0.92g）或正在旋转（gz=30dps）时绝不误触发窄边预设
    cube_sample_t tilt1 = { 0.85f, 0, 0.52f, 0, 0, 0, false, 500 };
    cube_gesture_update(&g, &tilt1, &act);
    cube_sample_t tilt2 = { 0.85f, 0, 0.52f, 0, 0, 0, false, 1200 };
    CHECK(!cube_gesture_update(&g, &tilt2, &act), "斜拿 0.85g 不误触发窄边预设");

    cube_sample_t spin1 = { 0.98f, 0, 0.1f, 0, 0, 30.0f, false, 1500 };
    cube_gesture_update(&g, &spin1, &act);
    cube_sample_t spin2 = { 0.98f, 0, 0.1f, 0, 0, 30.0f, false, 2200 };
    CHECK(!(cube_gesture_update(&g, &spin2, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_STAND),
          "竖起转动时不误触发窄边预设");

    const float axes[4][3] = {
        {  1.0f,  0.0f, 0.0f }, // EDGE_0 -> preset 0
        { -1.0f,  0.0f, 0.0f }, // EDGE_1 -> preset 1
        {  0.0f,  1.0f, 0.0f }, // EDGE_2 -> preset 2
        {  0.0f, -1.0f, 0.0f }, // EDGE_3 -> preset 3
    };
    int ok = 0;
    int64_t t = 3000;
    for (int i = 0; i < 4; i++) {
        cube_sample_t s1 = { axes[i][0], axes[i][1], axes[i][2], 0, 0, 0, false, t };
        cube_gesture_update(&g, &s1, &act);
        cube_sample_t s2 = { axes[i][0], axes[i][1], axes[i][2], 0, 0, 0, false, t + 620 };
        if (cube_gesture_update(&g, &s2, &act)
            && act.cmd == BLE_REMOTE_EVT_EDGE_STAND
            && act.arg == i) {
            ok++;
        }
        t += 1200;
    }
    CHECK(ok == 4, "4 条窄边静止立稳 620ms 分别精准映射 EDGE_STAND 0..3（%d/4）", ok);
}

static void test_rotate_bright_and_warm(void)
{
    cube_gesture_t g;
    cube_gesture_init(&g);
    cube_action_t act = {0};

    cube_sample_t s0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g, &s0, &act);

    // 桌面平放顺时针旋转（-gz = +100 dps，持续 220ms -> 累计 +22° -> FLAT_ROT +1）
    int bright_steps = 0;
    for (int i = 1; i <= 11; i++) {
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, -100.0f, false, i * 20 };
        if (cube_gesture_update(&g, &s, &act) && act.cmd == BLE_REMOTE_EVT_FLAT_ROT) {
            bright_steps += act.arg;
        }
    }
    CHECK(bright_steps == 1, "平放顺时针转 ~22° 触发 FLAT_ROT +1（实际 %d）", bright_steps);

    // 倾斜捏起逆时针旋转（+gz = +100 dps，az=0.3g -> TILT_ROT -1）
    int warm_steps = 0;
    for (int i = 1; i <= 12; i++) {
        cube_sample_t s = { 0.6f, 0.6f, 0.3f, 0, 0, 100.0f, false, 500 + i * 20 };
        if (cube_gesture_update(&g, &s, &act) && act.cmd == BLE_REMOTE_EVT_TILT_ROT) {
            warm_steps += act.arg;
        }
    }
    CHECK(warm_steps == -1, "倾斜逆时针转 ~22° 触发 TILT_ROT -1（实际 %d）", warm_steps);
}

static void test_edge_flick_and_shake_pair(void)
{
    cube_gesture_t g;
    cube_gesture_init(&g);
    cube_action_t act = {0};

    // 1) 正面朝上单手掀边一下（翘起 ~55° az=0.55 保持 150ms 后放平）-> DOUBLE_TAP（切路 Y<->W）
    cube_sample_t s0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g, &s0, &act);
    bool flick_fired = false;
    for (int i = 1; i <= 15; i++) {
        cube_sample_t tilt = { 0.83f, 0, 0.55f, 0, 60.0f, 0, false, 200 + i * 10 };
        if (cube_gesture_update(&g, &tilt, &act) && act.cmd == BLE_REMOTE_EVT_DOUBLE_TAP) {
            flick_fired = true;
        }
    }
    CHECK(!flick_fired, "掀边抬起期间不提前触发，等放平回正才触发");
    for (int i = 1; i <= 15; i++) {
        cube_sample_t back = { 0, 0, 1.0f, 0, -60.0f, 0, false, 360 + i * 10 };
        if (cube_gesture_update(&g, &back, &act) && act.cmd == BLE_REMOTE_EVT_DOUBLE_TAP) {
            flick_fired = true;
        }
    }
    CHECK(flick_fired, "单手掀边一下并在 0.9s 内放平可靠触发 DOUBLE_TAP");

    // 2) 猛敲旁边桌面 20ms 瞬态震动（az 短暂跌到 0.30g 后恢复）被低通与最短时长滤除，绝不误触发掀边
    cube_gesture_t g_desk;
    cube_gesture_init(&g_desk);
    cube_sample_t d0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g_desk, &d0, &act);
    bool desk_fired = false;
    for (int i = 1; i <= 2; i++) {
        cube_sample_t hit = { 0, 0, 0.30f, 5.0f, 5.0f, 0, false, 200 + i * 10 };
        if (cube_gesture_update(&g_desk, &hit, &act)) desk_fired = true;
    }
    for (int i = 1; i <= 15; i++) {
        cube_sample_t calm = { 0, 0, 1.0f, 0, 0, 0, false, 220 + i * 10 };
        if (cube_gesture_update(&g_desk, &calm, &act)) desk_fired = true;
    }
    CHECK(!desk_fired, "敲旁边桌面 20ms 瞬态震动不误触发掀边");

    // 3) 倾斜捏起调色温（触发 TILT_ROT）后放平，取消本次掀边，不误切通道
    cube_gesture_t g_warm;
    cube_gesture_init(&g_warm);
    cube_sample_t wm0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g_warm, &wm0, &act);
    bool got_tilt_rot = false, bad_flick = false;
    for (int i = 1; i <= 15; i++) {
        cube_sample_t tr = { 0.85f, 0, 0.45f, 0, 0, -150.0f, false, 100 + i * 20 };
        if (cube_gesture_update(&g_warm, &tr, &act)) {
            if (act.cmd == BLE_REMOTE_EVT_TILT_ROT) got_tilt_rot = true;
            if (act.cmd == BLE_REMOTE_EVT_DOUBLE_TAP) bad_flick = true;
        }
    }
    for (int i = 1; i <= 15; i++) {
        cube_sample_t flat = { 0, 0, 1.0f, 0, 0, 0, false, 420 + i * 10 };
        if (cube_gesture_update(&g_warm, &flat, &act) && act.cmd == BLE_REMOTE_EVT_DOUBLE_TAP) {
            bad_flick = true;
        }
    }
    CHECK(got_tilt_rot && !bad_flick, "倾斜调色温后放平不误触发掀边切路");

    // 4) 拿在手里倾斜超过 1 秒再放下，超时取消掀边，不误切路
    cube_gesture_t g_hold;
    cube_gesture_init(&g_hold);
    cube_sample_t h0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g_hold, &h0, &act);
    bool hold_flick = false;
    for (int i = 1; i <= 25; i++) {
        cube_sample_t h = { 0.80f, 0, 0.50f, 0, 0, 0, false, i * 50 };
        if (cube_gesture_update(&g_hold, &h, &act) && act.cmd == BLE_REMOTE_EVT_DOUBLE_TAP) {
            hold_flick = true;
        }
    }
    for (int i = 1; i <= 15; i++) {
        cube_sample_t flat = { 0, 0, 1.0f, 0, 0, 0, false, 1260 + i * 10 };
        if (cube_gesture_update(&g_hold, &flat, &act) && act.cmd == BLE_REMOTE_EVT_DOUBLE_TAP) {
            hold_flick = true;
        }
    }
    CHECK(!hold_flick, "长时间拿在手里倾斜(>0.9s)后放下不误触发掀边");

    // 5) 倒扣关灯态屏蔽掀边 + 倒扣快速摇晃 3 下触发 PAIR 配对广播
    cube_gesture_t g_bot;
    cube_gesture_init(&g_bot);
    cube_sample_t b0 = { 0, 0, -1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g_bot, &b0, &act);
    bool paired = false;
    int64_t t = 3000;
    for (int k = 0; k < 3; k++) {
        cube_sample_t hi = { 0, 0, -1.8f, 0, 0, 0, false, t };
        if (cube_gesture_update(&g_bot, &hi, &act) && act.cmd == BLE_REMOTE_CMD_PAIR) {
            paired = true;
        }
        cube_sample_t lo = { 0, 0, -1.0f, 0, 0, 0, false, t + 60 };
        cube_gesture_update(&g_bot, &lo, &act);
        t += 160;
    }
    CHECK(paired, "倒扣快速摇晃 3 下触发 PAIR 配对广播");

    // 静止超时统计
    cube_sample_t idle_s = { 0, 0, -1.0f, 0, 0, 0, false, 9000 };
    cube_gesture_update(&g_bot, &idle_s, &act);
    CHECK(cube_gesture_idle_ms(&g_bot, 9000) >= 5000, "静止超过 5s 正确报告空闲时长（%ld ms）",
          (long)cube_gesture_idle_ms(&g_bot, 9000));

    // 休眠唤醒首帧姿态跳变不误触发任何事件
    cube_gesture_t g_wake;
    cube_gesture_init(&g_wake);
    cube_sample_t w0 = { 0.8f, 0, 0.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g_wake, &w0, &act);
    cube_sample_t w1 = { 0, 0, 1.0f, 0, 0, 0, false, 16000 };
    CHECK(!cube_gesture_update(&g_wake, &w1, &act) && g_wake.flick_state == 0,
          "休眠唤醒首帧姿态跳变不误触发掀边");

    // 反向旋转立即清零残留积分，无反向滞后
    cube_gesture_t g_rev;
    cube_gesture_init(&g_rev);
    cube_sample_t r0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g_rev, &r0, &act);
    cube_sample_t r1 = { 0, 0, 1.0f, 0, 0, -150.0f, false, 100 };
    CHECK(!cube_gesture_update(&g_rev, &r1, &act), "顺时针 15° 未达 18° 步进阈值");
    cube_sample_t r2 = { 0, 0, 1.0f, 0, 0, 200.0f, false, 200 };
    bool rev_fired = cube_gesture_update(&g_rev, &r2, &act);
    CHECK(rev_fired && act.cmd == BLE_REMOTE_EVT_FLAT_ROT && act.arg == -1,
          "反向旋转立即清零残留积分，20° 直接触发 -1 格");
}

int main(void)
{
    printf("=== cube_gesture 主机测试 ===\n\n");
    test_boot_and_flip_power();
    test_four_edges_presets();
    test_rotate_bright_and_warm();
    test_edge_flick_and_shake_pair();
    printf("\n=== 结果: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
