// ble_remote.c — ESP32-C3 NimBLE 被动扫描接收端（与 Wi-Fi 时分共存）
#include "ble_remote.h"
#include "ble_remote_proto.h"
#include "app_config.h"
#include "app_state.h"
#include "dim_ctrl.h"
#include "ui_task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#endif

static const char *TAG = "ble_rem";

static ble_remote_rx_t s_rx;
static SemaphoreHandle_t s_lock = NULL;
static uint32_t s_pair_seq = 0;   // 单调配对成功计数（支持已绑定设备重复配对提示）
static int s_preset_cursor = 0;
static int s_last_single_ch = 0; // 记忆上次选中的单路 (0 或 1)，供单/双路切换恢复
static dim_stepper_t s_rot_stepper;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void lock(void)   { if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock(void) { if (s_lock) xSemaphoreGive(s_lock); }

static int clamp_pct(int v)
{
    if (v < 0) return 0;
    if (v > 100) return 100;
    return v;
}

static void apply_yw_atomic(int y_pct, int w_pct)
{
    bool sw = app_state_get_lamp_swap();
    if (sw) app_state_set_both_pct(w_pct, y_pct);
    else    app_state_set_both_pct(y_pct, w_pct);
}

static void exec_rot_action(uint8_t act, int8_t delta)
{
    if (delta == 0) return;
    switch (act) {
    case APP_REM_ROT_SELECTED: {
        app_state_t st;
        app_state_snapshot(&st);
        if (!st.master && delta < 0) break; // 关灯态逆时针调暗不误开灯
        float rate = dim_stepper_record(&s_rot_stepper, (int)delta, now_ms());
        if (st.selected == LAMP_SEL_BOTH) {
            int p0 = 0, p1 = 0;
            dim_stepper_apply_dual(&s_rot_stepper, st.lamp[0].pct, st.lamp[1].pct,
                                   (int)delta, rate, &p0, &p1);
            app_state_set_both_pct(p0, p1);
        } else {
            int idx = st.selected;
            app_state_set_pct(idx, dim_stepper_apply(st.lamp[idx].pct, (int)delta, rate));
        }
        break;
    }
    case APP_REM_ROT_BRIGHT_ALL: {
        app_state_t st;
        app_state_snapshot(&st);
        if (!st.master && delta < 0) break; // 关灯态逆时针调暗不误开灯
        float rate = dim_stepper_record(&s_rot_stepper, (int)delta, now_ms());
        int p0 = 0, p1 = 0;
        dim_stepper_apply_dual(&s_rot_stepper, st.lamp[0].pct, st.lamp[1].pct,
                               (int)delta, rate, &p0, &p1);
        app_state_set_both_pct(p0, p1);
        break;
    }
    case APP_REM_ROT_WARM_SHIFT: {
        app_state_t st;
        app_state_snapshot(&st);
        if (!st.master) break; // 关灯态倾斜晃动不误开灯调色温
        float rate = dim_stepper_record(&s_rot_stepper, (int)delta, now_ms());
        bool sw = app_state_get_lamp_swap();
        int y_idx = sw ? 1 : 0;
        int w_idx = sw ? 0 : 1;
        int ny = 0, nw = 0;
        dim_step_warm_shift(st.lamp[y_idx].pct, st.lamp[w_idx].pct,
                            (int)delta, rate, &ny, &nw);
        apply_yw_atomic(ny, nw);
        break;
    }
    case APP_REM_ROT_PRESET: {
        app_preset_t list[APP_PRESET_MAX];
        int n = app_state_get_presets(list, APP_PRESET_MAX);
        if (n <= 0) break;
        int step = (delta > 0) ? 1 : -1;
        s_preset_cursor = (s_preset_cursor + step + n) % n;
        apply_yw_atomic(list[s_preset_cursor].y, list[s_preset_cursor].w);
        break;
    }
    default:
        break;
    }
}

static void exec_btn_action(uint8_t act)
{
    switch (act) {
    case APP_REM_BTN_SWITCH_CH: {
        app_state_t st;
        app_state_snapshot(&st);
        // 仅在单路 Y <-> W 之间切换；若当前在双路，则切回上次单路
        int next = (st.selected < LAMP_COUNT) ? ((st.selected + 1) % LAMP_COUNT) : s_last_single_ch;
        s_last_single_ch = next;
        app_state_select(next);
        break;
    }
    case APP_REM_BTN_TOGGLE_BOTH: {
        app_state_t st;
        app_state_snapshot(&st);
        // 仅在单路 <-> 双路模式间切换，不改变原有 Y/W 选中路
        if (st.selected == LAMP_SEL_BOTH) {
            app_state_select(s_last_single_ch);
        } else {
            s_last_single_ch = st.selected;
            app_state_select(LAMP_SEL_BOTH);
        }
        break;
    }
    case APP_REM_BTN_NEXT_PRESET: {
        exec_rot_action(APP_REM_ROT_PRESET, 1);
        break;
    }
    case APP_REM_BTN_TOGGLE: {
        app_state_set_all(!app_state_master_on());
        app_state_flush_soon(600);
        break;
    }
    default:
        break;
    }
}

static void execute_cmd(const ble_remote_frame_t *f)
{
    ui_touch();   // 无线盲操同步唤醒本体 OLED 提供视觉反馈

    switch (f->cmd) {
    case BLE_REMOTE_CMD_ROTATE:
        exec_rot_action(APP_REM_ROT_SELECTED, f->arg);
        break;
    case BLE_REMOTE_CMD_SHORT_PRESS:
        exec_btn_action(APP_REM_BTN_SWITCH_CH);
        break;
    case BLE_REMOTE_CMD_LONG_PRESS:
        exec_btn_action(APP_REM_BTN_TOGGLE);
        break;
    case BLE_REMOTE_CMD_PRESS_ROTATE:
        exec_rot_action(APP_REM_ROT_PRESET, f->arg);
        break;
    case BLE_REMOTE_CMD_POWER_ON:
        app_state_set_all(true);
        app_state_flush_soon(600);
        break;
    case BLE_REMOTE_CMD_POWER_OFF:
        app_state_set_all(false);
        app_state_flush_soon(600);
        break;
    case BLE_REMOTE_CMD_PRESET_IDX: {
        int idx = (int)f->arg;
        app_preset_t list[APP_PRESET_MAX];
        int n = app_state_get_presets(list, APP_PRESET_MAX);
        if (idx < 0 || idx >= n) break;
        s_preset_cursor = idx;
        apply_yw_atomic(list[idx].y, list[idx].w);
        ESP_LOGI(TAG, "preset[%d] -> %s (Y=%d W=%d)",
                 idx, list[idx].name, list[idx].y, list[idx].w);
        break;
    }
    case BLE_REMOTE_CMD_BRIGHT_ALL:
        exec_rot_action(APP_REM_ROT_BRIGHT_ALL, f->arg);
        break;
    case BLE_REMOTE_CMD_WARM_SHIFT:
        exec_rot_action(APP_REM_ROT_WARM_SHIFT, f->arg);
        break;
    case BLE_REMOTE_CMD_SET_PCT_Y: {
        bool sw = app_state_get_lamp_swap();
        app_state_set_pct(sw ? 1 : 0, clamp_pct((int)f->arg));
        break;
    }
    case BLE_REMOTE_CMD_SET_PCT_W: {
        bool sw = app_state_get_lamp_swap();
        app_state_set_pct(sw ? 0 : 1, clamp_pct((int)f->arg));
        break;
    }
    // 方块物理事件：按 Web 可配置映射表执行
    case BLE_REMOTE_EVT_FLIP_UP: {
        app_remote_cfg_t cfg;
        app_state_get_remote_cfg(&cfg);
        if (cfg.flip_power) { app_state_set_all(true); app_state_flush_soon(600); }
        break;
    }
    case BLE_REMOTE_EVT_FLIP_DOWN: {
        app_remote_cfg_t cfg;
        app_state_get_remote_cfg(&cfg);
        if (cfg.flip_power) { app_state_set_all(false); app_state_flush_soon(600); }
        break;
    }
    case BLE_REMOTE_EVT_FLAT_ROT: {
        app_remote_cfg_t cfg;
        app_state_get_remote_cfg(&cfg);
        exec_rot_action(cfg.flat_rot, f->arg);
        break;
    }
    case BLE_REMOTE_EVT_TILT_ROT: {
        app_remote_cfg_t cfg;
        app_state_get_remote_cfg(&cfg);
        exec_rot_action(cfg.tilt_rot, f->arg);
        break;
    }
    case BLE_REMOTE_EVT_EDGE_FLICK: {
        app_remote_cfg_t cfg;
        app_state_get_remote_cfg(&cfg);
        exec_btn_action(cfg.edge_flick);
        break;
    }
    case BLE_REMOTE_EVT_BTN_DBLCLICK: {
        app_remote_cfg_t cfg;
        app_state_get_remote_cfg(&cfg);
        exec_btn_action(cfg.btn_dblclick);
        break;
    }
    case BLE_REMOTE_EVT_BTN_CLICK: {
        app_remote_cfg_t cfg;
        app_state_get_remote_cfg(&cfg);
        exec_btn_action(cfg.btn_click);
        break;
    }
    case BLE_REMOTE_EVT_EDGE_STAND: {
        app_remote_cfg_t cfg;
        app_state_get_remote_cfg(&cfg);
        if (!cfg.edge_preset) break;
        int idx = (int)f->arg;
        app_preset_t list[APP_PRESET_MAX];
        int n = app_state_get_presets(list, APP_PRESET_MAX);
        if (idx < 0 || idx >= n) break;
        s_preset_cursor = idx;
        apply_yw_atomic(list[idx].y, list[idx].w);
        break;
    }
    default:
        break;
    }
}

#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
static uint8_t s_own_addr_type = BLE_OWN_ADDR_PUBLIC;
static volatile bool s_ble_synced = false;
static volatile bool s_paused = false;

static void start_passive_scan(void);

static int on_gap_event(struct ble_gap_event *ev, void *arg)
{
    (void)arg;
    if (ev->type == BLE_GAP_EVENT_DISC) {
        const uint8_t *mfg = NULL;
        size_t mfg_len = 0;
        if (!ble_remote_extract_mfg(ev->disc.data, ev->disc.length_data, &mfg, &mfg_len)) {
            return 0;
        }
        ble_remote_frame_t frame;
        uint32_t ids[BLE_REMOTE_MAX_BOUND] = {0};
        size_t n_ids = 0;
        bool save_ok = true;
        lock();
        ble_remote_rx_t prev = s_rx;
        ble_remote_res_t res = ble_remote_rx_process(&s_rx, mfg, mfg_len, now_ms(), &frame);
        if (res == BLE_REMOTE_RES_PAIRED) {
            n_ids = ble_remote_rx_get_ids(&s_rx, ids, BLE_REMOTE_MAX_BOUND);
            // 与 NVS 写入同锁串行化，避免与并发解绑产生 RAM/NVS 分裂或旧快照覆盖
            save_ok = app_state_set_remote_ids(ids, (int)n_ids);
            if (!save_ok) s_rx = prev;
            else s_pair_seq++;
        }
        unlock();

        if (res == BLE_REMOTE_RES_PAIRED) {
            if (save_ok) {
                ui_touch();
                ESP_LOGI(TAG, "paired remote 0x%08lX (seq=%u, total=%u)",
                         (unsigned long)frame.dev_id, (unsigned)frame.seq, (unsigned)n_ids);
            } else {
                ESP_LOGE(TAG, "pair save failed for 0x%08lX (rolled back)",
                         (unsigned long)frame.dev_id);
            }
        } else if (res == BLE_REMOTE_RES_FULL) {
            ESP_LOGW(TAG, "pair rejected for 0x%08lX: bound list full (%u)",
                     (unsigned long)frame.dev_id, (unsigned)BLE_REMOTE_MAX_BOUND);
        } else if (res == BLE_REMOTE_RES_CMD) {
            execute_cmd(&frame);
        }
    } else if (ev->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        // 扫描意外结束时自动恢复（OTA 主动暂停期间不重启）
        if (!s_paused) {
            start_passive_scan();
        }
    }
    return 0;
}

static bool is_paused_locked(void)
{
    lock();
    bool p = s_paused;
    unlock();
    return p;
}

static void start_passive_scan(void)
{
    if (is_paused_locked()) return;
    struct ble_gap_disc_params params = {0};
    params.passive = 1;            // 被动扫描：不发 SCAN_REQ，最小化对 Wi-Fi 的干扰
    params.filter_duplicates = 0;  // 必须关闭硬件去重，否则同 MAC 的新 seq 帧会被丢弃
    params.itvl = 64;              // 64 * 0.625ms = 40ms
    params.window = 28;            // 28 * 0.625ms = 17.5ms（~44% 占空比不变，最长盲区 45ms → 22.5ms 减半）

    int rc = ble_gap_disc(s_own_addr_type, BLE_HS_FOREVER, &params, on_gap_event, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gap_disc failed rc=%d", rc);
    } else {
        lock();
        size_t bound_n = ble_remote_rx_count(&s_rx);
        unlock();
        ESP_LOGI(TAG, "BLE passive scan started (bound=%u)", (unsigned)bound_n);
    }
}

static void on_ble_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE reset reason=%d", reason);
}

static void on_ble_sync(void)
{
    if (ble_hs_id_infer_auto(0, &s_own_addr_type) != 0) {
        ESP_LOGW(TAG, "ble_hs_id_infer_auto failed");
        return;
    }
    s_ble_synced = true;
    if (!s_paused) {
        start_passive_scan();
    }
}

static void ble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}
#endif

void ble_remote_start(void)
{
    dim_stepper_init(&s_rot_stepper);
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        ESP_LOGE(TAG, "ble mutex create failed, wireless remote disabled");
        return;
    }
    uint32_t ids[BLE_REMOTE_MAX_BOUND] = {0};
    int n = app_state_get_remote_ids(ids, BLE_REMOTE_MAX_BOUND);
    ble_remote_rx_init_list(&s_rx, ids, (size_t)n);

#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
    esp_err_t ret = nimble_port_init();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "nimble_port_init failed (%d), wireless remote disabled", (int)ret);
        return;
    }
    ble_hs_cfg.reset_cb = on_ble_reset;
    ble_hs_cfg.sync_cb  = on_ble_sync;
    nimble_port_freertos_init(ble_host_task);
#else
    ESP_LOGI(TAG, "BLE disabled in sdkconfig, wireless remote inactive");
#endif
}

void ble_remote_start_pairing(int duration_sec)
{
    lock();
    ble_remote_rx_start_pairing(&s_rx, now_ms(), duration_sec);
    unlock();
    ESP_LOGI(TAG, "pairing window open (%ds)", duration_sec);
}

bool ble_remote_is_pairing(void)
{
    lock();
    bool r = ble_remote_rx_is_pairing(&s_rx, now_ms());
    unlock();
    return r;
}

int ble_remote_pairing_remain_sec(void)
{
    lock();
    int r = ble_remote_rx_pairing_remain_sec(&s_rx, now_ms());
    unlock();
    return r;
}

uint32_t ble_remote_pair_seq(void)
{
    lock();
    uint32_t seq = s_pair_seq;
    unlock();
    return seq;
}

uint32_t ble_remote_bound_id(void)
{
    lock();
    uint32_t id = ble_remote_rx_first_id(&s_rx);
    unlock();
    return id;
}

size_t ble_remote_bound_ids(uint32_t *out, size_t max_count)
{
    lock();
    size_t n = ble_remote_rx_get_ids(&s_rx, out, max_count);
    unlock();
    return n;
}

ble_unbind_res_t ble_remote_unbind_id(uint32_t dev_id)
{
    if (!s_lock) return BLE_UNBIND_ERR;
    lock();
    ble_remote_rx_t tmp = s_rx;
    if (!ble_remote_rx_unbind_id(&tmp, dev_id)) {
        unlock();
        return BLE_UNBIND_NOT_FOUND;
    }
    uint32_t ids[BLE_REMOTE_MAX_BOUND] = {0};
    size_t n = ble_remote_rx_get_ids(&tmp, ids, BLE_REMOTE_MAX_BOUND);
    bool ok = app_state_set_remote_ids(ids, (int)n);
    if (ok) s_rx = tmp;
    unlock();
    return ok ? BLE_UNBIND_OK : BLE_UNBIND_ERR;
}

bool ble_remote_unbind(void)
{
    if (!s_lock) return false;
    lock();
    bool ok = app_state_set_remote_ids(NULL, 0);
    if (ok) ble_remote_rx_unbind(&s_rx);
    unlock();
    if (ok) ESP_LOGI(TAG, "all remotes unbound");
    return ok;
}

bool ble_remote_set_bound_ids(const uint32_t *ids, size_t count)
{
    if (!s_lock) return false;
    lock();
    bool ok = app_state_set_remote_ids(ids, (int)count);
    if (ok) ble_remote_rx_init_list(&s_rx, ids, count);
    unlock();
    if (ok) ESP_LOGI(TAG, "bound remotes replaced (%u)", (unsigned)count);
    return ok;
}

void ble_remote_reload_bound(void)
{
    lock();
    uint32_t ids[BLE_REMOTE_MAX_BOUND] = {0};
    int n = app_state_get_remote_ids(ids, BLE_REMOTE_MAX_BOUND);
    ble_remote_rx_init_list(&s_rx, ids, (size_t)n);
    unlock();
    ESP_LOGI(TAG, "reloaded bound remotes (%d)", n);
}

void ble_remote_set_paused(bool paused)
{
#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
    lock();
    s_paused = paused;
    unlock();
    if (!s_ble_synced) return;
    if (paused) {
        if (ble_gap_disc_active()) {
            int rc = ble_gap_disc_cancel();
            ESP_LOGI(TAG, "BLE passive scan paused (rc=%d)", rc);
        }
    } else {
        if (!ble_gap_disc_active()) {
            start_passive_scan();
        }
    }
#else
    (void)paused;
#endif
}
