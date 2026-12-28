// main.c — 应用入口（核心：NVS / PWM / WiFi / HTTP）
// UI（EC11 + OLED + 休眠）的驱动逻辑封装在 ui_task；本文件只通过 ui_task.h 的
// ui_start()/ui_touch() 两个抽象接口与其交互，不直接调用 oled_*/ec11_* 驱动。
#include "app_config.h"
#include "app_state.h"
#include "led_pwm.h"
#include "wifi_mgr.h"
#include "http_server.h"
#include "ui_task.h"
#include "ble_remote.h"
#include "ha_mqtt.h"
#include "ota_mgr.h"

#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <stdlib.h>

static const char *TAG = "main";

// 呼吸灯状态跟踪：只在「未配网 && 总开关关」时呼吸；
// 用 s_breath_lock 串行化 s_breathing 与 led_pwm 切换，避免退出呼吸瞬间被覆盖闪烁。
static SemaphoreHandle_t s_breath_lock = NULL;
static bool s_breathing = false;

// 状态变化时：应用 PWM、广播 WS、唤醒屏幕（若已启用 UI）
static void on_state_changed(void)
{
    app_state_t st;
    app_state_snapshot(&st);
    if (s_breath_lock) xSemaphoreTake(s_breath_lock, portMAX_DELAY);
    for (int i = 0; i < LAMP_COUNT; i++) {
        // 实际点亮 = 总开关开 && 该路开 && 亮度；总开关关时所有灯强制灭，
        // 避免「总开关显示关、单路却被拖亮」的状态不一致。
        bool lit = st.master && st.lamp[i].on;
        led_pwm_set_pct(i, lit ? st.lamp[i].pct : 0);
    }
    // 状态变化会重新写一遍 PWM，呼吸的"上次档位"缓存失效
    s_breathing = false;
    led_pwm_breath_reset();
    if (s_breath_lock) xSemaphoreGive(s_breath_lock);
    http_ws_broadcast_state();
    ha_mqtt_notify();
    ui_touch();   // 任何状态变化都算"有操作"，唤醒 OLED
}

void app_main(void)
{
    ESP_LOGI(TAG, "=== ESP32-C3 Lamp booting ===");

    // NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // 状态真源
    app_state_init();

    // 核心硬件（PWM 必需；灯是主功能）
    s_breath_lock = xSemaphoreCreateMutex();
    if (!s_breath_lock) {
        ESP_LOGE(TAG, "breath mutex create failed, aborting");
        abort();
    }
    led_pwm_init();

    // 注册变化回调
    app_state_set_change_cb(on_state_changed);

    // 网络 + HTTP（核心功能）
    // 上电时先读一次旋钮按键（必须在 wifi_mgr_init() 之前）：
    // 按住 + 离线使用 + 未配网 → 临时开 5 分钟配网热点。
    wifi_mgr_set_boot_key_held(ui_boot_key_held());
    wifi_mgr_set_ap_close_defer_cb(ui_is_booting);
    wifi_mgr_init();
    bool http_ok = http_server_start();
    if (!http_ok) {
        ESP_LOGE(TAG, "HTTP server failed to start; OTA rollback protection stays armed");
    }
    ha_mqtt_init();

    // 应用一次初始状态（上电恢复）
    on_state_changed();

    // 无线旋钮 BLE 被动扫描接收（CH592F），失败自降级；
    // 放在 ui_start() 之前完成 NimBLE 初始化，避免单核抢占导致开屏动画中途卡顿
    ble_remote_start();

    // UI 子任务（OLED + EC11），失败不影响上述核心
    ui_start();

    char ap_buf[33];
    wifi_mgr_get_ap_ssid(ap_buf, sizeof(ap_buf));
    ESP_LOGI(TAG, "AP SSID: %s", ap_buf);

    // OTA 防变砖：待 HTTP 启动成功且主循环稳定运行满 10s 后再确认镜像有效、取消自动回滚
    bool ota_confirmed = false;
    int64_t ota_confirm_at_us = esp_timer_get_time() + 10LL * 1000 * 1000;

    // 主循环：合并持久化 + 执行待处理的 WS 广播（发送集中在主任务，避免跨任务帧交错）
    while (1) {
        if (ota_mgr_is_active()) {
            // OTA 写入 Flash 期间暂缓 NVS 刷写与呼吸动画，避免争抢 Flash 与总线
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        if (http_ok && !ota_confirmed && esp_timer_get_time() >= ota_confirm_at_us) {
            ota_mgr_confirm_valid();
            ota_confirmed = true;
        }
        app_state_persist_tick();
        http_ws_service();
        ha_mqtt_service();

        // 未配网提示：没有 WiFi 配置且总开关关着 → 两路呼吸。
        // 用户一开灯（master 开）就停止呼吸、交还正常控制，避免看起来像"控制失灵"。
        // 离线使用时不提示配网：灯不呼吸，关灯就是熄灭。
        bool want_breath = wifi_mgr_unprovisioned() && !wifi_mgr_offline_mode() &&
                           !app_state_master_on();
        bool need_exit_breath = false;
        if (want_breath) {
            xSemaphoreTake(s_breath_lock, portMAX_DELAY);
            // 持锁复检总开关，避免与 on_state_changed() 竞态导致退出呼吸瞬间闪烁
            if (!app_state_master_on() && !led_pwm_is_fading()) {
                // 用 µs 计时器而非 tick 计数：10ms 循环下 tick 粒度会把相位量化出可见台阶
                led_pwm_breath_tick((uint32_t)(esp_timer_get_time() / 1000));
                s_breathing = true;
            }
            xSemaphoreGive(s_breath_lock);
        } else {
            xSemaphoreTake(s_breath_lock, portMAX_DELAY);
            if (s_breathing) {
                // 刚退出呼吸 → 在锁外重写一次 PWM，从当前呼吸亮度平滑过渡到目标亮度
                s_breathing = false;
                need_exit_breath = true;
            }
            xSemaphoreGive(s_breath_lock);
        }
        if (need_exit_breath) on_state_changed();

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
