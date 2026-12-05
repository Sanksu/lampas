// led_pwm.c — ESP32-C3 LEDC 输出 25kHz PWM 到两颗 63042 的 EN 脚
// 关键：63042 的 EN 高电平阈值仅 ~0.5V（63042 版 VEN_H 0.31~0.54V），
//       3.3V 直驱安全落在电平区间内；EN 内部 800k 下拉，悬空默认关灯。
#include "led_pwm.h"
#include "app_config.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include <math.h>

static const char *TAG = "led_pwm";

static const int s_gpio[LAMP_COUNT] = { PIN_LED1_EN, PIN_LED2_EN };
static const ledc_channel_t s_ch[LAMP_COUNT] = { LEDC_CHANNEL_0, LEDC_CHANNEL_1 };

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
    }
    uint32_t actual = ledc_get_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_0);
    ESP_LOGI(TAG, "LEDC init: req %d Hz, %d-bit; actual %lu Hz; duty_min=%d",
             LED_PWM_FREQ_HZ, LED_PWM_RES_BITS, (unsigned long)actual, LED_DUTY_MIN);
    if (actual > LED_PWM_FREQ_HZ * 105 / 100 || actual < LED_PWM_FREQ_HZ * 95 / 100) {
        ESP_LOGW(TAG, "LEDC actual freq %lu Hz deviates >5%% from %d Hz (clock source mismatch?)",
                 (unsigned long)actual, LED_PWM_FREQ_HZ);
    }
}

// 感知亮度(%) → duty。用 float 入参，让呼吸灯可以走连续值而不被整数档位量化。
static uint32_t pct_to_duty(float pct_f)
{
    if (pct_f <= 0.0f) return 0;   // 0% 真正关闭
    float norm = pct_f / 100.0f;
    float g = powf(norm, LED_GAMMA);
    uint32_t duty = LED_DUTY_MIN + (uint32_t)(g * (float)(LED_PWM_MAX_DUTY - LED_DUTY_MIN) + 0.5f);
    if (duty > LED_PWM_MAX_DUTY) duty = LED_PWM_MAX_DUTY;
    return duty;
}

static void write_duty(int idx, uint32_t duty)
{
    if (ledc_set_duty(LEDC_LOW_SPEED_MODE, s_ch[idx], duty) != ESP_OK ||
        ledc_update_duty(LEDC_LOW_SPEED_MODE, s_ch[idx]) != ESP_OK) {
        ESP_LOGW(TAG, "ledc update failed ch=%d", idx);
    }
}

void led_pwm_set_pct(int idx, int pct)
{
    if (idx < 0 || idx >= LAMP_COUNT) return;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    // gamma 2.2：感知线性 → 占空比；UI>0 的占空比抬底到 [LED_DUTY_MIN, MAX]
    write_duty(idx, pct_to_duty((float)pct));
}

static uint32_t s_breath_last_duty = 0xFFFFFFFFu;

void led_pwm_breath_reset(void)
{
    s_breath_last_duty = 0xFFFFFFFFu;
}

void led_pwm_breath_tick(uint32_t now_ms)
{
    float phase = (float)(now_ms % LED_BREATH_PERIOD_MS) / (float)LED_BREATH_PERIOD_MS;
    float env = (1.0f - cosf(6.283185307f * phase)) * 0.5f;   // 0..1
    float pct_f = (float)LED_BREATH_MIN_PCT +
                  env * (float)(LED_BREATH_MAX_PCT - LED_BREATH_MIN_PCT);
    uint32_t duty = pct_to_duty(pct_f);

    if (duty == s_breath_last_duty) return;
    s_breath_last_duty = duty;
    for (int i = 0; i < LAMP_COUNT; i++) write_duty(i, duty);
}
