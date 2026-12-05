// oled_fb.h — 128x32 1-bit 纯软件帧缓冲与 2D 绘图原语（零 IDF 依赖，可主机测试）
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "app_config.h"

#define OLED_FB_PAGES (OLED_HEIGHT / 8)
#define OLED_FB_BYTES (OLED_WIDTH * OLED_FB_PAGES)

typedef struct {
    uint8_t buf[OLED_FB_BYTES];
    int16_t clip_x0;
    int16_t clip_y0;
    int16_t clip_x1;   // 半开区间 [clip_x0, clip_x1)
    int16_t clip_y1;   // 半开区间 [clip_y0, clip_y1)
} oled_fb_t;

// 初始化/清空（同时重置裁剪区为全屏）
void oled_fb_init(oled_fb_t *fb);
void oled_fb_clear(oled_fb_t *fb);

// 裁剪区设置（自动夹到屏幕范围）
void oled_fb_set_clip(oled_fb_t *fb, int x, int y, int w, int h);
void oled_fb_reset_clip(oled_fb_t *fb);

// 单点操作（受裁剪区约束，越界自动忽略）
void oled_fb_set_pixel(oled_fb_t *fb, int x, int y, int on);
int  oled_fb_get_pixel(const oled_fb_t *fb, int x, int y);
void oled_fb_xor_pixel(oled_fb_t *fb, int x, int y);

// 线段与几何图元
void oled_fb_hline(oled_fb_t *fb, int x, int y, int w, int on);
void oled_fb_vline(oled_fb_t *fb, int x, int y, int h, int on);
// 虚线横线（隔 1px 点亮，phase 为 0 或 1）
void oled_fb_hline_dotted(oled_fb_t *fb, int x, int y, int w, int phase);

void oled_fb_rect(oled_fb_t *fb, int x, int y, int w, int h, int on);
void oled_fb_fill_rect(oled_fb_t *fb, int x, int y, int w, int h, int on);
void oled_fb_invert_rect(oled_fb_t *fb, int x, int y, int w, int h);

// 圆角矩形（1px 精确圆弧轮廓 / 单次扫描线填充 / 单次扫描线反色，无重叠点）
void oled_fb_round_rect(oled_fb_t *fb, int x, int y, int w, int h, int r, int on);
void oled_fb_round_rect_dotted(oled_fb_t *fb, int x, int y, int w, int h, int r);
void oled_fb_fill_round_rect(oled_fb_t *fb, int x, int y, int w, int h, int r, int on);
void oled_fb_invert_round_rect(oled_fb_t *fb, int x, int y, int w, int h, int r);

// 文本绘制（5x7 点阵，6px 步进；只支持整数倍，避免分数倍重采样字形畸变）
void oled_fb_draw_char(oled_fb_t *fb, int x, int y, char ch, int on);
void oled_fb_draw_char_scaled(oled_fb_t *fb, int x, int y, char ch, int scale, int on);
int  oled_fb_draw_str(oled_fb_t *fb, int x, int y, const char *s, int on);
int  oled_fb_draw_str_scaled(oled_fb_t *fb, int x, int y, const char *s, int scale, int on);
int  oled_fb_str_width(const char *s, int scale);

// 小图标位图（行优先，每行 1 字节，MSB 在左，w <= 8）
void oled_fb_draw_bitmap8(oled_fb_t *fb, int x, int y, int w, int h,
                          const uint8_t *rows, int on);

// 帧缓冲 FNV-1a 指纹：用于跳过完全相同的 I2C 刷新
uint32_t oled_fb_hash(const oled_fb_t *fb);
