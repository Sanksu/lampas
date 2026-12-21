// test_ec11.c — 主板 EC11 编码器驱动宿主机单元测试
#include "ec11.h"
#include "app_config.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include <stdio.h>
#include <string.h>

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

static void set_ab(uint8_t ab)
{
    stub_gpio_set_level(PIN_EC11_A, (ab >> 1) & 1);
    stub_gpio_set_level(PIN_EC11_B, ab & 1);
}

static void step_ab(uint8_t ab)
{
    set_ab(ab);
    stub_time_advance_us(1000); // 1ms 采样周期
}

static int drain_events(ec11_event_t *buf, int max_n)
{
    int n = 0;
    ec11_event_t e;
    while ((e = ec11_poll()) != EC11_EVT_NONE) {
        if (buf && n < max_n) buf[n] = e;
        n++;
    }
    return n;
}

// 全定位 EC11：1 个机械刻度 = 1 完整正交周期（4 个状态跳变）
// 顺时针（QUAD_TABLE +1 方向）：11 -> 01 -> 00 -> 10 -> 11
static void feed_cw_detent(void)
{
    const uint8_t seq[4] = { 1, 0, 2, 3 };
    for (int i = 0; i < 4; i++) step_ab(seq[i]);
}

// 逆时针（QUAD_TABLE -1 方向）：11 -> 10 -> 00 -> 01 -> 11
static void feed_ccw_detent(void)
{
    const uint8_t seq[4] = { 2, 0, 1, 3 };
    for (int i = 0; i < 4; i++) step_ab(seq[i]);
}

static void scenario_normal(void)
{
    stub_time_reset();
    stub_gpio_reset();
    set_ab(3); // 静止定位点 A=1, B=1
    stub_gpio_set_level(PIN_EC11_KEY, 1);

    CHECK(!ec11_boot_key_held(), "上电未按按键时 ec11_boot_key_held() 为 false");
    CHECK(ec11_init(), "ec11_init() 初始化成功");
    stub_time_advance_us(5000);
    CHECK(drain_events(NULL, 0) == 0, "静止无操作时不产生任何事件");

    // 1) 顺时针拧 1 个刻度 -> 必须只产生 1 个 CW 事件（不能被判为两格）
    ec11_event_t evts[16];
    feed_cw_detent();
    int n = drain_events(evts, 16);
    CHECK(n == 1 && evts[0] == EC11_EVT_ROTATE_CW,
          "顺时针 1 个刻度仅触发 1 次 ROTATE_CW（实际 %d 次）", n);

    // 2) 逆时针拧 1 个刻度 -> 必须只产生 1 个 CCW 事件
    feed_ccw_detent();
    n = drain_events(evts, 16);
    CHECK(n == 1 && evts[0] == EC11_EVT_ROTATE_CCW,
          "逆时针 1 个刻度仅触发 1 次 ROTATE_CCW（实际 %d 次）", n);

    // 3) 连续顺时针拧 3 个刻度 -> 恰好 3 次 CW
    feed_cw_detent();
    feed_cw_detent();
    feed_cw_detent();
    n = drain_events(evts, 16);
    CHECK(n == 3 && evts[0] == EC11_EVT_ROTATE_CW && evts[1] == EC11_EVT_ROTATE_CW &&
          evts[2] == EC11_EVT_ROTATE_CW,
          "连续顺时针 3 个刻度触发 3 次 ROTATE_CW（实际 %d 次）", n);

    // 4) 半格晃动后回弹原位（11 -> 01 -> 00 -> 01 -> 11）-> 0 次事件
    step_ab(1);
    step_ab(0);
    step_ab(1);
    step_ab(3);
    n = drain_events(evts, 16);
    CHECK(n == 0, "半格晃动回弹原定位不误触发旋转（实际 %d 次）", n);

    // 5) 拧 1 个刻度带触点弹跳（11 -> 01 -> 11 -> 01 -> 00 -> 10 -> 11 -> 10 -> 11）-> 仍只触发 1 次 CW
    const uint8_t bounce_seq[] = { 1, 3, 1, 0, 2, 3, 2, 3 };
    for (size_t i = 0; i < sizeof(bounce_seq); i++) step_ab(bounce_seq[i]);
    n = drain_events(evts, 16);
    CHECK(n == 1 && evts[0] == EC11_EVT_ROTATE_CW,
          "单刻度含边沿弹跳仍精确触发 1 次 ROTATE_CW（实际 %d 次）", n);

    // 6) 短按（按住 100ms 释放）-> SHORT_PRESS
    stub_gpio_set_level(PIN_EC11_KEY, 0);
    stub_time_advance_us(100 * 1000);
    stub_gpio_set_level(PIN_EC11_KEY, 1);
    stub_time_advance_us(40 * 1000);
    n = drain_events(evts, 16);
    CHECK(n == 1 && evts[0] == EC11_EVT_SHORT_PRESS,
          "短按 100ms 释放触发 SHORT_PRESS（实际 %d 次）", n);

    // 7) 长按（按住 650ms）-> 按住期间即触发 LONG_PRESS，释放不补发短按
    stub_gpio_set_level(PIN_EC11_KEY, 0);
    stub_time_advance_us(650 * 1000);
    n = drain_events(evts, 16);
    CHECK(n == 1 && evts[0] == EC11_EVT_LONG_PRESS,
          "长按 650ms 触发 LONG_PRESS（实际 %d 次）", n);
    stub_gpio_set_level(PIN_EC11_KEY, 1);
    stub_time_advance_us(50 * 1000);
    n = drain_events(evts, 16);
    CHECK(n == 0, "长按释放后不补发短按（实际 %d 次）", n);
}

static void scenario_boot_held_and_non_idle_ab(void)
{
    stub_time_reset();
    stub_gpio_reset();
    // 模拟上电瞬间停在 A=0, B=1 (ab=1) 且按键按住
    set_ab(1);
    stub_gpio_set_level(PIN_EC11_KEY, 0);

    CHECK(ec11_boot_key_held(), "上电按住按键时 ec11_boot_key_held() 为 true");
    CHECK(ec11_init(), "非默认初始电平下 ec11_init() 初始化成功");

    // 持续按住 800ms 再松手：本次按住已用于临时热点，不应触发长按或短按
    stub_time_advance_us(800 * 1000);
    stub_gpio_set_level(PIN_EC11_KEY, 1);
    stub_time_advance_us(50 * 1000);
    ec11_event_t evts[16];
    int n = drain_events(evts, 16);
    CHECK(n == 0, "上电按住按键并松开不误触发短/长按（实际 %d 次）", n);

    // 从初始 ab=1 开始顺时针走 3 步（0 -> 2 -> 3）仍不足 4 步，不应提前触发；
    // 第 4 步（-> 1）才正好满 1 格触发 1 次 CW（验证 s_prev_ab 正确按初始硬件电平初始化）
    step_ab(0);
    step_ab(2);
    step_ab(3);
    n = drain_events(evts, 16);
    CHECK(n == 0, "从初始 ab=01 走 3 步不足 1 格不提前触发（实际 %d 次）", n);

    step_ab(1);
    n = drain_events(evts, 16);
    CHECK(n == 1 && evts[0] == EC11_EVT_ROTATE_CW,
          "从初始 ab=01 走满 4 步恰好触发 1 次 ROTATE_CW（实际 %d 次）", n);
}

int main(int argc, char **argv)
{
    const char *sc = (argc > 1) ? argv[1] : "normal";
    if (strcmp(sc, "normal") == 0) {
        scenario_normal();
    } else if (strcmp(sc, "boot") == 0) {
        scenario_boot_held_and_non_idle_ab();
    } else {
        fprintf(stderr, "未知场景: %s\n", sc);
        return 2;
    }
    printf("=== ec11(%s): %d passed, %d failed ===\n", sc, g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
