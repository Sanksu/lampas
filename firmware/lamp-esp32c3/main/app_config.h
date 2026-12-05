// app_config.h — 全局引脚/参数配置（集中一处，便于改板）
#pragma once

// ---------- 灯路数 ----------
// 两路独立灯光。改灯数需同步改 LED 通道/引脚映射。当前实现按 2 路写死数组。
#define LAMP_COUNT  2

// ---------- GPIO 分配 ----------
#define PIN_LED1_EN     3       // 63042 #1 EN（PWM 调光）
#define PIN_LED2_EN     4       // 63042 #2 EN（PWM 调光）
#define PIN_I2C_SCL     9       // OLED SCL（注意：GPIO9 是 strapping，上电被上拉为高=正常启动）
#define PIN_I2C_SDA     8       // OLED SDA
#define PIN_EC11_A      5
#define PIN_EC11_B      6
#define PIN_EC11_KEY    7

// ---------- PWM ----------
// 63042 数字调光频率范围 100Hz~100kHz。
// 25kHz：人耳可听上限约 20kHz，20kHz 时仍有部分人（及陶瓷电容/电感）能听到
// 差频啸叫；25kHz 把基频彻底推出可听带，同时 11bit 下 25k*2048=51.2MHz 仍在
// LEDC 的 80MHz 时钟预算内，分辨率不必牺牲。
#define LED_PWM_FREQ_HZ     25000
// LEDC 分辨率：25kHz*2^11=51.2MHz < 80MHz，可保留 11 bit（2048 档）。
// 12bit 会到 102.4MHz 超预算，LEDC 会自行降频，所以不能取 12。
#define LED_PWM_RES_BITS    11
#define LED_PWM_MAX_DUTY    ((1 << LED_PWM_RES_BITS) - 1)

// 人眼感知亮度映射：UI 百分比(0..100) 经 gamma 2.2 映射到占空比
// duty = max * (pct/100)^2.2
#define LED_GAMMA           2.2f
// 可点亮最小占空比（抬底）。LGS63042 在极低占空比（脉宽仅零点几µs）
// 时恒流环来不及建立，LED 不亮；跨过临界点后突然点亮，造成「低百分比不亮、某档突亮」。
// 把 UI>0 的占空比映射到 [LED_DUTY_MIN, MAX]，让最低档就落在能点亮区，再平滑上升。
// 单位：duty 计数（0..LED_PWM_MAX_DUTY）。
// 20kHz 下实测临界值 18（脉宽 0.439us）；25kHz 时同一 duty 脉宽只剩 80%，
// 故按等脉宽换算到 22（0.430us），保证换频后低档仍能点亮。
// 若实测最低档不亮就调大，反之调小。
#define LED_DUTY_MIN        22

// ---------- 未配网呼吸灯 ----------
// 设备没有保存任何 WiFi 配置时，两路做呼吸提示（提示用户去配网）。
// 呼吸只在总开关关闭时生效，用户开灯即让位给正常控制。
#define LED_BREATH_PERIOD_MS  2400     // 一次完整呼吸（暗→亮→暗）周期
#define LED_BREATH_MIN_PCT    5        // 最暗档（UI 百分比）
#define LED_BREATH_MAX_PCT    30       // 最亮档

// ---------- OLED ----------
#define OLED_I2C_ADDR       0x3C
#define OLED_I2C_PORT       0
#define OLED_WIDTH          128
#define OLED_HEIGHT         32
