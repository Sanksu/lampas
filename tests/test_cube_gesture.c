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

    // 桌面平放顺时针旋转：静止起步 14° 不触发（16° 破静摩擦），到 18° 触发 +1，随后再转 12° 触发第 2 格
    int bright_steps = 0;
    for (int i = 1; i <= 7; i++) { // 140ms * 100dps = 14° < 16°
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, -100.0f, false, i * 20 };
        if (cube_gesture_update(&g, &s, &act) && act.cmd == BLE_REMOTE_EVT_FLAT_ROT) {
            bright_steps += act.arg;
        }
    }
    CHECK(bright_steps == 0, "静止起步轻歪 14° 未达 16° 破静摩擦阈值（实际 %d）", bright_steps);

    for (int i = 8; i <= 9; i++) { // 累计 18° >= 16° -> +1（余 2°）
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, -100.0f, false, i * 20 };
        if (cube_gesture_update(&g, &s, &act) && act.cmd == BLE_REMOTE_EVT_FLAT_ROT) {
            bright_steps += act.arg;
        }
    }
    CHECK(bright_steps == 1, "跨过 16° 起步阈值触发 FLAT_ROT +1（实际 %d）", bright_steps);

    for (int i = 10; i <= 15; i++) { // 再转 12°（余 2°+12°=14° >= 12°）-> 第 2 格
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, -100.0f, false, i * 20 };
        if (cube_gesture_update(&g, &s, &act) && act.cmd == BLE_REMOTE_EVT_FLAT_ROT) {
            bright_steps += act.arg;
        }
    }
    CHECK(bright_steps == 2, "进入连续旋转态后仅需 12° 触发第 2 格（实际 %d）", bright_steps);

    // 静止停顿 500ms（期间持续 0 dps 采样）后恢复 16° 起步阈值且清零旧残角（14° 不误触发）
    for (int t_idle = 350; t_idle <= 900; t_idle += 50) {
        cube_sample_t calm = { 0, 0, 1.0f, 0, 0, 0.0f, false, t_idle };
        cube_gesture_update(&g, &calm, &act);
    }
    int after_pause = 0;
    for (int i = 1; i <= 7; i++) { // 14° < 16°
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, -100.0f, false, 900 + i * 20 };
        if (cube_gesture_update(&g, &s, &act) && act.cmd == BLE_REMOTE_EVT_FLAT_ROT) {
            after_pause += act.arg;
        }
    }
    CHECK(after_pause == 0, "停转超 400ms 后清零残角并恢复 16° 起步防误触（14° 触发 %d）", after_pause);

    // 倾斜捏起逆时针旋转（+gz = +100 dps，az=0.3g -> 首帧切模式，随后 180ms -> 累计 18° >= 16° -> TILT_ROT -1）
    int warm_steps = 0;
    for (int i = 1; i <= 10; i++) {
        cube_sample_t s = { 0.6f, 0.6f, 0.3f, 0, 0, 100.0f, false, 1500 + i * 20 };
        if (cube_gesture_update(&g, &s, &act) && act.cmd == BLE_REMOTE_EVT_TILT_ROT) {
            warm_steps += act.arg;
        }
    }
    CHECK(warm_steps == -1, "倾斜逆时针转 ~18° 触发 TILT_ROT -1（实际 %d）", warm_steps);
}

static void test_edge_flick_and_shake_pair(void)
{
    cube_gesture_t g;
    cube_gesture_init(&g);
    cube_action_t act = {0};

    // 1) 正面朝上单手掀边一下（翘起 ~55° az=0.55 保持 150ms 后放平）-> EDGE_FLICK（切路 Y<->W）
    cube_sample_t s0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g, &s0, &act);
    bool flick_fired = false;
    for (int i = 1; i <= 15; i++) {
        cube_sample_t tilt = { 0.83f, 0, 0.55f, 0, 60.0f, 0, false, 200 + i * 10 };
        if (cube_gesture_update(&g, &tilt, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) {
            flick_fired = true;
        }
    }
    CHECK(!flick_fired, "掀边抬起期间不提前触发，等放平回正才触发");
    for (int i = 1; i <= 15; i++) {
        // 前 60ms 落桌回正（gy=-60），随后 90ms 在桌面平放落稳（gy=0）
        cube_sample_t back = { 0, 0, 1.0f, 0, (i <= 6) ? -60.0f : 0.0f, 0, false, 360 + i * 10 };
        if (cube_gesture_update(&g, &back, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) {
            flick_fired = true;
        }
    }
    CHECK(flick_fired, "单手掀边一下并在 0.9s 内放平落稳可靠触发 EDGE_FLICK");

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
            if (act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) bad_flick = true;
        }
    }
    for (int i = 1; i <= 15; i++) {
        cube_sample_t flat = { 0, 0, 1.0f, 0, 0, 0, false, 420 + i * 10 };
        if (cube_gesture_update(&g_warm, &flat, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) {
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
        if (cube_gesture_update(&g_hold, &h, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) {
            hold_flick = true;
        }
    }
    for (int i = 1; i <= 15; i++) {
        cube_sample_t flat = { 0, 0, 1.0f, 0, 0, 0, false, 1260 + i * 10 };
        if (cube_gesture_update(&g_hold, &flat, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) {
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

    // 反向旋转立即清零残留积分：静止未触发态需 16°，连续旋转态反向仅需 12°
    cube_gesture_t g_rev;
    cube_gesture_init(&g_rev);
    cube_sample_t r0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g_rev, &r0, &act);
    cube_sample_t r1 = { 0, 0, 1.0f, 0, 0, -180.0f, false, 100 }; // 18° >= 16° -> 激活连续旋转态
    CHECK(cube_gesture_update(&g_rev, &r1, &act) && act.arg == 1, "顺时针 18° 破静摩擦进入连续态");
    cube_sample_t r2 = { 0, 0, 1.0f, 0, 0, -90.0f, false, 150 };  // 再残留 +4.5°（总 6.5° < 12°）
    CHECK(!cube_gesture_update(&g_rev, &r2, &act), "正向残留未满 12° 不触发");
    cube_sample_t r3 = { 0, 0, 1.0f, 0, 0, 140.0f, false, 250 };  // 立即反向 14° >= 12°
    bool rev_fired = cube_gesture_update(&g_rev, &r3, &act);
    CHECK(rev_fired && act.cmd == BLE_REMOTE_EVT_FLAT_ROT && act.arg == -1,
          "连续旋转态反向立即清零残留积分，14° 直接触发 -1 格");

    // 6) 翻面关灯途中（拿起加速导致 az 短暂回弹 >= 0.86，但角速度很大且未真正落稳）绝不误触发 Y/W 切路
    cube_gesture_t g_flip;
    cube_gesture_init(&g_flip);
    cube_sample_t f0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g_flip, &f0, &act);
    bool flip_bad_tap = false, flip_got_off = false;
    // 抬起翻动前段（120ms，az≈0.55，gy=180dps）
    for (int i = 1; i <= 12; i++) {
        cube_sample_t s = { 0.83f, 0, 0.55f, 0, 180.0f, 0, false, i * 10 };
        if (cube_gesture_update(&g_flip, &s, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) {
            flip_bad_tap = true;
        }
    }
    // 空中甩腕瞬态线性加速度将 az 顶高到 0.96g（持续 50ms，仍高速旋转 gy=260dps）
    for (int i = 1; i <= 5; i++) {
        cube_sample_t s = { 0.30f, 0, 0.96f, 0, 260.0f, 0, false, 120 + i * 10 };
        if (cube_gesture_update(&g_flip, &s, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) {
            flip_bad_tap = true;
        }
    }
    // 随即翻过 90° 并倒扣落桌稳定 320ms
    for (int i = 1; i <= 35; i++) {
        cube_sample_t s = { 0, 0, -1.0f, 0, (i <= 3) ? 180.0f : 0.0f, 0, false, 170 + i * 10 };
        if (cube_gesture_update(&g_flip, &s, &act)) {
            if (act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) flip_bad_tap = true;
            if (act.cmd == BLE_REMOTE_EVT_FLIP_DOWN)  flip_got_off = true;
        }
    }
    CHECK(!flip_bad_tap && flip_got_off,
          "翻面关灯空中加速波动不误触发 Y/W 切路，且正常触发 FLIP_DOWN");

    // 7) 翻面过 85°（接近垂直，s->az 跌至 0.05）即使放弃翻面放回正面也不误判为掀边切路
    cube_gesture_t g_abort;
    cube_gesture_init(&g_abort);
    cube_sample_t a0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g_abort, &a0, &act);
    bool abort_bad_tap = false;
    for (int i = 1; i <= 10; i++) {
        cube_sample_t s = { 0.85f, 0, 0.50f, 0, 120.0f, 0, false, i * 10 };
        if (cube_gesture_update(&g_abort, &s, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) {
            abort_bad_tap = true;
        }
    }
    for (int i = 1; i <= 8; i++) { // 翻到接近垂直 87°（az=0.05，原 -0.20 阈值不会取消）
        cube_sample_t s = { 0.99f, 0, 0.05f, 0, 120.0f, 0, false, 100 + i * 10 };
        if (cube_gesture_update(&g_abort, &s, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) {
            abort_bad_tap = true;
        }
    }
    for (int i = 1; i <= 20; i++) { // 放回正面静止
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, 0, false, 180 + i * 10 };
        if (cube_gesture_update(&g_abort, &s, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) {
            abort_bad_tap = true;
        }
    }
    CHECK(!abort_bad_tap, "翻过 85° 接近垂直后放回正面不误触发掀边切路");

    // 8) 轻快单手掀边（仅翘 ~40° az=0.75，松手自由落体 20ms 原始 s->az 短暂 -0.1g）仍可靠触发 EDGE_FLICK
    cube_gesture_t g_quick;
    cube_gesture_init(&g_quick);
    cube_sample_t q0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g_quick, &q0, &act);
    bool quick_fired = false;
    for (int i = 1; i <= 9; i++) { // 90ms 轻掀至 ~40°
        cube_sample_t s = { 0.66f, 0, 0.75f, 0, 70.0f, 0, false, 100 + i * 10 };
        if (cube_gesture_update(&g_quick, &s, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) quick_fired = true;
    }
    for (int i = 1; i <= 2; i++) { // 松手自由落体 20ms，原始 az 短暂跌到 -0.1g
        cube_sample_t s = { 0.30f, 0, -0.10f, 0, -120.0f, 0, false, 190 + i * 10 };
        if (cube_gesture_update(&g_quick, &s, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) quick_fired = true;
    }
    for (int i = 1; i <= 15; i++) { // 贴桌回平并落稳 60ms+
        cube_sample_t s = { 0, 0, 1.0f, 0, (i <= 2) ? -40.0f : 0.0f, 0, false, 210 + i * 10 };
        if (cube_gesture_update(&g_quick, &s, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) quick_fired = true;
    }
    CHECK(quick_fired, "轻快掀边 ~40° + 松手自由落体单帧负尖峰仍可靠触发 EDGE_FLICK");

    // 9) 休眠 15s 后直接单手掀边（唤醒首帧已翘起 az=0.72）：第一下即刻可靠触发
    cube_gesture_t g_slp_flick;
    cube_gesture_init(&g_slp_flick);
    cube_sample_t sf0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g_slp_flick, &sf0, &act);
    bool slp_flick_fired = false;
    for (int i = 0; i < 8; i++) { // 休眠 20s 唤醒，首帧已在 az=0.72
        cube_sample_t s = { 0.69f, 0, 0.72f, 0, 60.0f, 0, false, 20000 + i * 10 };
        if (cube_gesture_update(&g_slp_flick, &s, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) slp_flick_fired = true;
    }
    for (int i = 1; i <= 15; i++) { // 落桌回平静止
        cube_sample_t s = { 0, 0, 1.0f, 0, 0.0f, 0, false, 20080 + i * 10 };
        if (cube_gesture_update(&g_slp_flick, &s, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) slp_flick_fired = true;
    }
    CHECK(slp_flick_fired, "休眠 20s 后直接单手掀边首下即可可靠触发 EDGE_FLICK");

    // 10) 休眠 20s 后直接翻面关灯（首帧 az=0.72 随后翻到 -1.0）：绝不误触发 EDGE_FLICK，正常触发 FLIP_DOWN
    cube_gesture_t g_slp_flip;
    cube_gesture_init(&g_slp_flip);
    cube_sample_t sfl0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g_slp_flip, &sfl0, &act);
    bool slp_flip_bad = false, slp_flip_off = false;
    for (int i = 0; i < 6; i++) {
        cube_sample_t s = { 0.70f, 0, 0.70f - 0.15f * (float)i, 0, 200.0f, 0, false, 20000 + i * 10 };
        if (cube_gesture_update(&g_slp_flip, &s, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) slp_flip_bad = true;
    }
    for (int i = 1; i <= 35; i++) {
        cube_sample_t s = { 0, 0, -1.0f, 0, (i <= 2) ? 150.0f : 0.0f, 0, false, 20060 + i * 10 };
        if (cube_gesture_update(&g_slp_flip, &s, &act)) {
            if (act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) slp_flip_bad = true;
            if (act.cmd == BLE_REMOTE_EVT_FLIP_DOWN)  slp_flip_off = true;
        }
    }
    CHECK(!slp_flip_bad && slp_flip_off, "休眠 20s 后直接翻面关灯不误触发切路且正常 FLIP_DOWN");

    // 11) 背面(关灯)翻到正面不等 300ms 静止就立刻旋转调光，随后立刻翻回背面必须能正常触发 FLIP_DOWN
    cube_gesture_t g_rot_off;
    cube_gesture_init(&g_rot_off);
    cube_sample_t ro0 = { 0, 0, -1.0f, 0, 0, 0, false, 0 }; // 初始在背面（关灯）
    cube_gesture_update(&g_rot_off, &ro0, &act);
    bool got_rot = false, got_off_after_rot = false;
    // 翻到正面立刻连续旋转 300ms（gz=-150dps，期间从未静止，触发 FLAT_ROT）
    for (int i = 1; i <= 15; i++) {
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, -150.0f, false, 100 + i * 20 };
        if (cube_gesture_update(&g_rot_off, &s, &act) && act.cmd == BLE_REMOTE_EVT_FLAT_ROT) {
            got_rot = true;
        }
    }
    // 调完光立刻翻回背面静止 320ms
    for (int i = 1; i <= 17; i++) {
        cube_sample_t s = { 0, 0, -1.0f, 0, 0, 0.0f, false, 420 + i * 20 };
        if (cube_gesture_update(&g_rot_off, &s, &act) && act.cmd == BLE_REMOTE_EVT_FLIP_DOWN) {
            got_off_after_rot = true;
        }
    }
    CHECK(got_rot && got_off_after_rot,
          "翻正立刻旋转调光后再立刻倒扣必须正常触发 FLIP_DOWN（rot=%d off=%d）",
          got_rot, got_off_after_rot);

    // 12) 翻面倒扣落桌后沿桌面水平微旋滑行（az=-1.0, gx=gy=0, gz=80dps）不阻塞 FLIP_DOWN
    cube_gesture_t g_slide;
    cube_gesture_init(&g_slide);
    cube_sample_t sl0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g_slide, &sl0, &act);
    bool slide_off = false;
    for (int i = 1; i <= 17; i++) {
        cube_sample_t s = { 0, 0, -1.0f, 0, 0, 80.0f, false, 100 + i * 20 };
        if (cube_gesture_update(&g_slide, &s, &act) && act.cmd == BLE_REMOTE_EVT_FLIP_DOWN) {
            slide_off = true;
        }
    }
    CHECK(slide_off, "倒扣落桌带水平 Z 轴微旋滑行时 320ms 内正常触发 FLIP_DOWN");
}

static void test_rotation_tilt_boundary(void)
{
    cube_action_t act = {0};

    // 1) az=0.82 (~34.9°) 位于大面阈值 0.85 以下、倾转阈值 0.72 以上：属旋转死区，不触发 FLAT_ROT/TILT_ROT
    cube_gesture_t g_gap;
    cube_gesture_init(&g_gap);
    cube_sample_t g0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g_gap, &g0, &act);
    bool gap_rot = false;
    for (int i = 1; i <= 15; i++) {
        cube_sample_t s = { 0.57f, 0, 0.82f, 0, 0, -150.0f, false, i * 20 };
        if (cube_gesture_update(&g_gap, &s, &act)
            && (act.cmd == BLE_REMOTE_EVT_FLAT_ROT || act.cmd == BLE_REMOTE_EVT_TILT_ROT)) {
            gap_rot = true;
        }
    }
    CHECK(!gap_rot, "az=0.82 (0.72..0.85 死区) 旋转不触发 FLAT_ROT/TILT_ROT");

    // 2) az=0.81 (~35.9°) 旧阈值下同时满足 flat_top(>0.80) 与 FLICK_ENTER(<0.82)，不能双触发 FLAT_ROT + EDGE_FLICK
    cube_gesture_t g_ov;
    cube_gesture_init(&g_ov);
    cube_sample_t o0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g_ov, &o0, &act);
    bool ov_flat = false, ov_flick = false;
    for (int i = 1; i <= 16; i++) { // 160ms 倾斜至 az=0.81 并带旋转
        cube_sample_t s = { 0.59f, 0, 0.81f, 0, 0, -150.0f, false, 100 + i * 10 };
        if (cube_gesture_update(&g_ov, &s, &act)) {
            if (act.cmd == BLE_REMOTE_EVT_FLAT_ROT)   ov_flat = true;
            if (act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) ov_flick = true;
        }
    }
    for (int i = 1; i <= 15; i++) { // 放平落稳
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, 0, false, 260 + i * 10 };
        if (cube_gesture_update(&g_ov, &s, &act) && act.cmd == BLE_REMOTE_EVT_EDGE_FLICK) {
            ov_flick = true;
        }
    }
    CHECK(!(ov_flat && ov_flick), "az=0.81 扭转放平不出现 FLAT_ROT 与 EDGE_FLICK 双触发（flat=%d flick=%d）",
          ov_flat, ov_flick);

    // 3) az=0.88 (~28.4°，在大面阈值 0.85 以内) 平放略倾旋转仍正常触发 FLAT_ROT
    cube_gesture_t g_ok;
    cube_gesture_init(&g_ok);
    cube_sample_t k0 = { 0, 0, 1.0f, 0, 0, 0, false, 0 };
    cube_gesture_update(&g_ok, &k0, &act);
    int ok_steps = 0;
    for (int i = 1; i <= 10; i++) { // 200ms * 100dps = 20° >= 16°
        cube_sample_t s = { 0.47f, 0, 0.88f, 0, 0, -100.0f, false, i * 20 };
        if (cube_gesture_update(&g_ok, &s, &act) && act.cmd == BLE_REMOTE_EVT_FLAT_ROT) {
            ok_steps += act.arg;
        }
    }
    CHECK(ok_steps == 1, "az=0.88 (>0.85) 略倾平放旋转正常触发 FLAT_ROT +1（实际 %d）", ok_steps);
}

static void test_gyro_bias_and_integration(void)
{
    cube_action_t act = {0};

    // 1) +5 dps 静态零偏下：静置 1s 自校准后，物理 ±16 dps 顺/逆时针旋转均可触发且步数对称
    cube_gesture_t g_sym;
    cube_gesture_init(&g_sym);
    int64_t t = 0;
    bool still_false_rot = false;
    for (int i = 0; i <= 100; i++, t += 10) { // 1000ms 静置，带三轴静态零偏 (2, -3, +5) dps
        cube_sample_t s = { 0, 0, 1.0f, 2.0f, -3.0f, 5.0f, false, t };
        if (cube_gesture_update(&g_sym, &s, &act)) still_false_rot = true;
    }
    CHECK(!still_false_rot, "静置带 (2,-3,+5) dps 零偏 1s 内零误触发");

    int cw_steps = 0;
    for (int i = 0; i < 120; i++, t += 10) { // 1.2s 物理顺时针 -16 dps（原始 gz = -11 dps < 12 死区）
        cube_sample_t s = { 0, 0, 1.0f, 2.0f, -3.0f, -16.0f + 5.0f, false, t };
        if (cube_gesture_update(&g_sym, &s, &act) && act.cmd == BLE_REMOTE_EVT_FLAT_ROT) {
            cw_steps += act.arg;
        }
    }
    for (int i = 0; i < 50; i++, t += 10) { // 停转 500ms 恢复起步态
        cube_sample_t s = { 0, 0, 1.0f, 2.0f, -3.0f, 5.0f, false, t };
        cube_gesture_update(&g_sym, &s, &act);
    }
    int ccw_steps = 0;
    for (int i = 0; i < 120; i++, t += 10) { // 1.2s 物理逆时针 +16 dps（原始 gz = +21 dps）
        cube_sample_t s = { 0, 0, 1.0f, 2.0f, -3.0f, 16.0f + 5.0f, false, t };
        if (cube_gesture_update(&g_sym, &s, &act) && act.cmd == BLE_REMOTE_EVT_FLAT_ROT) {
            ccw_steps += act.arg;
        }
    }
    CHECK(cw_steps == 1 && ccw_steps == -1,
          "+5 dps 零偏自校准后，物理 ±16 dps 顺/逆时针手感对称（cw=%d ccw=%d）", cw_steps, ccw_steps);

    // 2) +13.5 dps 较大单轴零偏（超过 ACTIVITY_GYRO_DPS=12）静置时不能锁死休眠计时
    cube_gesture_t g_slp;
    cube_gesture_init(&g_slp);
    t = 0;
    for (int i = 0; i <= 700; i++, t += 10) { // 静置 7s
        cube_sample_t s = { 0, 0, 1.0f, 13.5f, 0.0f, 0.0f, false, t };
        cube_gesture_update(&g_slp, &s, &act);
    }
    int64_t idle = cube_gesture_idle_ms(&g_slp, t - 10);
    CHECK(idle >= 5000, "+13.5 dps 单轴零偏自校准后不锁死休眠（idle=%ld ms）", (long)idle);

    // 3) 慢温漂跟踪：静置零偏由 +5.0 dps 缓慢漂移至 +7.0 dps 后，物理 -16 dps（原始 -9 dps）仍可触发
    cube_gesture_t g_drf;
    cube_gesture_init(&g_drf);
    t = 0;
    for (int i = 0; i <= 100; i++, t += 10) {
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, 5.0f, false, t };
        cube_gesture_update(&g_drf, &s, &act);
    }
    bool drift_false = false;
    for (int w = 0; w < 20; w++) { // 20 轮 × 650ms 缓慢升至 +7.0 dps（每轮 +0.1 dps，模拟温漂）
        float b = 5.0f + 0.1f * (float)(w + 1);
        for (int i = 0; i < 65; i++, t += 10) {
            cube_sample_t s = { 0, 0, 1.0f, 0, 0, b, false, t };
            if (cube_gesture_update(&g_drf, &s, &act)) drift_false = true;
        }
    }
    int drift_cw = 0;
    for (int i = 0; i < 120; i++, t += 10) { // 物理 -16 dps（原始 -9 dps）
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, -16.0f + 7.0f, false, t };
        if (cube_gesture_update(&g_drf, &s, &act) && act.cmd == BLE_REMOTE_EVT_FLAT_ROT) {
            drift_cw += act.arg;
        }
    }
    CHECK(!drift_false && drift_cw == 1,
          "慢温漂 +5->+7 dps 持续跟踪零误触且 -16 dps 仍正常触发（false=%d cw=%d）",
          drift_false, drift_cw);

    // 4) 已校准后连续慢拧 -14 dps 不会被误学成零偏
    cube_gesture_t g_slow;
    cube_gesture_init(&g_slow);
    t = 0;
    for (int i = 0; i <= 80; i++, t += 10) { // 先在 0 零偏下静置 800ms 完成收敛
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, 0.0f, false, t };
        cube_gesture_update(&g_slow, &s, &act);
    }
    int slow_1 = 0, slow_2 = 0;
    for (int i = 0; i < 200; i++, t += 10) { // 持续慢拧 -14 dps 达 2s
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, -14.0f, false, t };
        if (cube_gesture_update(&g_slow, &s, &act) && act.cmd == BLE_REMOTE_EVT_FLAT_ROT) {
            slow_1 += act.arg;
        }
    }
    for (int i = 0; i < 50; i++, t += 10) { // 停 500ms（不够 600ms 静止窗）
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, 0.0f, false, t };
        cube_gesture_update(&g_slow, &s, &act);
    }
    for (int i = 0; i < 150; i++, t += 10) { // 再次慢拧 -14 dps 1.5s，若零偏未被污染必能再次触发
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, -14.0f, false, t };
        if (cube_gesture_update(&g_slow, &s, &act) && act.cmd == BLE_REMOTE_EVT_FLAT_ROT) {
            slow_2 += act.arg;
        }
    }
    CHECK(slow_1 >= 1 && slow_2 >= 1,
          "已校准后连续慢拧 -14 dps 不会被误学成零偏（slow1=%d slow2=%d）", slow_1, slow_2);

    // 5) 休眠 20s 唤醒后保留既有零偏，首下慢拧即对称响应
    cube_gesture_t g_wk;
    cube_gesture_init(&g_wk);
    t = 0;
    for (int i = 0; i <= 80; i++, t += 10) {
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, 5.0f, false, t };
        cube_gesture_update(&g_wk, &s, &act);
    }
    t += 20000; // 模拟休眠 20s 后唤醒
    cube_sample_t wk0 = { 0, 0, 1.0f, 0, 0, 5.0f, false, t };
    cube_gesture_update(&g_wk, &wk0, &act);
    int wk_steps = 0;
    for (int i = 1; i <= 120; i++) { // 唤醒后直接以物理 -16 dps（原始 -11 dps）拧 1.2s
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, -16.0f + 5.0f, false, t + i * 10 };
        if (cube_gesture_update(&g_wk, &s, &act) && act.cmd == BLE_REMOTE_EVT_FLAT_ROT) {
            wk_steps += act.arg;
        }
    }
    CHECK(wk_steps == 1, "休眠 20s 唤醒后保留 +5 dps 零偏，物理 -16 dps 直接触发（实际 %d）", wk_steps);

    // 6) 梯形积分精度验证：-20 -> -140 dps 线性加速 200ms（10 步 × 20ms），精确面积 0.4+16.0=16.4°，
    //    触发 1 格 (16.0°) 后残角应为 ~0.4°（旧矩形积分会高估 1.2° 落到 ~1.6°）
    cube_gesture_t g_trap;
    cube_gesture_init(&g_trap);
    cube_sample_t tp0 = { 0, 0, 1.0f, 0, 0, 0.0f, false, 0 };
    cube_gesture_update(&g_trap, &tp0, &act);
    int trap_steps = 0;
    for (int i = 0; i <= 10; i++) {
        float gz = -(20.0f + 12.0f * (float)i);
        cube_sample_t s = { 0, 0, 1.0f, 0, 0, gz, false, 20 + i * 20 };
        if (cube_gesture_update(&g_trap, &s, &act) && act.cmd == BLE_REMOTE_EVT_FLAT_ROT) {
            trap_steps += act.arg;
        }
    }
    CHECK(trap_steps == 1 && g_trap.rot_accum_deg > 0.30f && g_trap.rot_accum_deg < 0.50f,
          "线性加速采用梯形积分精确收敛残角 ~0.40°（实际 steps=%d rem=%.2f°）",
          trap_steps, (double)g_trap.rot_accum_deg);
}

int main(void)
{
    printf("=== cube_gesture 主机测试 ===\n\n");
    test_boot_and_flip_power();
    test_four_edges_presets();
    test_rotate_bright_and_warm();
    test_edge_flick_and_shake_pair();
    test_rotation_tilt_boundary();
    test_gyro_bias_and_integration();
    printf("\n=== 结果: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
