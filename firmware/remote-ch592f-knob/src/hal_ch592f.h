// hal_ch592f.h — CH592F 硬件抽象层接口（将 WCH EVT SDK / TMOS / BLE 广播与业务逻辑隔离）
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

// 参考引脚分配（可按实际 PCB 走线调整，均位于支持休眠唤醒的 GPIOA/GPIOB）
#define CH592_PIN_EC11_A    4   // PA4（外接 100k~470k 上拉 + 10nF 硬件去抖）
#define CH592_PIN_EC11_B    5   // PA5（外接 100k~470k 上拉 + 10nF 硬件去抖）
#define CH592_PIN_EC11_KEY  6   // PA6（按键低有效）
#define CH592_PIN_LED       8   // PA8（可选状态指示灯，低/高有效按电路调整）

// 初始化系统时钟、内置 DC-DC、RTC、EC11 GPIO 与 BLE 广播器（0 dBm）
void hal_ch592_init(void);

// 读取 CH592F 芯片唯一 ID 低 32 位（不可为 0，作为 BLE 协议 dev_id）
uint32_t hal_ch592_get_uid32(void);

// 单调运行时间（毫秒，基于 32.768 kHz RTC）
int64_t hal_ch592_uptime_ms(void);

// 读取 EC11 当前 2-bit 状态（bit1=A, bit0=B）与按键状态（true=按下）
uint8_t hal_ch592_read_ab(void);
bool    hal_ch592_read_btn(void);

// 通过 Legacy ADV_NONCONN_IND（37/38/39 信道，20ms 间隔）突发广播 14B Manufacturer Data
// duration_ms: 离散指令建议 150ms（~6~8 帧），连续旋转中间帧建议 70ms（~3 帧）
void hal_ch592_ble_adv_burst(const uint8_t mfg14[14], uint16_t duration_ms);

// 状态 LED 脉冲提示（ms）
void hal_ch592_led_pulse(uint16_t ms);

// 进入低功耗 Sleep + RTC（~1.5 uA）：
// 休眠前读取 A/B/KEY 当前电平，动态将中断唤醒边沿设为“相反边沿”，
// 防止半定位 EC11 在静止导通态产生持续上拉漏电。
void hal_ch592_enter_sleep(void);
