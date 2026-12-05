// oled_ssd1306.c — SSD1306 128x32 I2C 纯硬件驱动
#include "oled_ssd1306.h"
#include "app_config.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include <string.h>

static const char *TAG = "oled";

#define I2C_TIMEOUT_MS 100

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static bool s_sleeping = false;
static uint8_t s_prev_fb[OLED_FB_BYTES];
static bool s_prev_valid = false;

static void cmd(uint8_t c)
{
    if (!s_dev) return;
    uint8_t buf[2] = {0x00, c};   // 0x00 = 命令
    i2c_master_transmit(s_dev, buf, 2, I2C_TIMEOUT_MS);
}

bool oled_init(void)
{
    i2c_master_bus_config_t buscfg = {
        .i2c_port = OLED_I2C_PORT,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    if (i2c_new_master_bus(&buscfg, &s_bus) != ESP_OK) {
        ESP_LOGW(TAG, "i2c bus init failed, OLED disabled");
        s_bus = NULL;
        return false;
    }

    i2c_device_config_t devcfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = OLED_I2C_ADDR,
        // 400kHz：SSD1306 数据手册标称上限。整帧 513 字节约 11.6ms，配合 20ms 刷新周期约 49fps。
        .scl_speed_hz = 400000,
    };
    if (i2c_master_bus_add_device(s_bus, &devcfg, &s_dev) != ESP_OK) {
        ESP_LOGW(TAG, "OLED device add failed");
        s_dev = NULL;
        i2c_del_master_bus(s_bus);
        s_bus = NULL;
        return false;
    }

    // 主动 probe 一次 0x3C，无应答说明 OLED 未接/地址错 → 禁用 OLED，消除 NACK 刷屏
    if (i2c_master_probe(s_bus, OLED_I2C_ADDR, I2C_TIMEOUT_MS) != ESP_OK) {
        ESP_LOGW(TAG, "OLED not responding at 0x%02X, disabled", OLED_I2C_ADDR);
        i2c_master_bus_rm_device(s_dev);
        s_dev = NULL;
        i2c_del_master_bus(s_bus);
        s_bus = NULL;
        return false;
    }

    // SSD1306 128x32 初始化序列
    cmd(0xAE); // display off
    cmd(0xD5); cmd(0xF0); // 最高内部振荡频率 + /1 分频（~150Hz 屏体扫描，消除滚动撕裂）
    cmd(0xA8); cmd(0x1F); // multiplex = 0x1F(31) for 32 rows
    cmd(0xD3); cmd(0x00); // display offset
    cmd(0x40);            // start line 0
    cmd(0x8D); cmd(0x14); // charge pump on
    cmd(0x20); cmd(0x00); // horizontal addressing
    cmd(0xA1);            // seg remap
    cmd(0xC8);            // com scan dec
    cmd(0xDA); cmd(0x02); // com pins config for 128x32
    cmd(0x81); cmd(0x8F); // contrast
    cmd(0xD9); cmd(0xF1); // pre-charge
    cmd(0xDB); cmd(0x40); // vcomh
    cmd(0xA4);            // resume to RAM
    cmd(0xA6);            // normal display
    cmd(0xAF);            // display on

    oled_fb_t blank;
    oled_fb_init(&blank);
    oled_flush_fb(&blank);
    ESP_LOGI(TAG, "SSD1306 init done");
    return true;
}

void oled_sleep(void)
{
    if (s_sleeping) return;
    cmd(0xAE);
    s_sleeping = true;
}

void oled_wake(void)
{
    if (!s_sleeping) return;
    cmd(0xAF);
    s_sleeping = false;
    s_prev_valid = false;   // 唤醒后强制整帧同步一次
}

bool oled_is_sleeping(void) { return s_sleeping; }

void oled_set_contrast(uint8_t contrast)
{
    if (!s_dev) return;
    // 合并为单次 3 字节 I2C 传输，减少熄屏/亮屏每帧的启停往返开销
    uint8_t seq[3] = { 0x00, 0x81, contrast };
    i2c_master_transmit(s_dev, seq, sizeof(seq), I2C_TIMEOUT_MS);
}

void oled_set_flip(bool flip)
{
    if (!s_dev) return;
    // 正常：0xA1 (seg remap) + 0xC8 (COM scan dec)
    // 180° 翻转：0xA0 (seg normal) + 0xC0 (COM scan inc)
    uint8_t seq[3] = {
        0x00,
        flip ? (uint8_t)0xA0 : (uint8_t)0xA1,
        flip ? (uint8_t)0xC0 : (uint8_t)0xC8
    };
    i2c_master_transmit(s_dev, seq, sizeof(seq), I2C_TIMEOUT_MS);
    s_prev_valid = false;   // 强制下一帧全刷同步
}

static bool flush_rect(const oled_fb_t *fb, int c0, int c1, int p0, int p1)
{
    // 合并 6 条窗口设置命令为单次 7 字节传输，省去 5 次 I2C 启停与中断往返开销
    uint8_t win_cmd[7] = {
        0x00,
        0x21, (uint8_t)c0, (uint8_t)c1,
        0x22, (uint8_t)p0, (uint8_t)p1
    };
    if (i2c_master_transmit(s_dev, win_cmd, sizeof(win_cmd), I2C_TIMEOUT_MS) != ESP_OK) {
        s_prev_valid = false;
        ESP_LOGW(TAG, "flush window cmd failed");
        return false;
    }

    // 按水平寻址顺序打包脏矩形像素（1 控制字 + 脏区字节数），静态缓冲避免占任务栈
    static uint8_t buf[1 + OLED_FB_BYTES];
    buf[0] = 0x40;
    int cols = c1 - c0 + 1;
    size_t pos = 1;
    for (int p = p0; p <= p1; p++) {
        memcpy(&buf[pos], &fb->buf[p * OLED_WIDTH + c0], (size_t)cols);
        pos += (size_t)cols;
    }

    if (i2c_master_transmit(s_dev, buf, pos, I2C_TIMEOUT_MS) != ESP_OK) {
        s_prev_valid = false;
        ESP_LOGW(TAG, "flush failed");
        return false;
    }
    return true;
}

bool oled_flush_fb(const oled_fb_t *fb)
{
    if (!s_dev || !fb) return false;

    if (!s_prev_valid) {
        if (!flush_rect(fb, 0, OLED_WIDTH - 1, 0, OLED_FB_PAGES - 1)) return false;
        memcpy(s_prev_fb, fb->buf, OLED_FB_BYTES);
        s_prev_valid = true;
        return true;
    }

    // 自适应按页脏区间扫描：分别统计“单外接矩形”与“逐页紧致区间”的 I2C 总字节数，
    // 当画面有两个分离局部变动（如右侧字母翻牌 + 左侧光束扫光）时，逐页刷新可省去高达 8~9 倍无效传输。
    int pc0[OLED_FB_PAGES], pc1[OLED_FB_PAGES];
    int p0 = OLED_FB_PAGES, p1 = -1;
    int c0 = OLED_WIDTH, c1 = -1;
    int split_cost = 0;

    for (int p = 0; p < OLED_FB_PAGES; p++) {
        const uint8_t *cur = &fb->buf[p * OLED_WIDTH];
        const uint8_t *old = &s_prev_fb[p * OLED_WIDTH];
        int lc0 = OLED_WIDTH, lc1 = -1;
        for (int c = 0; c < OLED_WIDTH; c++) {
            if (cur[c] != old[c]) {
                if (lc0 == OLED_WIDTH) lc0 = c;
                lc1 = c;
            }
        }
        pc0[p] = lc0;
        pc1[p] = lc1;
        if (lc1 >= lc0) {
            if (p < p0) p0 = p;
            if (p > p1) p1 = p;
            if (lc0 < c0) c0 = lc0;
            if (lc1 > c1) c1 = lc1;
            split_cost += (lc1 - lc0 + 1) + 10;   // 10B 估算单次窗口命令 + I2C 起止开销
        }
    }
    if (p1 < p0) return true;   // 无任何像素变化，直接跳过 I2C

    int single_cost = (p1 - p0 + 1) * (c1 - c0 + 1) + 10;
    if (split_cost < single_cost) {
        for (int p = p0; p <= p1; p++) {
            if (pc1[p] >= pc0[p]) {
                if (!flush_rect(fb, pc0[p], pc1[p], p, p)) return false;
            }
        }
    } else {
        if (!flush_rect(fb, c0, c1, p0, p1)) return false;
    }

    memcpy(s_prev_fb, fb->buf, OLED_FB_BYTES);
    s_prev_valid = true;
    return true;
}
