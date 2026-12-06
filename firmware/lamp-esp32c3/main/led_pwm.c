// led_pwm.c — ESP32-C3 LEDC 输出 25kHz PWM 到两颗 63042 的 EN 脚（含 200Hz 感知空间平滑渐变）
// 关键：63042 的 EN 高电平阈值仅 ~0.5V（63042 版 VEN_H 0.31~0.54V），
//       3.3V 直驱安全落在电平区间内；EN 内部 800k 下拉，悬空默认关灯。
#include "led_pwm.h"
#include "dim_ctrl.h"
#include "app_config.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <math.h>
#include <stdlib.h>

static const char *TAG = "led_pwm";

#define LED_FADE_TICK_US  5000   // 5ms (200Hz) 按需渐变刷新，静止后自动停表

static const int s_gpio[LAMP_COUNT] = { PIN_LED1_EN, PIN_LED2_EN };
static const ledc_channel_t s_ch[LAMP_COUNT] = { LEDC_CHANNEL_0, LEDC_CHANNEL_1 };

static SemaphoreHandle_t  s_lock = NULL;
static esp_timer_handle_t s_fade_timer = NULL;
static bool               s_timer_running = false;
static int64_t            s_last_fade_us = 0;
static dim_fader_t        s_fader;
static uint32_t           s_last_duty[LAMP_COUNT];

static bool               s_breath_has_origin = false;
static uint32_t           s_breath_origin_ms = 0;

static void write_duty(int idx, uint32_t duty)
{
    if (ledc_set_duty(LEDC_LOW_SPEED_MODE, s_ch[idx], duty) != ESP_OK ||
        ledc_update_duty(LEDC_LOW_SPEED_MODE, s_ch[idx]) != ESP_OK) {
        ESP_LOGW(TAG, "ledc update failed ch=%d", idx);
    }
}

static void apply_pct_locked(int idx, float pct_f)
{
    uint32_t duty = dim_pct_to_duty(pct_f, LED_DUTY_MIN, LED_PWM_MAX_DUTY, LED_GAMMA);
    if (duty == s_last_duty[idx]) return;
    s_last_duty[idx] = duty;
    write_duty(idx, duty);
}

static void stop_timer_locked(void)
{
    if (s_timer_running && s_fade_timer) {
        esp_timer_stop(s_fade_timer);
        s_timer_running = false;
    }
}

static void fade_timer_cb(void *arg)
{
    (void)arg;
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);

    int64_t now_us = esp_timer_get_time();
    float dt_s = (float)(now_us - s_last_fade_us) * 1e-6f;
    s_last_fade_us = now_us;

    bool active = dim_fader_tick(&s_fader, dt_s);
    for (int i = 0; i < LAMP_COUNT; i++) {
        apply_pct_locked(i, dim_fader_current(&s_fader, i));
    }
    if (!active) {
        stop_timer_locked();
    }

    xSemaphoreGive(s_lock);
}

void led_pwm_init(void)
{
    // 两个通道共用一个定时器（同频同分辨率）
    ledc_timer_config_t timer = {
        .speed_mode      = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LED_PWM_RES_BITS,
        .timer_num       = LEDC_TIMER_0,
        .freq_hz         = LED_PWM_FREQ_HZ,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer));

    for (int i = 0; i < LAMP_COUNT; i++) {
        ledc_channel_config_t ch = {
            .gpio_num   = s_gpio[i],
            .speed_mode = LEDC_LOW_SPEED_MODE,
            .channel    = s_ch[i],
            .timer_sel  = LEDC_TIMER_0,
            .duty       = 0,
            .hpoint     = 0,
            .intr_type  = LEDC_INTR_DISABLE,
        };
        ESP_ERROR_CHECK(ledc_channel_config(&ch));
        s_last_duty[i] = 0;
    }

    dim_fader_init(&s_fader);
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        ESP_LOGE(TAG, "pwm mutex create failed, aborting");
        abort();
    }

    const esp_timer_create_args_t targs = {
        .callback = fade_timer_cb,
        .name     = "led_fade",
    };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_fade_timer));

    uint32_t actual = ledc_get_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_0);
    ESP_LOGI(TAG, "LEDC init: req %d Hz, %d-bit; actual %lu Hz; duty_min=%d; fade=200Hz",
             LED_PWM_FREQ_HZ, LED_PWM_RES_BITS, (unsigned long)actual, LED_DUTY_MIN);
    if (actual > LED_PWM_FREQ_HZ * 105 / 100 || actual < LED_PWM_FREQ_HZ * 95 / 100) {
        ESP_LOGW(TAG, "LEDC actual freq %lu Hz deviates >5%% from %d Hz (clock source mismatch?)",
                 (unsigned long)actual, LED_PWM_FREQ_HZ);
    }
}

void led_pwm_set_pct(int idx, int pct)
{
    if (idx < 0 || idx >= LAMP_COUNT) return;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    dim_fader_set_target(&s_fader, idx, (float)pct);

    if (dim_fader_is_active(&s_fader)) {
        if (!s_timer_running) {
            s_last_fade_us = esp_timer_get_time();
            if (esp_timer_start_periodic(s_fade_timer, LED_FADE_TICK_US) == ESP_OK) {
                s_timer_running = true;
            } else {
                // 定时器异常时立即落位并告警，确保灯控不失灵
                ESP_LOGW(TAG, "fade timer start failed, snapping ch=%d to %d%%", idx, pct);
                dim_fader_sync_external(&s_fader, idx, (float)pct);
                apply_pct_locked(idx, (float)pct);
            }
        }
    } else {
        apply_pct_locked(idx, dim_fader_current(&s_fader, idx));
    }
    xSemaphoreGive(s_lock);
}

bool led_pwm_is_fading(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool active = dim_fader_is_active(&s_fader);
    xSemaphoreGive(s_lock);
    return active;
}

void led_pwm_breath_reset(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_breath_has_origin = false;
    xSemaphoreGive(s_lock);
}

void led_pwm_breath_tick(uint32_t now_ms)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    stop_timer_locked();

    if (!s_breath_has_origin) {
        s_breath_origin_ms = now_ms;
        s_breath_has_origin = true;
    }
    uint32_t elapsed = now_ms - s_breath_origin_ms;
    float phase = (float)(elapsed % LED_BREATH_PERIOD_MS) / (float)LED_BREATH_PERIOD_MS;
    float env = (1.0f - cosf(6.283185307f * phase)) * 0.5f;   // 0..1，从最暗谷底起步
    float pct_f = (float)LED_BREATH_MIN_PCT +
                  env * (float)(LED_BREATH_MAX_PCT - LED_BREATH_MIN_PCT);

    for (int i = 0; i < LAMP_COUNT; i++) {
        dim_fader_sync_external(&s_fader, i, pct_f);
        apply_pct_locked(i, pct_f);
    }
    xSemaphoreGive(s_lock);
}
