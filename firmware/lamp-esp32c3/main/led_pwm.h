// led_pwm.h — 两路 63042 的 PWM 调光驱动
#pragma once
#include <stdint.h>

void led_pwm_init(void);

// 设置某路亮度百分比 0..100（内部做 gamma 2.2 映射到占空比）
void led_pwm_set_pct(int idx, int pct);

// 呼吸灯：按已流逝时间推进两路亮度（余弦包络，视觉平滑）。
// 仅在「未配网且总开关关闭」时由主循环调用；调用方负责在退出该状态时用
// led_pwm_set_pct() 恢复正常亮度，否则呼吸会一直覆盖 PWM。
void led_pwm_breath_tick(uint32_t now_ms);
// 外部改过 PWM 后调用，使下一次呼吸立即重新下发档位（避免被"档位未变"跳过）
void led_pwm_breath_reset(void);
