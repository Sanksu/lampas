// oled_ssd1306.h — 0.91" SSD1306 OLED（128x32, I2C 0x3C）纯硬件传输驱动
// 绘图原语与帧缓冲已解耦到 oled_fb.h；本模块只负责 I2C 初始化、休眠/唤醒与整帧推送。
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "oled_fb.h"

// 初始化：返回 false 表示 OLED 不可用（主功能不受影响）
bool oled_init(void);

// 休眠/唤醒（SSD1306 display off/on，省电且灭屏）
void oled_sleep(void);
void oled_wake(void);
bool oled_is_sleeping(void);

// 调节对比度（0x00..0xFF）
void oled_set_contrast(uint8_t contrast);

// 设置屏幕 180° 上下翻转（硬件 SEG/COM 重映射，零 CPU 旋转开销）
void oled_set_flip(bool flip);

// 把软件帧缓冲推送到屏。返回 false 表示 I2C 传输失败，调用方应重试。
bool oled_flush_fb(const oled_fb_t *fb);
