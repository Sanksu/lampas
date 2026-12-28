// test_knob_logic.c — CH592F 无线旋钮纯 C11 状态机宿主机单元测试
#include "knob_logic.h"
#include "ble_remote_proto.h"
#include <stdio.h>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, fmt, ...) do {                                  \
    if (cond) {                                                     \
        g_pass++;                                                   \
        printf("PASS  " fmt "\n", ##__VA_ARGS__);                   \
    } else {                                                        \
        g_fail++;                                                   \
        printf("FAIL  " fmt "\n", ##__VA_ARGS__);                   \
    }                                                               \
} while (0)

static void feed_cw_detent(knob_logic_t *k, int64_t *t)
{
    const uint8_t seq[4] = { 1, 3, 2, 0 }; // 00 -> 01 -> 11 -> 10 -> 00
    for (int i = 0; i < 4; i++) {
        *t += 2;
        knob_logic_on_ab(k, seq[i], *t);
    }
}

static void feed_ccw_detent(knob_logic_t *k, int64_t *t)
{
    const uint8_t seq[4] = { 2, 3, 1, 0 }; // 00 -> 10 -> 11 -> 01 -> 00
    for (int i = 0; i < 4; i++) {
        *t += 2;
        knob_logic_on_ab(k, seq[i], *t);
    }
}

static void test_quadrature_and_aggregation(void)
{
    knob_logic_t k;
    knob_logic_init(&k, 0, 1000);
    knob_action_t act = {0};

    // 连续快拧顺时针 3 格（耗时 24ms < 45ms 窗口）
    int64_t t = 1000;
    feed_cw_detent(&k, &t);
    feed_cw_detent(&k, &t);
    feed_cw_detent(&k, &t);
    CHECK(!knob_logic_tick(&k, t + 10, &act), "45ms 聚合窗口未到期不提前发包");
    CHECK(knob_logic_tick(&k, 1008 + KNOB_ROT_WINDOW_MS, &act)
          && act.cmd == BLE_REMOTE_CMD_ROTATE && act.arg == 3,
          "45ms 到期聚合输出 ROTATE +3（实际 arg=%d）", (int)act.arg);

    // 逆时针 2 格
    t = 2000;
    feed_ccw_detent(&k, &t);
    feed_ccw_detent(&k, &t);
    CHECK(knob_logic_tick(&k, 2008 + KNOB_ROT_WINDOW_MS, &act)
          && act.cmd == BLE_REMOTE_CMD_ROTATE && act.arg == -2,
          "逆时针 2 格聚合输出 ROTATE -2（实际 arg=%d）", (int)act.arg);
}

static void test_button_short_long_pair(void)
{
    knob_logic_t k;
    knob_logic_init(&k, 0, 0);
    knob_action_t act = {0};

    // 1) 抖动 (<30ms) 忽略
    knob_logic_on_btn(&k, true, 100, &act);
    CHECK(!knob_logic_on_btn(&k, false, 115, &act), "小于 30ms 的按键抖动被忽略");

    // 2) 短按 (200ms) -> SHORT_PRESS
    knob_logic_on_btn(&k, true, 500, &act);
    CHECK(knob_logic_on_btn(&k, false, 700, &act)
          && act.cmd == BLE_REMOTE_CMD_SHORT_PRESS && act.arg == 0,
          "短按 200ms 释放触发 SHORT_PRESS");

    // 3) 长按 (1200ms) -> 释放触发 LONG_PRESS（按住满 1s 不提前误触发）
    knob_logic_on_btn(&k, true, 1000, &act);
    CHECK(!knob_logic_tick(&k, 2000, &act), "按住 1s 期间不提前发长按，为 5s 配对留出通道");
    CHECK(knob_logic_on_btn(&k, false, 2200, &act)
          && act.cmd == BLE_REMOTE_CMD_LONG_PRESS && act.arg == 0,
          "长按 1.2s 释放触发 LONG_PRESS");

    // 4) 超长按 5 秒 -> 按住满 5000ms 立即发 PAIR，松手不再补发长按/短按
    knob_logic_on_btn(&k, true, 3000, &act);
    CHECK(!knob_logic_tick(&k, 7900, &act), "按住 4.9s 尚未达 5s 配对门槛");
    CHECK(knob_logic_tick(&k, 8000, &act)
          && act.cmd == BLE_REMOTE_CMD_PAIR && act.arg == 0,
          "按住满 5.0s 立即触发 PAIR 配对广播");
    CHECK(!knob_logic_on_btn(&k, false, 8300, &act), "5s 配对松手后不重复触发长按/短按");
}

static void test_press_rotate_and_sleep(void)
{
    knob_logic_t k;
    knob_logic_init(&k, 0, 0);
    knob_action_t act = {0};

    // 按住并旋转 2 格 -> 发 PRESS_ROTATE，且松手后屏蔽短/长按
    knob_logic_on_btn(&k, true, 100, &act);
    knob_logic_on_step(&k, +1, 150);
    knob_logic_on_step(&k, +1, 170);
    CHECK(!knob_logic_can_sleep(&k, 180), "按住且有待发旋转期间禁止休眠");
    CHECK(knob_logic_tick(&k, 195, &act)
          && act.cmd == BLE_REMOTE_CMD_PRESS_ROTATE && act.arg == 2,
          "按住旋转触发 PRESS_ROTATE +2（实际 arg=%d）", (int)act.arg);
    CHECK(!knob_logic_on_btn(&k, false, 1200, &act), "按住旋转超过 1s 后松手不误触发长按开关");

    // 休眠门控：松手后 100ms 仍保持活跃，200ms 后允许进入 Sleep
    CHECK(!knob_logic_can_sleep(&k, 1300), "刚松手 100ms 暂不休眠（留足 BLE 突发广播窗口）");
    CHECK(knob_logic_can_sleep(&k, 1450), "空闲超过 200ms 允许进入 CH592F 低功耗休眠");

    // 独立聚合窗口：普通旋转 t=2000，紧接着按住旋转 t=2030，两者必须各自满 45ms 触发
    knob_logic_on_step(&k, +1, 2000);
    knob_logic_on_btn(&k, true, 2020, &act);
    knob_logic_on_step(&k, +1, 2030);
    CHECK(knob_logic_tick(&k, 2046, &act) && act.cmd == BLE_REMOTE_CMD_ROTATE && act.arg == 1,
          "t=2046 普通旋转满 45ms 先触发，未被按住旋转抢占（cmd=0x%02X arg=%d）",
          (unsigned)act.cmd, (int)act.arg);
    CHECK(!knob_logic_tick(&k, 2070, &act), "t=2070 按住旋转未满 45ms 不提前触发");
    CHECK(knob_logic_tick(&k, 2076, &act) && act.cmd == BLE_REMOTE_CMD_PRESS_ROTATE && act.arg == 1,
          "t=2076 按住旋转独立满 45ms 后触发（cmd=0x%02X arg=%d）",
          (unsigned)act.cmd, (int)act.arg);
}

int main(void)
{
    printf("=== knob_logic 主机测试 ===\n\n");
    test_quadrature_and_aggregation();
    test_button_short_long_pair();
    test_press_rotate_and_sleep();
    printf("\n=== 结果: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
