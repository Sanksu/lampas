// main.c — Lampas CH592F 超低功耗无线旋钮主程序
// 复用跨端共享协议 firmware/common/ble_remote_proto.[ch] + 纯 C11 交互状态机 knob_logic.[ch]
#include "ble_remote_proto.h"
#include "knob_logic.h"
#include "hal_ch592f.h"

#ifdef CH59X_EVT_SDK
#include "CH59x_common.h"
#define KNOB_HIGH_CODE __HIGH_CODE __attribute__((noinline))
#else
#define KNOB_HIGH_CODE
#endif

static uint32_t s_dev_id = 0;
static uint16_t s_seq = 0;

static void send_knob_action(const knob_action_t *act)
{
    uint8_t mfg[BLE_REMOTE_PAYLOAD_LEN];
    ble_remote_frame_t frame = {
        .dev_id = s_dev_id,
        .seq    = ++s_seq,
        .cmd    = act->cmd,
        .arg    = act->arg,
    };
    ble_remote_encode(&frame, mfg);

    // 连续旋转突发 100ms（连转热更新、末帧满发 ~5 帧）；离散按键突发 220ms（~11 帧）；
    // 配对广播突发 1000ms（~50 帧，抵御台灯开配对页时的 Wi-Fi 突发）并长亮 LED 400ms 明确提示
    bool is_rot = (act->cmd == BLE_REMOTE_CMD_ROTATE || act->cmd == BLE_REMOTE_CMD_PRESS_ROTATE);
    uint16_t adv_ms = (act->cmd == BLE_REMOTE_CMD_PAIR) ? 1000u : (is_rot ? 100u : 220u);
    uint16_t led_ms = (act->cmd == BLE_REMOTE_CMD_PAIR) ? 400u  : (is_rot ? 20u  : 25u);
    hal_ch592_ble_adv_burst(mfg, adv_ms);
    hal_ch592_led_pulse(led_ms);
}

KNOB_HIGH_CODE
static void knob_main_loop(knob_logic_t *knob)
{
    while (1) {
        hal_ch592_poll();

        int64_t now = hal_ch592_uptime_ms();
        knob_action_t act;

        // 1) 优先消费 GPIOB 中断捕获的每一拍正交边沿，再兜底读取当前电平
        uint8_t ab;
        while (hal_ch592_pop_ab(&ab)) {
            knob_logic_on_ab(knob, ab, now);
        }
        knob_logic_on_ab(knob, hal_ch592_read_ab(), now);

        if (knob_logic_on_btn(knob, hal_ch592_read_btn(), now, &act)) {
            send_knob_action(&act);
        }

        // 2) 推进 45ms 旋转聚合与 5s 超长按配对
        if (knob_logic_tick(knob, now, &act)) {
            send_knob_action(&act);
        }

        // 3) 状态机与 BLE/LED 均空闲满 200ms -> 挂相反边沿中断并进入 Sleep (~1.5 uA)
        if (knob_logic_can_sleep(knob, now) && hal_ch592_can_sleep()) {
            hal_ch592_enter_sleep();
        }
    }
}

int main(void)
{
    hal_ch592_init();
    s_dev_id = hal_ch592_get_uid32();

    knob_logic_t knob;
    knob_logic_init(&knob, hal_ch592_read_ab(), hal_ch592_uptime_ms());
    knob_main_loop(&knob);
    return 0;
}
