// oled_fb.c — 128x32 1-bit 纯软件帧缓冲与 2D 绘图原语
#include "oled_fb.h"
#include "font6x8.h"
#include <string.h>

#define GLYPH_W 6
#define GLYPH_H 7

void oled_fb_reset_clip(oled_fb_t *fb)
{
    fb->clip_x0 = 0;
    fb->clip_y0 = 0;
    fb->clip_x1 = OLED_WIDTH;
    fb->clip_y1 = OLED_HEIGHT;
}

void oled_fb_init(oled_fb_t *fb)
{
    memset(fb->buf, 0, sizeof(fb->buf));
    oled_fb_reset_clip(fb);
}

void oled_fb_clear(oled_fb_t *fb)
{
    memset(fb->buf, 0, sizeof(fb->buf));
    oled_fb_reset_clip(fb);
}

void oled_fb_set_clip(oled_fb_t *fb, int x, int y, int w, int h)
{
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = (w > 0) ? (x + w) : x0;
    int y1 = (h > 0) ? (y + h) : y0;
    if (x0 > OLED_WIDTH)  x0 = OLED_WIDTH;
    if (y0 > OLED_HEIGHT) y0 = OLED_HEIGHT;
    if (x1 > OLED_WIDTH)  x1 = OLED_WIDTH;
    if (y1 > OLED_HEIGHT) y1 = OLED_HEIGHT;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    fb->clip_x0 = (int16_t)x0;
    fb->clip_y0 = (int16_t)y0;
    fb->clip_x1 = (int16_t)x1;
    fb->clip_y1 = (int16_t)y1;
}

void oled_fb_set_pixel(oled_fb_t *fb, int x, int y, int on)
{
    if (x < fb->clip_x0 || x >= fb->clip_x1 ||
        y < fb->clip_y0 || y >= fb->clip_y1) {
        return;
    }
    int page = y >> 3;
    int bit  = y & 7;
    uint8_t *p = &fb->buf[page * OLED_WIDTH + x];
    if (on) *p |= (uint8_t)(1u << bit);
    else    *p &= (uint8_t)~(1u << bit);
}

int oled_fb_get_pixel(const oled_fb_t *fb, int x, int y)
{
    if (x < 0 || x >= OLED_WIDTH || y < 0 || y >= OLED_HEIGHT) return 0;
    int page = y >> 3;
    int bit  = y & 7;
    return (fb->buf[page * OLED_WIDTH + x] >> bit) & 1;
}

void oled_fb_xor_pixel(oled_fb_t *fb, int x, int y)
{
    if (x < fb->clip_x0 || x >= fb->clip_x1 ||
        y < fb->clip_y0 || y >= fb->clip_y1) {
        return;
    }
    int page = y >> 3;
    int bit  = y & 7;
    fb->buf[page * OLED_WIDTH + x] ^= (uint8_t)(1u << bit);
}

void oled_fb_hline(oled_fb_t *fb, int x, int y, int w, int on)
{
    for (int i = 0; i < w; i++) {
        oled_fb_set_pixel(fb, x + i, y, on);
    }
}

void oled_fb_vline(oled_fb_t *fb, int x, int y, int h, int on)
{
    for (int j = 0; j < h; j++) {
        oled_fb_set_pixel(fb, x, y + j, on);
    }
}

void oled_fb_hline_dotted(oled_fb_t *fb, int x, int y, int w, int phase)
{
    int p = phase & 1;
    for (int i = 0; i < w; i++) {
        if (((x + i) & 1) == p) {
            oled_fb_set_pixel(fb, x + i, y, 1);
        }
    }
}

void oled_fb_rect(oled_fb_t *fb, int x, int y, int w, int h, int on)
{
    if (w <= 0 || h <= 0) return;
    oled_fb_hline(fb, x, y, w, on);
    if (h > 1) oled_fb_hline(fb, x, y + h - 1, w, on);
    if (h > 2) {
        oled_fb_vline(fb, x, y + 1, h - 2, on);
        if (w > 1) oled_fb_vline(fb, x + w - 1, y + 1, h - 2, on);
    }
}

void oled_fb_fill_rect(oled_fb_t *fb, int x, int y, int w, int h, int on)
{
    if (w <= 0 || h <= 0) return;
    for (int j = 0; j < h; j++) {
        oled_fb_hline(fb, x, y + j, w, on);
    }
}

void oled_fb_invert_rect(oled_fb_t *fb, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) {
            oled_fb_xor_pixel(fb, x + i, y + j);
        }
    }
}

static int clamp_radius(int w, int h, int r)
{
    int lim = (w < h ? w : h) / 2;
    if (r > lim) r = lim;
    if (r < 0) r = 0;
    return r;
}

// 计算圆角矩形第 j 行（0..h-1）左右两端的缩进像素数（单次扫描线，供填充/反色共用）
static int round_row_inset(int j, int h, int r)
{
    if (r <= 0) return 0;
    int dy = 0;
    if (j < r) {
        dy = r - j;
    } else if (j >= h - r) {
        dy = j - (h - 1 - r);
    } else {
        return 0;
    }
    int span = r * r - dy * dy;
    if (span <= 0) return r;
    int half = 0;
    while ((half + 1) * (half + 1) <= span) half++;
    int inset = r - half;
    return inset < 0 ? 0 : inset;
}

void oled_fb_round_rect(oled_fb_t *fb, int x, int y, int w, int h, int r, int on)
{
    if (w <= 0 || h <= 0) return;
    r = clamp_radius(w, h, r);
    if (r == 0) {
        oled_fb_rect(fb, x, y, w, h, on);
        return;
    }

    // 上下直边
    oled_fb_hline(fb, x + r, y, w - 2 * r, on);
    oled_fb_hline(fb, x + r, y + h - 1, w - 2 * r, on);
    // 左右直边
    oled_fb_vline(fb, x, y + r, h - 2 * r, on);
    oled_fb_vline(fb, x + w - 1, y + r, h - 2 * r, on);

    // 四个 1/4 圆弧：中点画圆，保证 1px 精确轮廓，不往内侧溢出
    int cx_l = x + r;
    int cx_r = x + w - 1 - r;
    int cy_t = y + r;
    int cy_b = y + h - 1 - r;

    int dx = r;
    int dy = 0;
    int err = 1 - r;
    while (dx >= dy) {
        oled_fb_set_pixel(fb, cx_l - dx, cy_t - dy, on);
        oled_fb_set_pixel(fb, cx_l - dy, cy_t - dx, on);
        oled_fb_set_pixel(fb, cx_r + dx, cy_t - dy, on);
        oled_fb_set_pixel(fb, cx_r + dy, cy_t - dx, on);
        oled_fb_set_pixel(fb, cx_l - dx, cy_b + dy, on);
        oled_fb_set_pixel(fb, cx_l - dy, cy_b + dx, on);
        oled_fb_set_pixel(fb, cx_r + dx, cy_b + dy, on);
        oled_fb_set_pixel(fb, cx_r + dy, cy_b + dx, on);
        dy++;
        if (err < 0) {
            err += 2 * dy + 1;
        } else {
            dx--;
            err += 2 * (dy - dx) + 1;
        }
    }
}

void oled_fb_round_rect_dotted(oled_fb_t *fb, int x, int y, int w, int h, int r)
{
    if (w <= 0 || h <= 0) return;
    r = clamp_radius(w, h, r);
    // 上下虚线边从左右两端对称向中间绘制，保证任意宽度下左右圆弧衔接都完全对称、无缺口
    int lx = x + r;
    int rx = x + w - 1 - r;
    for (int i = 0; lx + i <= rx - i; i += 2) {
        oled_fb_set_pixel(fb, lx + i, y, 1);
        oled_fb_set_pixel(fb, rx - i, y, 1);
        oled_fb_set_pixel(fb, lx + i, y + h - 1, 1);
        oled_fb_set_pixel(fb, rx - i, y + h - 1, 1);
    }
    int mid = y + h / 2;
    oled_fb_set_pixel(fb, x, mid, 1);
    oled_fb_set_pixel(fb, x + w - 1, mid, 1);
    if (h >= 5 && r >= 2) {
        oled_fb_set_pixel(fb, x + 1, y + 1, 1);
        oled_fb_set_pixel(fb, x + 1, y + h - 2, 1);
        oled_fb_set_pixel(fb, x + w - 2, y + 1, 1);
        oled_fb_set_pixel(fb, x + w - 2, y + h - 2, 1);
    }
}

void oled_fb_fill_round_rect(oled_fb_t *fb, int x, int y, int w, int h, int r, int on)
{
    if (w <= 0 || h <= 0) return;
    r = clamp_radius(w, h, r);
    for (int j = 0; j < h; j++) {
        int inset = round_row_inset(j, h, r);
        int span_w = w - 2 * inset;
        if (span_w > 0) {
            oled_fb_hline(fb, x + inset, y + j, span_w, on);
        }
    }
}

void oled_fb_invert_round_rect(oled_fb_t *fb, int x, int y, int w, int h, int r)
{
    if (w <= 0 || h <= 0) return;
    r = clamp_radius(w, h, r);
    for (int j = 0; j < h; j++) {
        int inset = round_row_inset(j, h, r);
        int span_w = w - 2 * inset;
        for (int i = 0; i < span_w; i++) {
            oled_fb_xor_pixel(fb, x + inset + i, y + j);
        }
    }
}

void oled_fb_draw_char(oled_fb_t *fb, int x, int y, char ch, int on)
{
    const uint8_t *g = font6x8_get(ch);
    for (int col = 0; col < GLYPH_W; col++) {
        uint8_t bits = g[col];
        if (!bits) continue;
        for (int row = 0; row < GLYPH_H; row++) {
            if ((bits >> row) & 1) {
                oled_fb_set_pixel(fb, x + col, y + row, on);
            }
        }
    }
}

void oled_fb_draw_char_scaled(oled_fb_t *fb, int x, int y, char ch, int scale, int on)
{
    if (scale <= 1) {
        oled_fb_draw_char(fb, x, y, ch, on);
        return;
    }
    const uint8_t *g = font6x8_get(ch);
    // 2x 完整落在裁剪区内的高速路径：按列一次性位展开并按字节写入，避免 140 次逐点裁剪开销
    if (scale == 2 && on &&
        x >= fb->clip_x0 && x + GLYPH_W * 2 <= fb->clip_x1 &&
        y >= fb->clip_y0 && y + GLYPH_H * 2 <= fb->clip_y1) {
        for (int col = 0; col < GLYPH_W; col++) {
            uint8_t bits = g[col];
            if (!bits) continue;
            uint32_t col_bits = 0;
            for (int row = 0; row < GLYPH_H; row++) {
                if ((bits >> row) & 1u) {
                    col_bits |= (3u << (row * 2));
                }
            }
            uint32_t shifted = col_bits << y;
            int px = x + col * 2;
            for (int p = 0; p < OLED_FB_PAGES; p++) {
                uint8_t b = (uint8_t)(shifted >> (p * 8));
                if (b) {
                    fb->buf[p * OLED_WIDTH + px]     |= b;
                    fb->buf[p * OLED_WIDTH + px + 1] |= b;
                }
            }
        }
        return;
    }
    for (int col = 0; col < GLYPH_W; col++) {
        uint8_t bits = g[col];
        if (!bits) continue;
        for (int row = 0; row < GLYPH_H; row++) {
            if (!((bits >> row) & 1)) continue;
            oled_fb_fill_rect(fb, x + col * scale, y + row * scale, scale, scale, on);
        }
    }
}

int oled_fb_draw_str(oled_fb_t *fb, int x, int y, const char *s, int on)
{
    if (!s) return 0;
    int x0 = x;
    while (*s) {
        oled_fb_draw_char(fb, x, y, *s, on);
        x += GLYPH_W;
        s++;
    }
    return x - x0;
}

int oled_fb_draw_str_scaled(oled_fb_t *fb, int x, int y, const char *s, int scale, int on)
{
    if (!s) return 0;
    if (scale < 1) scale = 1;
    int step = GLYPH_W * scale;
    int x0 = x;
    while (*s) {
        oled_fb_draw_char_scaled(fb, x, y, *s, scale, on);
        x += step;
        s++;
    }
    return x - x0;
}

int oled_fb_str_width(const char *s, int scale)
{
    if (!s) return 0;
    if (scale < 1) scale = 1;
    int len = (int)strlen(s);
    return len * GLYPH_W * scale;
}

void oled_fb_draw_bitmap8(oled_fb_t *fb, int x, int y, int w, int h,
                          const uint8_t *rows, int on)
{
    if (!rows || w <= 0 || h <= 0) return;
    if (w > 8) w = 8;
    for (int j = 0; j < h; j++) {
        uint8_t bits = rows[j];
        for (int i = 0; i < w; i++) {
            if ((bits >> (7 - i)) & 1) {
                oled_fb_set_pixel(fb, x + i, y + j, on);
            }
        }
    }
}

uint32_t oled_fb_hash(const oled_fb_t *fb)
{
    // 32 位字级 FNV-1a（128 次迭代代替 512 次，RV32IMC 单核热路径提速 4 倍）
    uint32_t h = 2166136261u;
    for (int i = 0; i < OLED_FB_BYTES; i += 4) {
        uint32_t w;
        memcpy(&w, &fb->buf[i], 4);
        h ^= w;
        h *= 16777619u;
    }
    return h;
}
