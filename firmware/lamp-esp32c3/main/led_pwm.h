// led_pwm.h — 两路 63042 的 PWM 调光驱动
#pragma once
#include <stdbool.h>
#include <stdint.h>

void led_pwm_init(void);

// 设置某路目标亮度百分比 0..100（内部在感知空间平滑渐变后经单调 Gamma 曲线输出占空比）
void led_pwm_set_pct(int idx, int pct);

// 查询是否仍有通道正在执行平滑渐变（供呼吸灯衔接避免打断关灯渐灭）
bool led_pwm_is_fading(void);

// 呼吸灯：按已流逝时间推进两路亮度（余弦包络，视觉平滑）。
// 仅在「未配网且总开关关闭」时由主循环调用；调用方负责在退出该状态时用
// led_pwm_set_pct() 恢复正常亮度，否则呼吸会一直覆盖 PWM。
void led_pwm_breath_tick(uint32_t now_ms);
// 外部改过 PWM 后调用，重置呼吸相位起点，下次进入呼吸从最暗谷底平滑起步
void led_pwm_breath_reset(void);
