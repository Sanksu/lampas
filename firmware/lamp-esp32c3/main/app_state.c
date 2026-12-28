// app_state.c — 状态真源 + NVS 持久化
// 设计要点：
//  - 设备状态是唯一真源；EC11 与 Web 都改这一份。
//  - 写 NVS 不频繁：改动后标记 dirty，稳定超过 5s 才合写一次（"方案1变体"）；
//    EC11 长按（切换总开关）时额外强制 flush 一次。
//  - 用 FreeRTOS 互斥量（s_lock）保护结构体读写（多任务），回调在锁外触发。
#include "app_state.h"
#include "app_config.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdlib.h>   // abort()

static const char *TAG = "state";
static const char *NVS_NS = "lamp";
static const char *NVS_KEY = "state";

static app_state_t     s_st;
static SemaphoreHandle_t s_lock;
static state_change_cb_t s_cb;
static bool     s_dirty = false;
static int64_t  s_last_change_us = 0;
static int64_t  s_flush_due_us = 0;     // 延迟快速落盘截止时刻（0 = 走默认 5s 合并窗口）
static int64_t  s_next_try_us = 0;      // 落盘失败后的下次重试时间（退避）
static int      s_fail_count = 0;       // 连续失败次数
static bool     s_lamp_swap = false;    // 通道 Y/W 位置调换缓存（NVS 键 "swap"）
static bool     s_oled_flip = false;    // OLED 180° 翻转缓存（NVS 键 "oflip"）
static uint8_t  s_boot_style = 0;       // OLED 开屏动画风格缓存（NVS 键 "bstyle"）
static uint16_t s_oled_sleep_sec = APP_OLED_SLEEP_DEFAULT_SEC;  // OLED 熄屏时间（NVS 键 "osleep"）

#define PERSIST_DELAY_US  (5LL * 1000 * 1000)   // 5s 合并窗口
#define PERSIST_RETRY_MIN_US (1LL * 1000 * 1000)   // 退避基数 1s：第 n 次失败后等「基数 << n」，即从 2s 起
#define PERSIST_RETRY_MAX_US (30LL * 1000 * 1000)  // 退避上限 30s

static void lock(void)   { xSemaphoreTake(s_lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_lock); }

// 通知外部（WebSocket/OLED），在锁外调用
static void notify(void) { if (s_cb) s_cb(); }

static void load_from_nvs(void)
{
    // 默认值：灯灭、50%
    for (int i = 0; i < LAMP_COUNT; i++) {
        s_st.lamp[i].on = false;
        s_st.lamp[i].pct = 50;
        s_st.lamp[i].prev_pct = 50;
    }
    s_st.selected = 0;
    s_st.master = false;

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "no saved state, use defaults");
        return;
    }
    uint8_t buf[LAMP_COUNT * 3 + 1];   // 每灯3字节 + master 1字节
    size_t len = sizeof(buf);
    if (nvs_get_blob(h, NVS_KEY, buf, &len) == ESP_OK && len == sizeof(buf)) {
        // 布局：每灯 3 字节 [on, pct, prev_pct]，末尾 1 字节 master
        for (int i = 0; i < LAMP_COUNT; i++) {
            s_st.lamp[i].on      = buf[i*3+0] != 0;
            s_st.lamp[i].pct     = buf[i*3+1] > 100 ? 100 : buf[i*3+1];
            s_st.lamp[i].prev_pct= buf[i*3+2] > 100 ? 100 : buf[i*3+2];
            ESP_LOGI(TAG, "loaded L%d: on=%d pct=%d", i, s_st.lamp[i].on, s_st.lamp[i].pct);
        }
        s_st.master = buf[LAMP_COUNT * 3] != 0;
    } else {
        // 旧格式（无 master 字段，长度不符）→ 用默认值，不误读
        ESP_LOGI(TAG, "saved blob size mismatch (%d), use defaults", (int)len);
    }
    nvs_close(h);
}

static bool write_to_nvs_locked(void)
{
    uint8_t buf[LAMP_COUNT * 3 + 1];
    for (int i = 0; i < LAMP_COUNT; i++) {
        buf[i*3+0] = s_st.lamp[i].on ? 1 : 0;
        buf[i*3+1] = s_st.lamp[i].pct;
        buf[i*3+2] = s_st.lamp[i].prev_pct;
    }
    buf[LAMP_COUNT * 3] = s_st.master ? 1 : 0;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open failed");
        return false;
    }
    bool ok = (nvs_set_blob(h, NVS_KEY, buf, sizeof(buf)) == ESP_OK);
    if (ok) ok = (nvs_commit(h) == ESP_OK);
    nvs_close(h);
    if (ok) ESP_LOGI(TAG, "state persisted");
    else    ESP_LOGW(TAG, "state persist failed");
    return ok;
}

void app_state_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        // 没有锁就无法保证多任务下的状态一致性；继续跑会随机出错，直接报错并停在此处
        ESP_LOGE(TAG, "state mutex create failed, aborting");
        abort();
    }
    s_dirty = false;
    s_last_change_us = 0;
    s_flush_due_us = 0;
    s_next_try_us = 0;
    s_fail_count = 0;
    load_from_nvs();

    // 加载通道 Y/W 位置调换、OLED 翻转、开屏风格与熄屏时间
    s_lamp_swap = false;
    s_oled_flip = false;
    s_boot_style = 0;
    s_oled_sleep_sec = APP_OLED_SLEEP_DEFAULT_SEC;
    {
        nvs_handle_t h;
        uint8_t v = 0;
        if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
            if (nvs_get_u8(h, "swap", &v) == ESP_OK) s_lamp_swap = (v != 0);
            if (nvs_get_u8(h, "oflip", &v) == ESP_OK) s_oled_flip = (v != 0);
            if (nvs_get_u8(h, "bstyle", &v) == ESP_OK && v < APP_BOOT_STYLE_COUNT) s_boot_style = v;
            uint16_t sv = 0;
            size_t slen = sizeof(sv);
            if (nvs_get_blob(h, "osleep", &sv, &slen) == ESP_OK && slen == sizeof(sv) &&
                (sv == 0 || (sv >= APP_OLED_SLEEP_MIN_SEC && sv <= APP_OLED_SLEEP_MAX_SEC))) {
                s_oled_sleep_sec = sv;
            }
            nvs_close(h);
        }
    }

    // 应用上电策略：覆盖 master（及相应两路开关）
    app_boot_mode_t bm = app_state_get_boot_mode();
    if (bm == BOOT_ALL_ON) {
        app_state_set_all(true);
        ESP_LOGI(TAG, "boot mode: ALL_ON");
    } else if (bm == BOOT_ALL_OFF) {
        app_state_set_all(false);
        ESP_LOGI(TAG, "boot mode: ALL_OFF");
    } else {
        ESP_LOGI(TAG, "boot mode: RESTORE (master=%d)", s_st.master);
    }
}

void app_state_snapshot(app_state_t *out)
{
    lock();
    *out = s_st;
    unlock();
}

static void mark_changed(void)
{
    s_dirty = true;
    s_last_change_us = esp_timer_get_time();
    s_flush_due_us = 0;
}

bool app_state_set_pct(int idx, int pct)
{
    if (idx < 0 || idx >= LAMP_COUNT) return false;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    bool changed = false;
    lock();
    bool need_update = (s_st.lamp[idx].pct != (uint8_t)pct)
                    || (pct > 0 && (!s_st.master || !s_st.lamp[idx].on))
                    || (pct == 0 && s_st.lamp[idx].on);
    if (need_update) {
        s_st.lamp[idx].pct = (uint8_t)pct;
        if (pct > 0) {
            bool was_off = !s_st.master;
            // 亮度>0：记为记忆亮度，并无条件点亮该路 + 打开总开关。
            // 旋钮与网页滑块都是"我要这路亮"的动作，不必先手动开总开关。
            s_st.lamp[idx].prev_pct = (uint8_t)pct;
            s_st.master = true;
            s_st.lamp[idx].on = true;
            // 总开关由关转开时，另一路若本来有亮度（pct>0）也同步点亮，
            // 保持与网页（显示“全部开启”）和 OLED 滑条完全一致；pct==0 的路保持不亮。
            if (was_off) {
                for (int i = 0; i < LAMP_COUNT; i++) {
                    if (i != idx) s_st.lamp[i].on = (s_st.lamp[i].pct > 0);
                }
            }
        } else {
            // pct==0：置该路不亮，保留 prev_pct 作为原亮度记忆
            s_st.lamp[idx].on = false;
        }
        changed = true;

        // 自动关总开关：两路都被调到 0（pct 全 0）时，总开关自动关闭
        bool all_zero = true;
        for (int i = 0; i < LAMP_COUNT; i++) {
            if (s_st.lamp[i].pct != 0) { all_zero = false; break; }
        }
        if (all_zero && s_st.master) {
            s_st.master = false;
            for (int i = 0; i < LAMP_COUNT; i++) s_st.lamp[i].on = false;
        }
        mark_changed();
    }
    unlock();
    if (changed) notify();
    return changed;
}

bool app_state_set_both_pct(int pct0, int pct1)
{
    int targets[LAMP_COUNT] = { pct0, pct1 };
    for (int i = 0; i < LAMP_COUNT; i++) {
        if (targets[i] < 0) targets[i] = 0;
        if (targets[i] > 100) targets[i] = 100;
    }

    bool any_lit = false;
    for (int i = 0; i < LAMP_COUNT; i++) {
        if (targets[i] > 0) { any_lit = true; break; }
    }

    bool changed = false;
    lock();
    for (int i = 0; i < LAMP_COUNT; i++) {
        uint8_t tp = (uint8_t)targets[i];
        bool ton = (tp > 0);
        if (s_st.lamp[i].pct != tp) {
            s_st.lamp[i].pct = tp;
            changed = true;
        }
        if (tp > 0 && s_st.lamp[i].prev_pct != tp) {
            s_st.lamp[i].prev_pct = tp;
            changed = true;
        }
        if (s_st.lamp[i].on != ton) {
            s_st.lamp[i].on = ton;
            changed = true;
        }
    }
    if (s_st.master != any_lit) {
        s_st.master = any_lit;
        changed = true;
    }
    if (changed) mark_changed();
    unlock();
    if (changed) notify();
    return changed;
}

bool app_state_set_on(int idx, bool on)
{
    if (idx < 0 || idx >= LAMP_COUNT) return false;
    bool changed = false;
    lock();
    if (s_st.lamp[idx].on != on) {
        s_st.lamp[idx].on = on;
        if (on) {
            // 单路开灯时若总开关关着，一并打开总开关（否则 lamp.on=1 但 master=0 → 灯不亮）
            s_st.master = true;
            // 恢复关前亮度；若记忆为 0 则给 50
            if (s_st.lamp[idx].prev_pct == 0) s_st.lamp[idx].prev_pct = 50;
            s_st.lamp[idx].pct = s_st.lamp[idx].prev_pct;
        } else {
            // 所有通道均已熄灭时同步关闭总开关（保留各路 pct），防止全端残留 ON
            bool any_lit = false;
            for (int i = 0; i < LAMP_COUNT; i++) {
                if (s_st.lamp[i].on && s_st.lamp[i].pct > 0) { any_lit = true; break; }
            }
            if (!any_lit && s_st.master) {
                s_st.master = false;
                for (int i = 0; i < LAMP_COUNT; i++) s_st.lamp[i].on = false;
            }
        }
        mark_changed();
        changed = true;
    }
    unlock();
    if (changed) notify();
    return changed;
}

bool app_state_toggle(int idx)
{
    if (idx < 0 || idx >= LAMP_COUNT) return false;
    bool cur;
    lock(); cur = s_st.lamp[idx].on; unlock();
    return app_state_set_on(idx, !cur);
}

bool app_state_set_all(bool on)
{
    bool changed = false;
    lock();
    if (on) {
        // 若两路 pct 全 0（没有可点亮的灯），开总开关时统一给默认亮度 1%，
        // 让"点开总开关"总能看到灯亮。注意：不用 prev_pct 恢复——set_pct 在 pct=0 时
        // 会保留 prev_pct，若拿它恢复就会变回旧亮度（如 50%），1% 默认值就失效了。
        bool all_zero = true;
        for (int i = 0; i < LAMP_COUNT; i++) {
            if (s_st.lamp[i].pct != 0) { all_zero = false; break; }
        }
        if (all_zero) {
            for (int i = 0; i < LAMP_COUNT; i++) {
                s_st.lamp[i].pct = 1;
                s_st.lamp[i].prev_pct = 1;
                s_st.lamp[i].on = true;
            }
            if (s_st.master != true) { s_st.master = true; }
            mark_changed();
            unlock();
            notify();
            return true;
        }
    }
    if (s_st.master != on) { s_st.master = on; changed = true; }
    for (int i = 0; i < LAMP_COUNT; i++) {
        if (on) {
            // 开总开关：尊重每路当前设定 pct。pct>0 才点亮，pct==0 保持不亮（不强行拉回记忆值）。
            // 这样"关总开关时把某路拖到 0"后，再开总开关该路仍为 0/不亮。
            bool want_on = (s_st.lamp[i].pct > 0);
            if (s_st.lamp[i].on != want_on) {
                s_st.lamp[i].on = want_on;
                changed = true;
            }
        } else {
            // 关总开关：两路 on=false（pct 保留，便于下次开时恢复）
            if (s_st.lamp[i].on != false) {
                s_st.lamp[i].on = false;
                changed = true;
            }
        }
    }
    if (changed) mark_changed();
    unlock();
    if (changed) notify();
    return changed;
}

bool app_state_master_on(void)
{
    bool r;
    lock(); r = s_st.master; unlock();
    return r;
}

bool app_state_select(int idx)
{
    if (idx < 0 || idx > LAMP_SEL_BOTH) return false;
    bool changed = false;
    lock();
    // selected 只是 UI 选中态，不落盘，故不 mark_changed（避免每次短按白写一次 NVS）
    if (s_st.selected != idx) { s_st.selected = idx; changed = true; }
    unlock();
    if (changed) notify();
    return changed;
}

void app_state_flush_now(void)
{
    lock();
    if (write_to_nvs_locked()) {
        s_dirty = false;
        s_flush_due_us = 0;
        s_fail_count = 0;
        s_next_try_us = 0;
    }
    unlock();
}

void app_state_flush_soon(uint32_t delay_ms)
{
    lock();
    s_dirty = true;
    s_flush_due_us = esp_timer_get_time() + (int64_t)delay_ms * 1000LL;
    unlock();
}

void app_state_persist_tick(void)
{
    lock();
    int64_t now = esp_timer_get_time();
    bool due = (s_flush_due_us > 0)
                   ? (now >= s_flush_due_us)
                   : ((now - s_last_change_us) > PERSIST_DELAY_US);
    if (s_dirty && due && now >= s_next_try_us) {
        if (write_to_nvs_locked()) {
            s_dirty = false;
            s_flush_due_us = 0;
            s_fail_count = 0;          // 成功，退避清零
            s_next_try_us = 0;
        } else {
            // 失败退避：2s 起倍增，封顶 30s，避免每周期狂刷 NVS 与日志
            s_fail_count++;
            int64_t backoff = PERSIST_RETRY_MIN_US << (s_fail_count > 5 ? 5 : s_fail_count);
            if (backoff > PERSIST_RETRY_MAX_US) backoff = PERSIST_RETRY_MAX_US;
            s_next_try_us = now + backoff;
        }
    }
    unlock();
}

void app_state_set_change_cb(state_change_cb_t cb)
{
    s_cb = cb;
}

// ---------- 上电策略（独立 NVS 键 "boot"）----------
#define NVS_KEY_BOOT "boot"

app_boot_mode_t app_state_get_boot_mode(void)
{
    nvs_handle_t h;
    uint8_t v = BOOT_RESTORE;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, NVS_KEY_BOOT, &v) != ESP_OK) v = BOOT_RESTORE;
        nvs_close(h);
    }
    if (v > BOOT_ALL_OFF) v = BOOT_RESTORE;   // 越界保护
    return (app_boot_mode_t)v;
}

bool app_state_set_boot_mode(app_boot_mode_t mode)
{
    if ((int)mode < (int)BOOT_RESTORE || (int)mode > (int)BOOT_ALL_OFF) mode = BOOT_RESTORE;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "boot mode nvs_open failed");
        return false;
    }
    bool ok = (nvs_set_u8(h, NVS_KEY_BOOT, (uint8_t)mode) == ESP_OK);
    if (ok) ok = (nvs_commit(h) == ESP_OK);
    nvs_close(h);
    if (ok) ESP_LOGI(TAG, "boot mode set to %d", (int)mode);
    else    ESP_LOGW(TAG, "boot mode save failed");
    return ok;
}

// ---------- 通道 Y/W 位置调换（独立 NVS 键 "swap"）----------
#define NVS_KEY_SWAP "swap"

bool app_state_get_lamp_swap(void)
{
    bool r;
    lock(); r = s_lamp_swap; unlock();
    return r;
}

bool app_state_set_lamp_swap(bool swap)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "lamp swap nvs_open failed");
        return false;
    }
    bool ok = (nvs_set_u8(h, NVS_KEY_SWAP, swap ? 1 : 0) == ESP_OK);
    if (ok) ok = (nvs_commit(h) == ESP_OK);
    nvs_close(h);
    if (!ok) {
        ESP_LOGW(TAG, "lamp swap save failed");
        return false;
    }
    lock(); s_lamp_swap = swap; unlock();
    ESP_LOGI(TAG, "lamp swap set to %d", swap ? 1 : 0);
    notify();
    return true;
}

// ---------- OLED 180° 翻转（独立 NVS 键 "oflip"）----------
#define NVS_KEY_OLED_FLIP "oflip"

bool app_state_get_oled_flip(void)
{
    bool r;
    lock(); r = s_oled_flip; unlock();
    return r;
}

bool app_state_set_oled_flip(bool flip)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "oled flip nvs_open failed");
        return false;
    }
    bool ok = (nvs_set_u8(h, NVS_KEY_OLED_FLIP, flip ? 1 : 0) == ESP_OK);
    if (ok) ok = (nvs_commit(h) == ESP_OK);
    nvs_close(h);
    if (!ok) {
        ESP_LOGW(TAG, "oled flip save failed");
        return false;
    }
    lock(); s_oled_flip = flip; unlock();
    ESP_LOGI(TAG, "oled flip set to %d", flip ? 1 : 0);
    notify();
    return true;
}

// ---------- OLED 开屏动画风格（独立 NVS 键 "bstyle"，0..2）----------
#define NVS_KEY_BOOT_STYLE "bstyle"

uint8_t app_state_get_boot_style(void)
{
    uint8_t r;
    lock(); r = s_boot_style; unlock();
    return r;
}

bool app_state_set_boot_style(uint8_t style)
{
    if (style >= APP_BOOT_STYLE_COUNT) return false;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "boot style nvs_open failed");
        return false;
    }
    bool ok = (nvs_set_u8(h, NVS_KEY_BOOT_STYLE, style) == ESP_OK);
    if (ok) ok = (nvs_commit(h) == ESP_OK);
    nvs_close(h);
    if (!ok) {
        ESP_LOGW(TAG, "boot style save failed");
        return false;
    }
    lock(); s_boot_style = style; unlock();
    ESP_LOGI(TAG, "boot style set to %u", (unsigned)style);
    notify();
    return true;
}

// ---------- OLED 自动熄屏时间（独立 NVS 键 "osleep"，0=常亮，5..3600 秒）----------
#define NVS_KEY_OLED_SLEEP "osleep"

uint16_t app_state_get_oled_sleep_sec(void)
{
    uint16_t r;
    lock(); r = s_oled_sleep_sec; unlock();
    return r;
}

bool app_state_set_oled_sleep_sec(uint16_t sec)
{
    if (sec != 0 && (sec < APP_OLED_SLEEP_MIN_SEC || sec > APP_OLED_SLEEP_MAX_SEC)) {
        return false;
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "oled sleep nvs_open failed");
        return false;
    }
    bool ok = (nvs_set_blob(h, NVS_KEY_OLED_SLEEP, &sec, sizeof(sec)) == ESP_OK);
    if (ok) ok = (nvs_commit(h) == ESP_OK);
    nvs_close(h);
    if (!ok) {
        ESP_LOGW(TAG, "oled sleep save failed");
        return false;
    }
    lock(); s_oled_sleep_sec = sec; unlock();
    ESP_LOGI(TAG, "oled sleep set to %u s", (unsigned)sec);
    notify();
    return true;
}

// ---------- 快捷场景预设（独立 NVS 键 "presets"）----------
#define NVS_KEY_PRESETS "presets"

static const app_preset_t DEFAULT_PRESETS[] = {
    { "夜灯", 5,  0  },
    { "暖光", 80, 15 },
    { "阅读", 55, 70 },
    { "白光", 15, 85 },
};
#define DEFAULT_PRESET_COUNT ((int)(sizeof(DEFAULT_PRESETS) / sizeof(DEFAULT_PRESETS[0])))

// NVS 紧凑存储结构：1 字节数量 + N * app_preset_t
typedef struct {
    uint8_t      count;
    app_preset_t items[APP_PRESET_MAX];
} preset_blob_t;

int app_state_get_presets(app_preset_t *out, int max_count)
{
    if (!out || max_count <= 0) return 0;

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        preset_blob_t blob;
        size_t len = sizeof(blob);
        if (nvs_get_blob(h, NVS_KEY_PRESETS, &blob, &len) == ESP_OK &&
            len == sizeof(blob) && blob.count <= APP_PRESET_MAX) {
            nvs_close(h);
            int n = blob.count < max_count ? blob.count : max_count;
            for (int i = 0; i < n; i++) {
                out[i] = blob.items[i];
                out[i].name[APP_PRESET_NAME_MAX - 1] = '\0';
                if (out[i].y > 100) out[i].y = 100;
                if (out[i].w > 100) out[i].w = 100;
            }
            return n;
        }
        nvs_close(h);
    }

    int n = DEFAULT_PRESET_COUNT < max_count ? DEFAULT_PRESET_COUNT : max_count;
    for (int i = 0; i < n; i++) out[i] = DEFAULT_PRESETS[i];
    return n;
}

bool app_state_set_presets(const app_preset_t *items, int count)
{
    if (count < 0 || count > APP_PRESET_MAX) return false;
    if (count > 0 && !items) return false;

    preset_blob_t blob;
    memset(&blob, 0, sizeof(blob));
    blob.count = (uint8_t)count;
    for (int i = 0; i < count; i++) {
        if (!items[i].name[0]) return false;
        if (items[i].y > 100 || items[i].w > 100) return false;
        strncpy(blob.items[i].name, items[i].name, APP_PRESET_NAME_MAX - 1);
        blob.items[i].name[APP_PRESET_NAME_MAX - 1] = '\0';
        blob.items[i].y = items[i].y;
        blob.items[i].w = items[i].w;
    }

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "presets nvs_open failed");
        return false;
    }
    bool ok = (nvs_set_blob(h, NVS_KEY_PRESETS, &blob, sizeof(blob)) == ESP_OK);
    if (ok) ok = (nvs_commit(h) == ESP_OK);
    nvs_close(h);
    if (ok) ESP_LOGI(TAG, "presets saved (%d)", count);
    else    ESP_LOGW(TAG, "presets save failed");
    return ok;
}

// ---------- 已绑定无线遥控器 ID 列表（独立 NVS 键 "rem_ids"，兼容旧单设备键 "rem_id"）----------
#define NVS_KEY_REMOTE_ID  "rem_id"
#define NVS_KEY_REMOTE_IDS "rem_ids"

int app_state_get_remote_ids(uint32_t *out, int max_count)
{
    if (!out || max_count <= 0) return 0;
    uint32_t buf[APP_REMOTE_MAX] = {0};
    int n = 0;

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(buf);
        esp_err_t e = nvs_get_blob(h, NVS_KEY_REMOTE_IDS, buf, &len);
        if (e == ESP_OK && len > 0 && (len % sizeof(uint32_t)) == 0) {
            int raw = (int)(len / sizeof(uint32_t));
            if (raw > APP_REMOTE_MAX) raw = APP_REMOTE_MAX;
            for (int i = 0; i < raw && n < max_count; i++) {
                if (buf[i] == 0) continue;
                bool dup = false;
                for (int j = 0; j < n; j++) {
                    if (out[j] == buf[i]) { dup = true; break; }
                }
                if (!dup) out[n++] = buf[i];
            }
        } else {
            // 兼容旧固件单设备键 "rem_id"
            uint32_t legacy = 0;
            size_t llen = sizeof(legacy);
            if (nvs_get_blob(h, NVS_KEY_REMOTE_ID, &legacy, &llen) == ESP_OK
                && llen == sizeof(legacy) && legacy != 0) {
                out[n++] = legacy;
            }
        }
        nvs_close(h);
    }
    return n;
}

bool app_state_set_remote_ids(const uint32_t *ids, int count)
{
    if (count < 0 || count > APP_REMOTE_MAX) return false;
    uint32_t clean[APP_REMOTE_MAX] = {0};
    int n = 0;
    for (int i = 0; i < count; i++) {
        uint32_t id = ids ? ids[i] : 0;
        if (id == 0) return false;
        bool dup = false;
        for (int j = 0; j < n; j++) {
            if (clean[j] == id) { dup = true; break; }
        }
        if (!dup) clean[n++] = id;
    }

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "remote_ids nvs_open failed");
        return false;
    }
    esp_err_t e;
    if (n == 0) {
        e = nvs_erase_key(h, NVS_KEY_REMOTE_IDS);
        if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
    } else {
        e = nvs_set_blob(h, NVS_KEY_REMOTE_IDS, clean, (size_t)n * sizeof(uint32_t));
    }
    // 清理旧单设备键，避免回退读取到过期值
    esp_err_t e2 = nvs_erase_key(h, NVS_KEY_REMOTE_ID);
    if (e2 == ESP_ERR_NVS_NOT_FOUND) e2 = ESP_OK;

    bool ok = (e == ESP_OK && e2 == ESP_OK);
    if (ok) ok = (nvs_commit(h) == ESP_OK);
    nvs_close(h);
    if (ok) ESP_LOGI(TAG, "remote_ids saved (%d)", n);
    else    ESP_LOGW(TAG, "remote_ids save failed");
    return ok;
}

uint32_t app_state_get_remote_id(void)
{
    uint32_t id = 0;
    return app_state_get_remote_ids(&id, 1) > 0 ? id : 0;
}

bool app_state_set_remote_id(uint32_t dev_id)
{
    if (dev_id == 0) return app_state_set_remote_ids(NULL, 0);
    return app_state_set_remote_ids(&dev_id, 1);
}

// ---------- 无线遥控动作映射配置（独立 NVS 键 "rem_cfg"）----------
#define NVS_KEY_REMOTE_CFG "rem_cfg"

static const app_remote_cfg_t REMOTE_CFG_DEFAULT = {
    .flip_power   = 1,
    .flat_rot     = APP_REM_ROT_SELECTED,
    .tilt_rot     = APP_REM_ROT_WARM_SHIFT,
    .edge_flick   = APP_REM_BTN_SWITCH_CH,
    .btn_click    = APP_REM_BTN_TOGGLE_BOTH,
    .edge_preset  = 0,
    .btn_dblclick = APP_REM_BTN_NEXT_PRESET,
};

static bool remote_cfg_valid(const app_remote_cfg_t *c)
{
    if (!c) return false;
    if (c->flip_power > 1 || c->edge_preset > 1) return false;
    if (c->flat_rot >= APP_REM_ROT_COUNT || c->tilt_rot >= APP_REM_ROT_COUNT) return false;
    if (c->edge_flick >= APP_REM_BTN_COUNT || c->btn_click >= APP_REM_BTN_COUNT) return false;
    if (c->btn_dblclick >= APP_REM_BTN_COUNT) return false;
    return true;
}

void app_state_get_remote_cfg(app_remote_cfg_t *out)
{
    if (!out) return;
    *out = REMOTE_CFG_DEFAULT;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        app_remote_cfg_t tmp = REMOTE_CFG_DEFAULT;
        size_t len = sizeof(tmp);
        esp_err_t e = nvs_get_blob(h, NVS_KEY_REMOTE_CFG, &tmp, &len);
        // 兼容旧版 6 字节结构（缺 btn_dblclick 时保留默认值）
        if (e == ESP_OK && (len == sizeof(tmp) || len == 6u) && remote_cfg_valid(&tmp)) {
            *out = tmp;
        }
        nvs_close(h);
    }
}

bool app_state_set_remote_cfg(const app_remote_cfg_t *cfg)
{
    if (!remote_cfg_valid(cfg)) return false;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "remote_cfg nvs_open failed");
        return false;
    }
    bool ok = (nvs_set_blob(h, NVS_KEY_REMOTE_CFG, cfg, sizeof(*cfg)) == ESP_OK);
    if (ok) ok = (nvs_commit(h) == ESP_OK);
    nvs_close(h);
    if (ok) ESP_LOGI(TAG, "remote_cfg saved (flat=%u tilt=%u flick=%u btn=%u dbl=%u flip=%u edge=%u)",
                     cfg->flat_rot, cfg->tilt_rot, cfg->edge_flick,
                     cfg->btn_click, cfg->btn_dblclick, cfg->flip_power, cfg->edge_preset);
    else    ESP_LOGW(TAG, "remote_cfg save failed");
    return ok;
}

// ---------- 设备名（独立 NVS 键 "devname"，默认 "Lampas"）----------
// 限制来自 OLED：字体只覆盖 ASCII 0x20–0x7E（中文等会被当空格画成空白），
// 屏宽 128px ÷ 6px/字符 = 21 字符。超限或非 ASCII 一律拒绝保存，
// 否则会出现"网页显示一个名字、OLED 显示另一个/空白"。
#define NVS_KEY_DEVNAME "devname"
#define DEV_NAME_DEFAULT "Lampas"
#define DEV_NAME_MAX_LEN 21

bool app_state_device_name_valid(const char *name)
{
    if (!name || !name[0]) return false;          // 空串表示"恢复默认"，由调用方单独处理
    size_t n = strlen(name);
    if (n > DEV_NAME_MAX_LEN) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c > 0x7E) return false;   // 字体只支持可打印 ASCII
    }
    return true;
}

void app_state_get_device_name(char *buf, int len)
{
    if (!buf || len <= 0) return;
    strncpy(buf, DEV_NAME_DEFAULT, len - 1);
    buf[len - 1] = 0;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t l = len;
        if (nvs_get_str(h, NVS_KEY_DEVNAME, buf, &l) != ESP_OK) {
            strncpy(buf, DEV_NAME_DEFAULT, len - 1);
            buf[len - 1] = 0;
        }
        nvs_close(h);
    }
}

bool app_state_set_device_name(const char *name)
{
    // 非空名字先校验：过长或含非 ASCII 直接拒绝（返回 false，接口回 400）
    if (name && name[0] && !app_state_device_name_valid(name)) {
        ESP_LOGW(TAG, "device name rejected (max %d printable ASCII chars)", DEV_NAME_MAX_LEN);
        return false;
    }
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t e;
    if (name && name[0]) e = nvs_set_str(h, NVS_KEY_DEVNAME, name);
    else e = nvs_erase_key(h, NVS_KEY_DEVNAME);   // 空 → 恢复默认
    if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
    bool ok = (e == ESP_OK);
    if (ok) ok = (nvs_commit(h) == ESP_OK);
    nvs_close(h);
    if (ok) ESP_LOGI(TAG, "device name set: %s", (name && name[0]) ? name : DEV_NAME_DEFAULT);
    return ok;
}
