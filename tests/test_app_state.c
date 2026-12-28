// tests/test_app_state.c — app_state 状态机回归测试（PC 上直接跑，不需要硬件）
//
// 覆盖这两轮改动过的语义：
//   1. 调亮度 >0 自动开总开关并点亮
//   2. 两路都调 0 自动关总开关
//   3. 两路全 0 时开总开关 → 各给 1%
//   4. 单路开灯（set_on）一并开总开关，并恢复 prev_pct（无记忆给 50）
//   5. 关总开关时某路调到 0，开总开关后该路保持 0
//   6. 设备名校验（ASCII/长度边界）
//   7. NVS 往返：写盘后重新 init 能读回
//   8. 5 秒合并落盘：改动后 5 秒内不写，过了 5 秒写一次，且只写一次
//   9. 写盘失败后按退避重试，退避期内不每周期重试
//  10. 退避间隔逐次倍增（2s 起）、封顶 30s
//  11. 上电策略三态：全开 / 全关 / 恢复上次
//
// 编译运行见 tests/run_tests.py。
#include <stdio.h>
#include <string.h>

#include "app_state.h"
#include "nvs.h"
#include "esp_timer.h"

static int g_fail = 0;
static int g_pass = 0;

#define CHECK(cond, fmt, ...) do {                                  \
    if (cond) { g_pass++; printf("PASS  " fmt "\n", ##__VA_ARGS__); } \
    else      { g_fail++; printf("FAIL  " fmt "  (%s:%d)\n", ##__VA_ARGS__, __FILE__, __LINE__); } \
} while (0)

static void reset_all(void)
{
    nvs_stub_reset();
    stub_time_reset();
    app_state_init();
}

static app_state_t snap(void)
{
    app_state_t st;
    app_state_snapshot(&st);
    return st;
}

// 1. 调亮度 >0 自动开总开关并点亮（另一路有亮度也同步点亮，与 Web/OLED 一致）
static void test_pct_auto_master(void)
{
    reset_all();
    app_state_set_all(false);          // 默认两路均为 50%、master=0
    app_state_set_pct(0, 35);
    app_state_t st = snap();
    CHECK(st.master == true, "set_pct(35) 打开总开关");
    CHECK(st.lamp[0].on == true && st.lamp[0].pct == 35, "灯1 on=1 pct=35");
    CHECK(st.lamp[1].on == true && st.lamp[1].pct == 50,
          "总开关由关转开时，另一路 pct>0 同步点亮（实际 on=%d pct=%d）",
          st.lamp[1].on, st.lamp[1].pct);

    // 若另一路 pct==0，则保持不亮
    reset_all();
    app_state_set_pct(1, 0);
    app_state_set_all(false);
    app_state_set_pct(0, 35);
    st = snap();
    CHECK(st.lamp[1].on == false && st.lamp[1].pct == 0,
          "总开关由关转开时，另一路 pct==0 保持熄灭（实际 on=%d pct=%d）",
          st.lamp[1].on, st.lamp[1].pct);
}

// 2. 两路都调 0 自动关总开关
static void test_all_zero_turns_off(void)
{
    reset_all();
    app_state_set_pct(0, 40);
    app_state_set_pct(1, 40);
    app_state_set_pct(0, 0);
    app_state_set_pct(1, 0);
    app_state_t st = snap();
    CHECK(st.master == false, "两路调 0 后总开关自动关");
    CHECK(st.lamp[0].on == false && st.lamp[1].on == false, "两路 on 都置 false");
}

// 3. 两路全 0 时开总开关 → 各给 1%（不恢复 prev_pct）
static void test_all_zero_master_on_gives_1pct(void)
{
    reset_all();
    app_state_set_pct(0, 60);
    app_state_set_pct(1, 40);
    app_state_set_pct(0, 0);
    app_state_set_pct(1, 0);      // 此时全 0、master 关
    app_state_set_all(true);
    app_state_t st = snap();
    CHECK(st.master == true, "全 0 开总开关：master=1");
    CHECK(st.lamp[0].pct == 1 && st.lamp[1].pct == 1,
          "全 0 开总开关：两路都给 1%%（实际 %d/%d，不是 60/40）",
          st.lamp[0].pct, st.lamp[1].pct);
    CHECK(st.lamp[0].on && st.lamp[1].on, "全 0 开总开关：两路 on=1");
}

// 4. 单路开灯一并开总开关并恢复 prev_pct
static void test_set_on_restores_prev(void)
{
    reset_all();
    app_state_set_pct(0, 70);
    app_state_set_all(false);          // 关总开关，pct 保留 70
    app_state_set_on(0, true);         // 单路开灯
    app_state_t st = snap();
    CHECK(st.master == true, "set_on(0,true) 一并打开总开关");
    CHECK(st.lamp[0].pct == 70, "set_on 恢复 prev_pct=70（实际 %d）", st.lamp[0].pct);

    // 无记忆时给 50
    reset_all();
    app_state_set_on(1, true);
    st = snap();
    CHECK(st.lamp[1].pct == 50, "无记忆时 set_on 给 50（实际 %d）", st.lamp[1].pct);
}

// 5. 关总开关时某路调到 0 → 开总开关该路保持 0，另一路恢复
static void test_partial_zero_stays_zero(void)
{
    reset_all();
    app_state_set_pct(0, 60);
    app_state_set_pct(1, 40);
    app_state_set_all(false);
    app_state_set_pct(0, 0);           // 关着时把灯1调 0
    app_state_set_all(true);
    app_state_t st = snap();
    CHECK(st.lamp[0].pct == 0 && st.lamp[0].on == false,
          "该路保持 0/不亮（实际 on=%d pct=%d）", st.lamp[0].on, st.lamp[0].pct);
    CHECK(st.lamp[1].pct == 40 && st.lamp[1].on == true,
          "另一路正常恢复 40（实际 on=%d pct=%d）", st.lamp[1].on, st.lamp[1].pct);
}

// 6. 设备名校验
static void test_device_name_valid(void)
{
    CHECK(app_state_device_name_valid("Lampas") == true, "默认名合法");
    CHECK(app_state_device_name_valid("123456789012345678901") == true, "21 字符合法（上限）");
    CHECK(app_state_device_name_valid("1234567890123456789012") == false, "22 字符非法");
    CHECK(app_state_device_name_valid("\xe5\x8f\xb0\xe7\x81\xaf") == false, "中文非法（OLED 只支持 ASCII）");
    CHECK(app_state_device_name_valid("Lamp\tA") == false, "Tab 非法");
    CHECK(app_state_device_name_valid("") == false, "空串非法");
    CHECK(app_state_device_name_valid("Tom's \"Lamp\"") == true, "可打印 ASCII 含引号合法");

    // 保存路径：非法名应被拒绝且不改变原值
    reset_all();
    CHECK(app_state_set_device_name("Good") == true, "保存合法名成功");
    CHECK(app_state_set_device_name("\xe5\x8f\xb0\xe7\x81\xaf") == false, "保存中文名被拒绝");
    char buf[24];
    app_state_get_device_name(buf, sizeof(buf));
    CHECK(strcmp(buf, "Good") == 0, "拒绝后原值不变（实际 '%s'）", buf);
}

// 7. NVS 往返：写盘后重新 init 能读回
static void test_persist_roundtrip(void)
{
    reset_all();
    app_state_set_pct(0, 33);
    app_state_set_pct(1, 77);
    app_state_set_all(false);          // pct 保留
    app_state_flush_now();             // 强制落盘

    app_state_init();                  // 重新加载（模拟重启）
    app_state_t st = snap();
    CHECK(st.lamp[0].pct == 33, "重启后灯1 pct=33（实际 %d）", st.lamp[0].pct);
    CHECK(st.lamp[1].pct == 77, "重启后灯2 pct=77（实际 %d）", st.lamp[1].pct);
    CHECK(st.master == false, "重启后 master=0");
}

// 8. 5 秒合并落盘：改动后 5 秒内不写，过了 5 秒写一次，且只写一次
static void test_persist_debounce(void)
{
    reset_all();
    nvs_stub_reset_counters();

    app_state_set_pct(0, 20);          // 触发 dirty，记录 s_last_change_us
    // 4 秒内多次 tick：都不该写盘
    for (int i = 0; i < 8; i++) {
        stub_time_advance_us(500 * 1000);   // 共推进 4s
        app_state_persist_tick();
    }
    CHECK(nvs_stub_blob_write_count() == 0,
          "4 秒内不写盘（实际写了 %d 次）", nvs_stub_blob_write_count());

    // 再推进 2 秒（累计 6s > 5s）：应写一次
    stub_time_advance_us(2000 * 1000);
    app_state_persist_tick();
    CHECK(nvs_stub_blob_write_count() == 1,
          "超过 5 秒写一次（实际 %d 次）", nvs_stub_blob_write_count());

    // 继续 tick：已不 dirty，不该再写
    for (int i = 0; i < 5; i++) {
        stub_time_advance_us(1000 * 1000);
        app_state_persist_tick();
    }
    CHECK(nvs_stub_blob_write_count() == 1,
          "写成功后不再重复写（实际 %d 次）", nvs_stub_blob_write_count());
}

// 9. 写盘失败后按退避重试，且失败期间不每周期狂刷
static void test_persist_retry_backoff(void)
{
    reset_all();
    nvs_stub_reset_counters();

    app_state_set_pct(0, 25);
    stub_time_advance_us(6 * 1000 * 1000);   // 超过 5s

    nvs_stub_fail_next(1);                   // 让第一次写失败
    app_state_persist_tick();                // 这次失败，进入退避
    // 失败后再紧接几次 tick：退避期内不该重试（写次数保持 0 次成功）
    for (int i = 0; i < 5; i++) {
        stub_time_advance_us(100 * 1000);    // 共 0.5s，小于 2s 退避
        app_state_persist_tick();
    }
    CHECK(nvs_stub_blob_write_count() == 0,
          "失败后 0.5s 内不重试（成功写入 %d 次）", nvs_stub_blob_write_count());

    // 越过退避期：应重试并成功
    stub_time_advance_us(2 * 1000 * 1000);
    app_state_persist_tick();
    CHECK(nvs_stub_blob_write_count() == 1,
          "退避结束后重试成功（成功写入 %d 次）", nvs_stub_blob_write_count());
}

// 10. 退避间隔逐次倍增、封顶 30s：持续写失败，量出相邻两次尝试之间的间隔
static void test_persist_backoff_schedule(void)
{
    reset_all();
    app_state_set_pct(0, 25);
    nvs_stub_fail_next(100000);              // 接下来的写盘全部失败

    // 5s 合并窗口过去后每 100ms tick 一次（各档间隔都是 100ms 的整数倍），
    // 记下每次写盘尝试落在第几个 tick，相邻两次尝试相差的 tick 数就是退避间隔
    const int expect_ms[] = { 2000, 4000, 8000, 16000, 30000, 30000 };
    const int n = (int)(sizeof(expect_ms) / sizeof(expect_ms[0]));
    int prev_tick = 0;
    int seen = 0;
    for (int tick = 1; seen < n + 1 && tick <= 1000; tick++) {
        stub_time_advance_us(100 * 1000);
        app_state_persist_tick();
        if (nvs_stub_blob_attempt_count() != seen + 1) continue;
        if (seen > 0) {
            CHECK((tick - prev_tick) * 100 == expect_ms[seen - 1],
                  "第 %d 次失败后的退避间隔 %d ms（期望 %d ms）",
                  seen, (tick - prev_tick) * 100, expect_ms[seen - 1]);
        }
        prev_tick = tick;
        seen++;
    }
    CHECK(seen == n + 1, "共量到 %d 次写盘尝试（期望 %d 次）", seen, n + 1);
}

// 11. 上电策略三态
static void test_boot_mode(void)
{
    // 全开
    reset_all();
    CHECK(app_state_set_boot_mode(BOOT_ALL_ON) == true, "设置 BOOT_ALL_ON 成功");
    app_state_init();
    CHECK(app_state_master_on() == true, "BOOT_ALL_ON: 上电 master=1");
    {
        // 只看总开关不够：分支如果只把 master 置真而不点亮灯，总开关显示开、灯却不亮
        app_state_t st = snap();
        CHECK(st.lamp[0].on && st.lamp[1].on, "BOOT_ALL_ON: 两路都点亮（on=%d/%d）",
              st.lamp[0].on, st.lamp[1].on);
    }

    // 全关：先存下「总开关开」的状态再上电。
    // 上电默认就是总开关关，不先存一个开的状态，这条断言在全关策略失效时照样通过。
    reset_all();
    app_state_set_pct(0, 55);          // master 变 1
    app_state_flush_now();
    CHECK(app_state_set_boot_mode(BOOT_ALL_OFF) == true, "设置 BOOT_ALL_OFF 成功");
    app_state_init();
    CHECK(app_state_master_on() == false, "BOOT_ALL_OFF: 上电 master=0");

    // 恢复上次
    reset_all();
    app_state_set_boot_mode(BOOT_RESTORE);
    app_state_set_pct(0, 55);          // master 变 1
    app_state_flush_now();
    app_state_init();                  // 重新上电
    CHECK(app_state_master_on() == true, "BOOT_RESTORE: 恢复上次 master=1");
    app_state_t st = snap();
    CHECK(st.lamp[0].pct == 55, "BOOT_RESTORE: 恢复亮度 55（实际 %d）", st.lamp[0].pct);
}

// 12. 通道 Y/W 位置调换持久化
static void test_lamp_swap(void)
{
    reset_all();
    CHECK(app_state_get_lamp_swap() == false, "默认 lamp_swap=false (Y/W)");
    CHECK(app_state_set_lamp_swap(true) == true, "设置 lamp_swap=true 成功");
    CHECK(app_state_get_lamp_swap() == true, "当前 lamp_swap=true");

    // 模拟重启，应从 NVS 恢复 true
    app_state_init();
    CHECK(app_state_get_lamp_swap() == true, "重启后恢复 lamp_swap=true (W/Y)");

    // 恢复 false 并验证重启
    CHECK(app_state_set_lamp_swap(false) == true, "恢复 lamp_swap=false 成功");
    app_state_init();
    CHECK(app_state_get_lamp_swap() == false, "重启后恢复 lamp_swap=false (Y/W)");

    // OLED 180° 翻转持久化
    CHECK(app_state_get_oled_flip() == false, "默认 oled_flip=false");
    CHECK(app_state_set_oled_flip(true) == true, "设置 oled_flip=true 成功");
    app_state_init();
    CHECK(app_state_get_oled_flip() == true, "重启后恢复 oled_flip=true");
    CHECK(app_state_set_oled_flip(false) == true, "恢复 oled_flip=false 成功");
    app_state_init();
    CHECK(app_state_get_oled_flip() == false, "重启后恢复 oled_flip=false");

    // OLED 开屏动画风格持久化与越界校验
    CHECK(app_state_get_boot_style() == 0, "默认 boot_style=0");
    CHECK(app_state_set_boot_style(2) == true, "设置 boot_style=2 成功");
    app_state_init();
    CHECK(app_state_get_boot_style() == 2, "重启后恢复 boot_style=2");
    CHECK(app_state_set_boot_style(APP_BOOT_STYLE_COUNT) == false, "越界 boot_style 被拒绝");
    CHECK(app_state_get_boot_style() == 2, "越界设置失败后保持原值 2");
    CHECK(app_state_set_boot_style(0) == true, "恢复 boot_style=0 成功");
    app_state_init();
    CHECK(app_state_get_boot_style() == 0, "重启后恢复 boot_style=0");

    // OLED 自动熄屏时间持久化与范围校验
    CHECK(app_state_get_oled_sleep_sec() == APP_OLED_SLEEP_DEFAULT_SEC, "默认熄屏时间 15s");
    CHECK(app_state_set_oled_sleep_sec(60) == true, "设置熄屏时间 60s 成功");
    app_state_init();
    CHECK(app_state_get_oled_sleep_sec() == 60, "重启后恢复熄屏时间 60s");
    CHECK(app_state_set_oled_sleep_sec(0) == true, "设置常亮 (0s) 成功");
    app_state_init();
    CHECK(app_state_get_oled_sleep_sec() == 0, "重启后恢复常亮 (0s)");
    CHECK(app_state_set_oled_sleep_sec(3) == false, "小于 5s 的熄屏时间被拒绝");
    CHECK(app_state_set_oled_sleep_sec(4000) == false, "大于 3600s 的熄屏时间被拒绝");
    CHECK(app_state_get_oled_sleep_sec() == 0, "越界设置失败后保持原值 0");
}

// 13. 快捷场景预设持久化与校验
static void test_presets(void)
{
    reset_all();
    app_preset_t list[APP_PRESET_MAX];
    int n = app_state_get_presets(list, APP_PRESET_MAX);
    CHECK(n == 4, "默认返回 4 个内置预设（实际 %d）", n);
    CHECK(list[0].y == 5 && list[0].w == 0, "默认第 1 项为夜灯 5/0（实际 %d/%d）",
          list[0].y, list[0].w);

    // 保存自定义预设并模拟重启读回
    app_preset_t custom[2] = {
        { "Coding", 30, 90 },
        { "Movie",  20, 0  },
    };
    CHECK(app_state_set_presets(custom, 2) == true, "保存 2 个自定义预设成功");
    app_state_init();
    n = app_state_get_presets(list, APP_PRESET_MAX);
    CHECK(n == 2, "重启后读回 2 个预设（实际 %d）", n);
    CHECK(strcmp(list[0].name, "Coding") == 0 && list[0].y == 30 && list[0].w == 90,
          "自定义预设 0 名称与数值完整保留");
    CHECK(strcmp(list[1].name, "Movie") == 0 && list[1].y == 20 && list[1].w == 0,
          "自定义预设 1 名称与数值完整保留");

    // 非法输入拒绝（空名、超 100%、数量超上限）
    app_preset_t bad_name = { "", 50, 50 };
    app_preset_t bad_pct  = { "Hi", 101, 50 };
    CHECK(app_state_set_presets(&bad_name, 1) == false, "空名预设被拒绝");
    CHECK(app_state_set_presets(&bad_pct, 1) == false, "亮度 >100 预设被拒绝");
    CHECK(app_state_set_presets(custom, APP_PRESET_MAX + 1) == false, "超出上限数量被拒绝");
}

// 14. 无线遥控器 ID 绑定与解绑持久化（单设备兼容 + 多设备列表）
static void test_remote_id(void)
{
    reset_all();
    CHECK(app_state_get_remote_id() == 0, "默认未绑定 remote_id=0");
    CHECK(app_state_set_remote_id(0xDEADBEEFu) == true, "保存单设备 remote_id 成功");
    app_state_init();
    CHECK(app_state_get_remote_id() == 0xDEADBEEFu, "重启后恢复 remote_id=0xDEADBEEF");

    // 多设备列表持久化（旋钮 + 魔杖）
    uint32_t pair[2] = { 0x11111111u, 0x22222222u };
    CHECK(app_state_set_remote_ids(pair, 2) == true, "保存 2 个遥控器 ID 成功");
    app_state_init();
    uint32_t out[APP_REMOTE_MAX] = {0};
    int n = app_state_get_remote_ids(out, APP_REMOTE_MAX);
    CHECK(n == 2 && out[0] == 0x11111111u && out[1] == 0x22222222u,
          "重启后完整读回 2 个遥控器 ID（实际 %d）", n);
    CHECK(app_state_get_remote_id() == 0x11111111u, "兼容接口返回首个 ID");

    // 非法输入校验：含 0 或超上限
    uint32_t bad_zero[2] = { 0x11111111u, 0u };
    CHECK(app_state_set_remote_ids(bad_zero, 2) == false, "含 0 的遥控器列表被拒绝");
    CHECK(app_state_set_remote_ids(pair, APP_REMOTE_MAX + 1) == false, "超上限数量被拒绝");

    // 清空解绑
    CHECK(app_state_set_remote_id(0) == true, "解绑（清空）成功");
    app_state_init();
    CHECK(app_state_get_remote_ids(out, APP_REMOTE_MAX) == 0, "重启后确认列表已清空");

    // 无线遥控手势映射配置持久化与越界校验 + 两路同时选中校验
    CHECK(app_state_select(LAMP_SEL_BOTH) == true, "支持选中两路同时 (LAMP_SEL_BOTH=2)");
    CHECK(snap().selected == LAMP_SEL_BOTH, "selected 已更新为两路同时");
    app_state_select(0);

    app_remote_cfg_t cfg;
    app_state_get_remote_cfg(&cfg);
    CHECK(cfg.flip_power == 1 && cfg.flat_rot == APP_REM_ROT_SELECTED
          && cfg.edge_flick == APP_REM_BTN_SWITCH_CH
          && cfg.btn_dblclick == APP_REM_BTN_NEXT_PRESET
          && cfg.btn_click == APP_REM_BTN_TOGGLE_BOTH
          && cfg.edge_preset == 0,
          "默认手势映射符合预期");
    cfg.flat_rot = APP_REM_ROT_BRIGHT_ALL;
    cfg.edge_preset = 1;
    CHECK(app_state_set_remote_cfg(&cfg) == true, "保存自定义手势映射成功");
    app_state_init();
    app_remote_cfg_t cfg2;
    app_state_get_remote_cfg(&cfg2);
    CHECK(cfg2.flat_rot == APP_REM_ROT_BRIGHT_ALL && cfg2.edge_preset == 1,
          "重启后恢复自定义手势映射");
    cfg2.flat_rot = APP_REM_ROT_COUNT;
    CHECK(app_state_set_remote_cfg(&cfg2) == false, "越界手势映射被拒绝");
}

// 15. 延迟快速落盘（flush_soon）：渐变期间不写盘，到点后立即落盘一次
static void test_persist_flush_soon(void)
{
    reset_all();
    nvs_stub_reset_counters();

    app_state_set_all(true);
    app_state_flush_soon(600);

    // 400ms 内不应写盘（让关灯/开灯渐灭动画无卡顿走完）
    stub_time_advance_us(400 * 1000);
    app_state_persist_tick();
    CHECK(nvs_stub_blob_write_count() == 0,
          "flush_soon(600) 在 400ms 内不阻塞写盘（实际 %d 次）", nvs_stub_blob_write_count());

    // 满 600ms 后立刻落盘（不必等到 5s 合并窗口）
    stub_time_advance_us(250 * 1000);
    app_state_persist_tick();
    CHECK(nvs_stub_blob_write_count() == 1,
          "flush_soon(600) 到点后自动落盘（实际 %d 次）", nvs_stub_blob_write_count());

    // 后续不再重复写
    stub_time_advance_us(6 * 1000 * 1000);
    app_state_persist_tick();
    CHECK(nvs_stub_blob_write_count() == 1,
          "flush_soon 落盘后不重复写（实际 %d 次）", nvs_stub_blob_write_count());
}

static int s_cb_count = 0;
static void count_cb(void) { s_cb_count++; }

// 16. 双路原子设亮度（单次回调 + 关灯态点同名预设也能点亮 + 全 0 自动关总开关）
static void test_set_both_pct_atomic(void)
{
    reset_all();
    s_cb_count = 0;
    app_state_set_change_cb(count_cb);

    CHECK(app_state_set_both_pct(80, 15) == true, "原子设置 (80,15) 返回 true");
    CHECK(s_cb_count == 1, "双路同时改动仅触发 1 次状态回调（实际 %d 次）", s_cb_count);
    app_state_t st = snap();
    CHECK(st.master && st.lamp[0].on && st.lamp[1].on && st.lamp[0].pct == 80 && st.lamp[1].pct == 15,
          "双路同步更新为 (80,15) 且总开关打开");

    // 关总开关后再点相同数值预设 (80,15)：必须重新点亮总开关与两路
    app_state_set_all(false);
    s_cb_count = 0;
    CHECK(app_state_set_both_pct(80, 15) == true, "关灯态点同数值预设 (80,15) 触发变更");
    st = snap();
    CHECK(st.master && st.lamp[0].on && st.lamp[1].on && s_cb_count == 1,
          "关灯态点同数值预设成功开灯且仅回调 1 次");

    // 原子设 (0, 0) 自动关总开关并保留 prev_pct
    CHECK(app_state_set_both_pct(0, 0) == true, "原子设 (0,0) 返回 true");
    st = snap();
    CHECK(!st.master && !st.lamp[0].on && !st.lamp[1].on &&
          st.lamp[0].prev_pct == 80 && st.lamp[1].prev_pct == 15,
          "原子设 (0,0) 关闭总开关且保留原记忆亮度 (80/15)");

    app_state_set_change_cb(NULL);
}

// 17. R-06 / R-07 回归：关灯态 set_pct 同值必须能点亮；两路单关后 master 同步关闭；负数 boot_mode 防护
static void test_pct_same_value_and_single_off_master(void)
{
    // R-06a: 总开关关着，通道 0 保留 100%，再调 set_pct(0, 100) 必须重新点亮
    reset_all();
    app_state_set_pct(0, 100);
    app_state_set_pct(1, 0);
    app_state_set_all(false);
    s_cb_count = 0;
    app_state_set_change_cb(count_cb);
    CHECK(app_state_set_pct(0, 100) == true, "关灯态 set_pct(0,100) 同值仍返回 true");
    app_state_t st = snap();
    CHECK(st.master == true && st.lamp[0].on == true && st.lamp[0].pct == 100 && s_cb_count == 1,
          "关灯态 set_pct(0,100) 成功点亮且回调 1 次（master=%d on=%d cb=%d）",
          st.master, st.lamp[0].on, s_cb_count);
    CHECK(st.lamp[1].on == false && st.lamp[1].pct == 0,
          "另一路 pct==0 仍保持熄灭");

    // R-06b: 总开关开着，通道 0 被单关 (on=0, pct=50)，再 set_pct(0, 50) 必须重新点亮该路
    reset_all();
    app_state_set_pct(0, 50);
    app_state_set_pct(1, 40);
    app_state_set_on(0, false);
    CHECK(app_state_set_pct(0, 50) == true, "单路关态 set_pct(0,50) 同值仍返回 true");
    st = snap();
    CHECK(st.master == true && st.lamp[0].on == true && st.lamp[0].pct == 50,
          "单路关态 set_pct(0,50) 成功点亮该路（on=%d pct=%d）", st.lamp[0].on, st.lamp[0].pct);

    // R-07: 两路分别 set_on(i, false) 关闭后，master 必须同步变为 false（且保留 pct）
    reset_all();
    app_state_set_pct(0, 60);
    app_state_set_pct(1, 40);
    CHECK(app_state_set_on(0, false) == true, "单关通道 0 成功");
    st = snap();
    CHECK(st.master == true && !st.lamp[0].on && st.lamp[1].on,
          "仅关通道 0 时总开关仍为 ON 且通道 1 保持点亮");
    CHECK(app_state_set_on(1, false) == true, "单关通道 1 成功");
    st = snap();
    CHECK(st.master == false && !st.lamp[0].on && !st.lamp[1].on &&
          st.lamp[0].pct == 60 && st.lamp[1].pct == 40,
          "两路都单关后总开关同步关闭且保留亮度（master=%d pct=%d/%d）",
          st.master, st.lamp[0].pct, st.lamp[1].pct);

    // R-08: 负数枚举值调用 boot_mode 不应写入 0xFF
    reset_all();
    CHECK(app_state_set_boot_mode((app_boot_mode_t)-1) == true, "非法负数 boot_mode 被夹取保存");
    CHECK(app_state_get_boot_mode() == BOOT_RESTORE, "非法负数 boot_mode 读回为 BOOT_RESTORE");

    app_state_set_change_cb(NULL);
}

int main(void)
{
    printf("=== app_state 状态机回归测试 ===\n\n");

    test_pct_auto_master();
    test_all_zero_turns_off();
    test_all_zero_master_on_gives_1pct();
    test_set_on_restores_prev();
    test_partial_zero_stays_zero();
    test_device_name_valid();
    test_persist_roundtrip();
    test_persist_debounce();
    test_persist_retry_backoff();
    test_persist_backoff_schedule();
    test_boot_mode();
    test_lamp_swap();
    test_presets();
    test_remote_id();
    test_persist_flush_soon();
    test_set_both_pct_atomic();
    test_pct_same_value_and_single_off_master();

    printf("\n=== 结果: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
