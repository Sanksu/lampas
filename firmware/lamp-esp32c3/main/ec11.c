// ec11.c — EC11 编码器处理
// 方式：1ms esp_timer 周期采样 A/B/Key，软件消抖 + 标准 4 状态正交解码。
// 事件放入小队列，主循环 ec11_poll() 取出处理（避免在定时器里改状态）。
// 长短按：按下 >600ms 判长按，否则释放时判短按。
#include "ec11.h"
#include "app_config.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

static const char *TAG = "ec11";

static QueueHandle_t s_q;

// ---- 正交解码状态机（全定位 EC11：4x 解码每 4 步 = 1 个机械刻度）----
#define QUAD_STEPS_PER_DETENT 4
static const int8_t QUAD_TABLE[16] = {
    0, -1,  1,  0,
    1,  0,  0, -1,
   -1,  0,  0,  1,
    0,  1, -1,  0,
};

static uint8_t  s_prev_ab = 0;
static int8_t   s_acc = 0;

// ---- 按键消抖 ----
static uint8_t  s_key_stable = 1;   // 1=未按（上拉）
static uint8_t  s_key_last   = 1;
static int      s_key_cnt    = 0;
static int64_t  s_key_down_us = 0;
static bool     s_key_pressed = false;
#define DEBOUNCE_MS   25
#define LONGPRESS_MS  600

static void push(ec11_event_t e)
{
    if (s_q) xQueueSend(s_q, &e, 0);
}

static void timer_cb(void *arg)
{
    // 读 A/B（上拉：按下/接地为 0）。这里约定 ab: (A<<1)|B
    int a = gpio_get_level(PIN_EC11_A);
    int b = gpio_get_level(PIN_EC11_B);
    uint8_t ab = (uint8_t)((a << 1) | b);

    if (ab != s_prev_ab) {
        int8_t dir = QUAD_TABLE[(s_prev_ab << 2) | ab];
        s_prev_ab = ab;
        if (dir != 0) {
            s_acc += dir;
            // 全定位 EC11 每 1 个机械刻度经历 1 个完整正交周期（±4 步），
            // 与无线旋钮 knob_logic 保持一致，避免单刻度触发两格及半格晃动误判
            if (s_acc >= QUAD_STEPS_PER_DETENT) {
                s_acc = 0;
                push(EC11_EVT_ROTATE_CW);
            } else if (s_acc <= -QUAD_STEPS_PER_DETENT) {
                s_acc = 0;
                push(EC11_EVT_ROTATE_CCW);
            }
        }
    }

    // 按键消抖
    int key = gpio_get_level(PIN_EC11_KEY);
    if (key != s_key_last) {
        s_key_last = key;
        s_key_cnt = 0;
    } else {
        if (s_key_cnt < DEBOUNCE_MS) s_key_cnt++;
        if (s_key_cnt == DEBOUNCE_MS && key != s_key_stable) {
            s_key_stable = key;
            if (s_key_stable == 0) {            // 按下
                s_key_pressed = true;
                s_key_down_us = esp_timer_get_time();
            } else {                            // 释放
                if (s_key_pressed) {
                    int64_t held = esp_timer_get_time() - s_key_down_us;
                    s_key_pressed = false;
                    if (held < (int64_t)LONGPRESS_MS * 1000) {
                        push(EC11_EVT_SHORT_PRESS);
                    }
                }
            }
        }
    }
    // 长按：按住期间达到阈值即触发一次
    if (s_key_pressed) {
        int64_t held = esp_timer_get_time() - s_key_down_us;
        if (held >= (int64_t)LONGPRESS_MS * 1000) {
            s_key_pressed = false;    // 只触发一次
            push(EC11_EVT_LONG_PRESS);
        }
    }
}

// 上电读一次按键：配置成上拉输入后直接取电平，0=按住。
// 外部 10k 上拉 + 100nF 的 RC 在 app_main 运行前早已稳定，无需额外延时。
bool ec11_boot_key_held(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << PIN_EC11_KEY),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&io) != ESP_OK) return false;
    return gpio_get_level(PIN_EC11_KEY) == 0;
}

bool ec11_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << PIN_EC11_A) | (1ULL << PIN_EC11_B) | (1ULL << PIN_EC11_KEY),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,   // 内部上拉兜底（外部已有 10k）
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&io) != ESP_OK) {
        ESP_LOGW(TAG, "gpio_config failed, EC11 disabled");
        return false;
    }

    // 按当前物理电平初始化 A/B 相位，避免上电停在非静止位置时首拍偏移
    int a = gpio_get_level(PIN_EC11_A);
    int b = gpio_get_level(PIN_EC11_B);
    s_prev_ab = (uint8_t)((a << 1) | b);
    s_acc = 0;

    // 按住旋钮上电时，这次按压已经在开临时热点时用掉了：
    // 把当前电平当作初始稳定态，消抖后不会判成长按/短按，直到松开再按才算新的一次。
    int key = gpio_get_level(PIN_EC11_KEY);
    s_key_stable = (uint8_t)key;
    s_key_last = (uint8_t)key;
    s_key_pressed = false;
    s_key_cnt = DEBOUNCE_MS;

    s_q = xQueueCreate(16, sizeof(ec11_event_t));
    if (!s_q) return false;

    const esp_timer_create_args_t args = {
        .callback = timer_cb,
        .name = "ec11",
    };
    esp_timer_handle_t t = NULL;
    if (esp_timer_create(&args, &t) != ESP_OK) {
        vQueueDelete(s_q); s_q = NULL;      // 释放队列，避免泄漏
        return false;
    }
    if (esp_timer_start_periodic(t, 1000) != ESP_OK) {  // 1ms
        ESP_LOGW(TAG, "ec11 timer start failed");
        esp_timer_delete(t);                // 释放定时器
        vQueueDelete(s_q); s_q = NULL;      // 释放队列
        return false;
    }
    ESP_LOGI(TAG, "EC11 timer started (1ms scan)");
    return true;
}

ec11_event_t ec11_poll(void)
{
    ec11_event_t e = EC11_EVT_NONE;
    if (s_q) xQueueReceive(s_q, &e, 0);
    return e;
}
