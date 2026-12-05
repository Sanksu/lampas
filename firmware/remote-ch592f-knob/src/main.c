// main.c — Lampas CH592F 超低功耗无线旋钮主程序框架
// 复用跨端共享协议 firmware/common/ble_remote_proto.[ch] + 纯 C11 交互状态机 knob_logic.[ch]
#include "ble_remote_proto.h"
#include "knob_logic.h"
#include "hal_ch592f.h"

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

    // 连续旋转中间包突发 70ms (~3 帧) 兼顾跟手与省电；离散指令/配对突发 150ms (~7 帧) 保证送达
    bool is_rot = (act->cmd == BLE_REMOTE_CMD_ROTATE || act->cmd == BLE_REMOTE_CMD_PRESS_ROTATE);
    hal_ch592_ble_adv_burst(mfg, is_rot ? 70u : 150u);
    hal_ch592_led_pulse(act->cmd == BLE_REMOTE_CMD_PAIR ? 120u : 20u);
}

int main(void)
{
    hal_ch592_init();
    s_dev_id = hal_ch592_get_uid32();

    knob_logic_t knob;
    knob_logic_init(&knob, hal_ch592_read_ab(), hal_ch592_uptime_ms());

    while (1) {
        int64_t now = hal_ch592_uptime_ms();
        knob_action_t act;

        // 1) 采样 EC11 正交相位与按键
        knob_logic_on_ab(&knob, hal_ch592_read_ab(), now);
        if (knob_logic_on_btn(&knob, hal_ch592_read_btn(), now, &act)) {
            send_knob_action(&act);
        }

        // 2) 推进 45ms 旋转聚合与 5s 超长按配对
        if (knob_logic_tick(&knob, now, &act)) {
            send_knob_action(&act);
        }

        // 3) 无待发事件且空闲满 200ms -> 挂相反边沿中断并进入 Sleep (~1.5 uA)
        if (knob_logic_can_sleep(&knob, now)) {
            hal_ch592_enter_sleep();
        }
    }
    return 0;
}
