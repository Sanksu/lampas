// tests/stubs/gpio_stubs.c — GPIO 桩实现（跨翻译单元共享引脚电平状态）
#include "driver/gpio.h"

static int s_gpio_levels[64];

void stub_gpio_reset(void)
{
    for (int i = 0; i < 64; i++) s_gpio_levels[i] = 1;
}

void stub_gpio_set_level(int gpio_num, int level)
{
    if (gpio_num >= 0 && gpio_num < 64) s_gpio_levels[gpio_num] = level ? 1 : 0;
}

esp_err_t gpio_config(const gpio_config_t *cfg)
{
    (void)cfg;
    return ESP_OK;
}

int gpio_get_level(int gpio_num)
{
    if (gpio_num < 0 || gpio_num >= 64) return 0;
    return s_gpio_levels[gpio_num];
}
