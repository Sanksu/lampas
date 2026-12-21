// hal_ch592f.h — CH592F 硬件抽象层接口（将 WCH EVT SDK / TMOS / BLE 广播与业务逻辑隔离）
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

// 实际 PCB / 开发板引脚分配：EC11 A/B/BUTTON 位于 GPIOB（PB0..PB15 均支持休眠唤醒，共用 GPIO_B_IRQn）
// 注意：PB14/PB15 复用 WCH 两线调试口（SWCLK/SWDIO），用 WCHISPStudio USB 烧录时保持关闭两线仿真调试接口即可作普通 GPIO
#define CH592_PIN_EC11_A    14  // PB14 -> EC11_A（外接上拉，顺时针调亮）
#define CH592_PIN_EC11_B    15  // PB15 -> EC11_B（外接上拉，与 PB14 对调对齐方向）
#define CH592_PIN_EC11_KEY  13  // PB13 -> EC11_BUTTON（低电平有效，启用片内上拉防 KY-040 等无 SW 上拉模块浮空）
#define CH592_PIN_LED       8   // PA8（GPIOA，可选状态指示灯，默认低电平点亮）

// 0=A/B 外部已有上拉电阻（采用浮空输入防叠加漏电，KEY 始终启用片内上拉且空闲零漏电）；1=A/B 也启用片内上拉
#ifndef CH592_EC11_USE_INT_PU
#define CH592_EC11_USE_INT_PU   0
#endif

// 1=启用 PA8 状态指示灯脉冲；0=关闭（节省引脚与功耗）
#ifndef CH592_LED_ENABLE
#define CH592_LED_ENABLE        1
#endif

// 1=低电平点亮（多数 CH592F 核心板 LED 接法）；0=高电平点亮
#ifndef CH592_LED_ACTIVE_LOW
#define CH592_LED_ACTIVE_LOW    1
#endif

// 初始化系统时钟、内置 DC-DC、RTC、EC11 GPIO/中断 与 BLE Broadcaster（0 dBm, 20ms 间隔）
void hal_ch592_init(void);

// 驱动 WCH TMOS 事件循环（每次主循环调用一次，非阻塞推进 BLE 突发广播与定时器）
void hal_ch592_poll(void);

// 读取 CH592F 芯片唯一 MAC 低 32 位（不可为 0，作为 BLE 协议 dev_id）
uint32_t hal_ch592_get_uid32(void);

// 单调运行时间（毫秒，基于 32 kHz RTC 64 位累加，跨休眠不断档）
int64_t hal_ch592_uptime_ms(void);

// 弹出 GPIOB 中断捕获的正交 2-bit 状态（bit1=A, bit0=B）；环缓冲空时返回 false
bool hal_ch592_pop_ab(uint8_t *out_ab);

// 读取 EC11 当前 2-bit 状态（bit1=A, bit0=B）与按键状态（true=按下）
uint8_t hal_ch592_read_ab(void);
bool    hal_ch592_read_btn(void);

// 非阻塞通过 Legacy ADV_NONCONN_IND（37/38/39 信道，20ms 间隔）突发广播 14B Manufacturer Data
// 若当前正在广播则原位热更新净荷并顺延停播定时，不阻塞 EC11 旋转采样
void hal_ch592_ble_adv_burst(const uint8_t mfg14[14], uint16_t duration_ms);

// 非阻塞状态 LED 脉冲提示（ms）
void hal_ch592_led_pulse(uint16_t ms);

// 硬件层是否全部空闲（广播突发与 LED 脉冲均结束、无待处理 GPIO 唤醒事件）
bool hal_ch592_can_sleep(void);

// 进入低功耗 Sleep + RTC（~1.5 uA）：
// 休眠前按 A/B/KEY 当前电平动态配置相反边沿中断唤醒，直到 EC11 产生边沿跳变才返回。
void hal_ch592_enter_sleep(void);
