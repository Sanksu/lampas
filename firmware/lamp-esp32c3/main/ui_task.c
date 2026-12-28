// ui_task.c — EC11 + OLED + 休眠任务调度（薄壳，与渲染/动效引擎解耦）
// 设计：
//  - 自有任务循环：消费 EC11 事件、构建 oled_ui_model_t、推进 oled_ui 并按需刷屏。
//  - OLED 或 EC11 初始化失败 → 相应能力关闭，任务仍运行（不影响灯/WiFi/HTTP）。
//  - 网页等外部操作通过 ui_touch() 唤醒屏幕并重置空闲计时。
#include "ui_task.h"
#include "app_config.h"
#include "app_state.h"
#include "dim_ctrl.h"
#include "wifi_mgr.h"
#include "ble_remote.h"
#include "ota_mgr.h"
#include "ec11.h"
#include "oled_fb.h"
#include "oled_ssd1306.h"
#include "oled_ui.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

static const char *TAG = "ui";

#define UI_TICK_MS         50                  // 空闲节拍
#define OLED_DRAW_MS       100                 // 静止期检查周期
#define OLED_ANIM_MS       10                  // 动画期目标帧周期（逐页脏刷新可达 ~80-100fps）

static bool s_oled_ok = false;
static bool s_ec11_ok = false;
static portMUX_TYPE s_activity_mux = portMUX_INITIALIZER_UNLOCKED;
static int64_t s_last_activity_us = 0;

static void set_last_activity_us(int64_t us)
{
    portENTER_CRITICAL(&s_activity_mux);
    s_last_activity_us = us;
    portEXIT_CRITICAL(&s_activity_mux);
}

static int64_t get_last_activity_us(void)
{
    portENTER_CRITICAL(&s_activity_mux);
    int64_t us = s_last_activity_us;
    portEXIT_CRITICAL(&s_activity_mux);
    return us;
}

// 设备名缓存：NVS 读取较慢，只在启动/改名后重读
static char s_devname[24];
static volatile bool s_devname_dirty = true;

// 帧缓冲与 UI 状态机放在静态区（避免占 4KB 任务栈）
static oled_ui_t s_ui;
static oled_fb_t s_fb;
static uint32_t  s_last_fb_hash = 0;
static bool      s_has_flushed = false;
static int       s_last_contrast = -1;
static int       s_last_oled_flip = -1;
static volatile bool s_replay_boot_req = false;
static dim_stepper_t s_ec11_stepper;

bool ui_boot_key_held(void) { return ec11_boot_key_held(); }

void ui_touch(void)
{
    set_last_activity_us(esp_timer_get_time());
}

void ui_devname_changed(void)
{
    s_devname_dirty = true;
    s_has_flushed = false;   // 强制下一帧重刷
}

void ui_replay_boot(void)
{
    ui_touch();
    s_replay_boot_req = true;
}

bool ui_is_booting(void)
{
    return s_oled_ok && (s_ui.phase == OLED_UI_PHASE_BOOT);
}

static void refresh_devname_if_needed(void)
{
    if (!s_devname_dirty) return;
    app_state_get_device_name(s_devname, sizeof(s_devname));
    s_devname_dirty = false;
}

static void build_model(oled_ui_model_t *m)
{
    refresh_devname_if_needed();

    app_state_t st;
    app_state_snapshot(&st);

    memset(m, 0, sizeof(*m));
    strncpy(m->dev_name, s_devname, sizeof(m->dev_name) - 1);
    wifi_mgr_get_ap_ssid(m->ap_ssid, sizeof(m->ap_ssid));

    m->config_page   = wifi_mgr_config_page();
    m->sta_connected = wifi_mgr_sta_connected();
    m->ap_enabled    = wifi_mgr_ap_enabled();
    m->offline_mode  = wifi_mgr_offline_mode();
    m->ble_bound     = (ble_remote_bound_id() != 0);
    m->ble_pairing   = ble_remote_is_pairing();
    m->master        = st.master;
    m->lamp_swap     = app_state_get_lamp_swap();
    m->ota_active    = ota_mgr_is_active();
    m->ota_pct       = ota_mgr_progress();
    m->boot_style    = app_state_get_boot_style();
    uint16_t sleep_sec = app_state_get_oled_sleep_sec();
    if (sleep_sec > 0) {
        int64_t sleep_us = (int64_t)sleep_sec * 1000000LL;
        int64_t dim_lead = (sleep_sec >= 10) ? 3000000LL : 1500000LL;
        int64_t idle     = esp_timer_get_time() - get_last_activity_us();
        m->idle_dim      = (idle >= (sleep_us - dim_lead) && idle <= sleep_us);
    } else {
        m->idle_dim      = false;
    }
    m->selected      = st.selected;
    for (int i = 0; i < LAMP_COUNT; i++) {
        m->lamp[i].on  = st.lamp[i].on;
        m->lamp[i].pct = st.lamp[i].pct;
    }
}

static bool sync_oled_flip(void)
{
    if (!s_oled_ok) return false;
    int flip = app_state_get_oled_flip() ? 1 : 0;
    if (flip != s_last_oled_flip) {
        oled_set_flip(flip != 0);
        s_last_oled_flip = flip;
        s_has_flushed = false;
        return true;
    }
    return false;
}

static void sync_contrast(void)
{
    if (!s_oled_ok) return;
    uint8_t c = oled_ui_contrast(&s_ui);
    if ((int)c != s_last_contrast) {
        oled_set_contrast(c);
        s_last_contrast = (int)c;
    }
}

static void flush_if_changed(bool force)
{
    if (!s_oled_ok || oled_is_sleeping()) return;
    sync_contrast();
    uint32_t h = oled_fb_hash(&s_fb);
    if (!force && s_has_flushed && h == s_last_fb_hash) return;

    if (oled_flush_fb(&s_fb)) {
        s_last_fb_hash = h;
        s_has_flushed = true;
    } else {
        ESP_LOGW(TAG, "oled flush failed, will retry next tick");
    }
}

// EC11 事件处理（改 app_state，主进程回调会自动应用 PWM/广播）
static void handle_ec11(ec11_event_t e)
{
    // 息屏（或正在收幕）时：首次旋转/短按仅唤醒屏幕、防误触；长按仍直接开关总开关
    bool screen_asleep = s_oled_ok &&
                         (oled_is_sleeping() ||
                          s_ui.phase == OLED_UI_PHASE_SLEEPING ||
                          s_ui.phase == OLED_UI_PHASE_ASLEEP);
    ui_touch();
    if (screen_asleep && e != EC11_EVT_LONG_PRESS) {
        return;
    }

    switch (e) {
    case EC11_EVT_ROTATE_CW:
    case EC11_EVT_ROTATE_CCW: {
        int delta = (e == EC11_EVT_ROTATE_CW) ? 1 : -1;
        app_state_t st;
        app_state_snapshot(&st);
        if (!st.master && delta < 0) break; // 关灯态逆时针误碰不误开灯（与无线遥控一致）
        float rate = dim_stepper_record(&s_ec11_stepper, delta, esp_timer_get_time() / 1000);
        if (st.selected == LAMP_SEL_BOTH) {
            int p0 = 0, p1 = 0;
            dim_stepper_apply_dual(&s_ec11_stepper, st.lamp[0].pct, st.lamp[1].pct,
                                   delta, rate, &p0, &p1);
            app_state_set_both_pct(p0, p1);
        } else {
            int idx = st.selected;
            int pct = dim_stepper_apply(st.lamp[idx].pct, delta, rate);
            app_state_set_pct(idx, pct);
        }
        break;
    }
    case EC11_EVT_SHORT_PRESS: {
        app_state_t st;
        app_state_snapshot(&st);
        app_state_select((st.selected + 1) % (LAMP_COUNT + 1));
        break;
    }
    case EC11_EVT_LONG_PRESS: {
        bool next_master = !app_state_master_on();
        app_state_set_all(next_master);
        app_state_flush_soon(600);
        break;
    }
    default:
        break;
    }
}

static void ui_task(void *arg)
{
    dim_stepper_init(&s_ec11_stepper);
    s_oled_ok = oled_init();
    s_ec11_ok = ec11_init();
    ESP_LOGI(TAG, "UI up: oled=%d ec11=%d", s_oled_ok, s_ec11_ok);

    oled_ui_model_t model;
    int64_t last_tick_us = esp_timer_get_time();
    if (s_oled_ok) {
        ui_touch();
        sync_oled_flip();
        oled_fb_init(&s_fb);
        build_model(&model);
        oled_ui_init(&s_ui, &model);
        oled_ui_render(&s_ui, &model, &s_fb);
        flush_if_changed(true);
    }

    TickType_t last_draw = xTaskGetTickCount();
    while (1) {
        // 1) 消费 EC11 事件（OTA 升级期间忽略旋钮输入，防止误操作触发状态/NVS 写）
        bool ota_active = ota_mgr_is_active();
        bool had_input = false;
        if (s_ec11_ok) {
            ec11_event_t e;
            while ((e = ec11_poll()) != EC11_EVT_NONE) {
                if (ota_active) continue;
                if (s_oled_ok) oled_ui_skip_boot(&s_ui);
                handle_ec11(e);
                had_input = true;
            }
        }

        if (!s_oled_ok) {
            vTaskDelay(pdMS_TO_TICKS(UI_TICK_MS));
            continue;
        }

        // 2) 空闲休眠 / 唤醒状态切换（OTA 期间常亮显示进度）
        int64_t now_us = esp_timer_get_time();
        int64_t idle = now_us - get_last_activity_us();
        uint16_t sleep_sec = app_state_get_oled_sleep_sec();
        bool want_sleep = !ota_active && (sleep_sec > 0) && (idle > (int64_t)sleep_sec * 1000000LL);
        bool force_flush = false;

        if (want_sleep) {
            if (!oled_is_sleeping() && s_ui.phase != OLED_UI_PHASE_SLEEPING &&
                s_ui.phase != OLED_UI_PHASE_ASLEEP) {
                oled_ui_request_sleep(&s_ui);
                last_tick_us = now_us;   // 防止空闲 100ms 大 dt 让熄屏动画首帧直接跳帧
                force_flush = true;
            }
        } else {
            if (oled_is_sleeping()) {
                build_model(&model);
                oled_ui_wake(&s_ui, &model);
                // 关键：开屏前先将硬件对比度置 0 并渲染首帧，再打开显示，彻底消除唤醒突亮
                oled_set_contrast(0);
                s_last_contrast = 0;
                oled_ui_render(&s_ui, &model, &s_fb);
                oled_wake();
                flush_if_changed(true);
                last_tick_us = now_us;
                force_flush = true;
                ESP_LOGI(TAG, "OLED wake");
            } else if (s_ui.phase == OLED_UI_PHASE_SLEEPING ||
                       s_ui.phase == OLED_UI_PHASE_ASLEEP) {
                // 收幕途中又有操作 → 立即反向展幕淡入
                build_model(&model);
                oled_ui_wake(&s_ui, &model);
                last_tick_us = now_us;
                force_flush = true;
            }
        }

        // 3) 若已息屏，保持低频轮询等待唤醒
        if (oled_is_sleeping()) {
            vTaskDelay(pdMS_TO_TICKS(UI_TICK_MS));
            continue;
        }

        // 4) 推进状态机与精确帧率节拍刷屏
        if (sync_oled_flip()) force_flush = true;
        build_model(&model);
        if (s_replay_boot_req) {
            s_replay_boot_req = false;
            oled_ui_replay_boot(&s_ui, &model);
            last_tick_us = now_us;
            force_flush = true;
        }
        bool animating = oled_ui_is_animating(&s_ui, &model);
        TickType_t now_tick = xTaskGetTickCount();
        TickType_t period = pdMS_TO_TICKS(animating ? OLED_ANIM_MS : OLED_DRAW_MS);

        if (force_flush || had_input || (now_tick - last_draw) >= period) {
            float dt = (float)(now_us - last_tick_us) / 1000000.f;
            // 从静止态刚收到输入时，过去的时间是空闲等待而非动画耗时，钳到 1 帧防止瞬移
            if (!animating && dt > (float)OLED_ANIM_MS / 1000.f) {
                dt = (float)OLED_ANIM_MS / 1000.f;
            }
            last_tick_us = now_us;

            oled_ui_phase_t prev_phase = s_ui.phase;
            oled_ui_tick(&s_ui, &model, dt);
            // 开屏动画结束刚切入主页时重置空闲计时，保证完整显示设定时长（默认 15s）后再熄屏
            if (prev_phase == OLED_UI_PHASE_BOOT && s_ui.phase == OLED_UI_PHASE_ACTIVE) {
                ui_touch();
            }

            if (oled_ui_ready_to_sleep(&s_ui)) {
                oled_fb_clear(&s_fb);
                flush_if_changed(true);
                oled_sleep();
                ESP_LOGI(TAG, "OLED sleep (idle)");
            } else {
                oled_ui_render(&s_ui, &model, &s_fb);
                flush_if_changed(force_flush);
            }
            last_draw = now_tick;
            animating = oled_ui_is_animating(&s_ui, &model);
        }

        if (animating) {
            // 精确补偿剩余帧时间，消除固定 5ms 轮询导致的 22~25ms 帧抖动
            TickType_t elapsed = xTaskGetTickCount() - last_draw;
            TickType_t target = pdMS_TO_TICKS(OLED_ANIM_MS);
            TickType_t wait_ticks = (elapsed < target) ? (target - elapsed) : 1;
            vTaskDelay(wait_ticks);
        } else {
            vTaskDelay(pdMS_TO_TICKS(UI_TICK_MS));
        }
    }
}

void ui_start(void)
{
    set_last_activity_us(esp_timer_get_time());
    if (xTaskCreate(ui_task, "ui", 4096, NULL, 12, NULL) != pdPASS) {
        // 失败只影响 OLED/旋钮，灯与网络仍工作；但必须留下日志，否则"UI 没反应"无从排查
        ESP_LOGE(TAG, "ui task create failed (OLED/EC11 unavailable)");
    }
}
