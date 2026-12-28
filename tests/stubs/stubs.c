// tests/stubs/stubs.c — 桩实现：内存 NVS + 假时钟 + 软件定时器
#include "nvs.h"
#include "esp_timer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---------- 内存 NVS ----------
#define MAX_ENTRIES 24
#define MAX_HANDLES 8
#define MAX_NS      16
#define MAX_KEY     16
#define MAX_VAL     512

typedef enum { VAL_U8 = 1, VAL_STR, VAL_BLOB } val_type_t;

typedef struct {
    int        used;
    char       ns[MAX_NS];
    char       key[MAX_KEY];
    val_type_t type;
    size_t     len;
    union {
        uint8_t u8;
        char    str[MAX_VAL];
        uint8_t blob[MAX_VAL];
    } v;
} entry_t;

typedef struct {
    int             used;
    char            ns[MAX_NS];
    nvs_open_mode_t mode;
} handle_t;

static entry_t  s_entries[MAX_ENTRIES];
static handle_t s_handles[MAX_HANDLES];

// 失败注入与写盘计数（供测试验证 5 秒合并与退避重试）
static int s_fail_next = 0;
static int s_blob_write_count = 0;
static int s_blob_attempt_count = 0;

void nvs_stub_reset(void)
{
    memset(s_entries, 0, sizeof(s_entries));
    memset(s_handles, 0, sizeof(s_handles));
    s_fail_next = 0;
    s_blob_write_count = 0;
    s_blob_attempt_count = 0;
}

void nvs_stub_fail_next(int count) { s_fail_next = count; }
int  nvs_stub_blob_write_count(void) { return s_blob_write_count; }
void nvs_stub_reset_counters(void) { s_blob_write_count = 0; }
int  nvs_stub_blob_attempt_count(void) { return s_blob_attempt_count; }

// 失败注入检查：消耗一次注入则返回 true
static int take_fail(void)
{
    if (s_fail_next > 0) { s_fail_next--; return 1; }
    return 0;
}

static handle_t *get_handle(nvs_handle_t h)
{
    if (h == 0 || h > MAX_HANDLES) return NULL;
    handle_t *hd = &s_handles[h - 1];
    return hd->used ? hd : NULL;
}

esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out)
{
    if (!ns || !ns[0] || strlen(ns) >= MAX_NS || !out) return ESP_FAIL;
    for (int i = 0; i < MAX_HANDLES; i++) {
        if (!s_handles[i].used) {
            s_handles[i].used = 1;
            strncpy(s_handles[i].ns, ns, MAX_NS - 1);
            s_handles[i].ns[MAX_NS - 1] = '\0';
            s_handles[i].mode = mode;
            *out = (nvs_handle_t)(i + 1);
            return ESP_OK;
        }
    }
    return ESP_FAIL;
}

void nvs_close(nvs_handle_t h)
{
    handle_t *hd = get_handle(h);
    if (hd) hd->used = 0;
}

static entry_t *find(const char *ns, const char *key)
{
    for (int i = 0; i < MAX_ENTRIES; i++) {
        if (s_entries[i].used &&
            strcmp(s_entries[i].ns, ns) == 0 &&
            strcmp(s_entries[i].key, key) == 0) {
            return &s_entries[i];
        }
    }
    return NULL;
}

static entry_t *find_or_new(const char *ns, const char *key)
{
    entry_t *e = find(ns, key);
    if (e) return e;
    for (int i = 0; i < MAX_ENTRIES; i++) {
        if (!s_entries[i].used) {
            s_entries[i].used = 1;
            strncpy(s_entries[i].ns, ns, MAX_NS - 1);
            s_entries[i].ns[MAX_NS - 1] = '\0';
            strncpy(s_entries[i].key, key, MAX_KEY - 1);
            s_entries[i].key[MAX_KEY - 1] = '\0';
            return &s_entries[i];
        }
    }
    return NULL;
}

static esp_err_t check_key(const char *key)
{
    if (!key || !key[0]) return ESP_FAIL;
    if (strlen(key) >= MAX_KEY) return ESP_ERR_NVS_KEY_TOO_LONG;
    return ESP_OK;
}

esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *out)
{
    handle_t *hd = get_handle(h);
    if (!hd || check_key(key) != ESP_OK || !out) return ESP_FAIL;
    entry_t *e = find(hd->ns, key);
    if (!e || e->type != VAL_U8) return ESP_ERR_NVS_NOT_FOUND;
    *out = e->v.u8;
    return ESP_OK;
}

esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v)
{
    handle_t *hd = get_handle(h);
    if (!hd) return ESP_FAIL;
    if (hd->mode == NVS_READONLY) return ESP_ERR_NVS_READ_ONLY;
    esp_err_t ke = check_key(key);
    if (ke != ESP_OK) return ke;
    entry_t *e = find_or_new(hd->ns, key);
    if (!e) return ESP_FAIL;
    e->type = VAL_U8; e->len = 1; e->v.u8 = v;
    return ESP_OK;
}

esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len)
{
    handle_t *hd = get_handle(h);
    if (!hd || check_key(key) != ESP_OK || !len) return ESP_FAIL;
    entry_t *e = find(hd->ns, key);
    if (!e || e->type != VAL_STR) return ESP_ERR_NVS_NOT_FOUND;
    size_t need = strlen(e->v.str) + 1;
    if (!out) { *len = need; return ESP_OK; }
    if (*len < need) return ESP_FAIL;
    memcpy(out, e->v.str, need);
    *len = need;
    return ESP_OK;
}

esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *v)
{
    handle_t *hd = get_handle(h);
    if (!hd || !v) return ESP_FAIL;
    if (hd->mode == NVS_READONLY) return ESP_ERR_NVS_READ_ONLY;
    esp_err_t ke = check_key(key);
    if (ke != ESP_OK) return ke;
    entry_t *e = find_or_new(hd->ns, key);
    if (!e) return ESP_FAIL;
    e->type = VAL_STR;
    strncpy(e->v.str, v, MAX_VAL - 1);
    e->v.str[MAX_VAL - 1] = 0;
    e->len = strlen(e->v.str) + 1;
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    handle_t *hd = get_handle(h);
    if (!hd || check_key(key) != ESP_OK || !len) return ESP_FAIL;
    entry_t *e = find(hd->ns, key);
    if (!e || e->type != VAL_BLOB) return ESP_ERR_NVS_NOT_FOUND;
    if (!out) { *len = e->len; return ESP_OK; }
    if (*len < e->len) return ESP_FAIL;
    memcpy(out, e->v.blob, e->len);
    *len = e->len;
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *v, size_t len)
{
    handle_t *hd = get_handle(h);
    if (!hd) return ESP_FAIL;
    if (hd->mode == NVS_READONLY) return ESP_ERR_NVS_READ_ONLY;
    esp_err_t ke = check_key(key);
    if (ke != ESP_OK) return ke;
    s_blob_attempt_count++;
    if (take_fail()) return ESP_FAIL;
    entry_t *e = find_or_new(hd->ns, key);
    if (!e || len > MAX_VAL) return ESP_FAIL;
    e->type = VAL_BLOB;
    memcpy(e->v.blob, v, len);
    e->len = len;
    s_blob_write_count++;
    return ESP_OK;
}

esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    handle_t *hd = get_handle(h);
    if (!hd) return ESP_FAIL;
    if (hd->mode == NVS_READONLY) return ESP_ERR_NVS_READ_ONLY;
    esp_err_t ke = check_key(key);
    if (ke != ESP_OK) return ke;
    entry_t *e = find(hd->ns, key);
    if (!e) return ESP_ERR_NVS_NOT_FOUND;
    e->used = 0;
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t h)
{
    handle_t *hd = get_handle(h);
    if (!hd) return ESP_FAIL;
    if (hd->mode == NVS_READONLY) return ESP_ERR_NVS_READ_ONLY;
    return take_fail() ? ESP_FAIL : ESP_OK;
}

// ---------- 假时钟 + 软件定时器 ----------
#define MAX_TIMERS 16

struct esp_timer {
    int used;
    esp_timer_cb_t cb;
    void *arg;
    int64_t deadline;     // <0 表示未启动
    uint64_t period;      // 0 表示单次
};

static struct esp_timer s_timers[MAX_TIMERS];
static int64_t s_now_us = 0;
static void (*s_pump)(void);

int64_t esp_timer_get_time(void) { return s_now_us; }

void stub_timer_set_pump(void (*pump)(void)) { s_pump = pump; }

void stub_time_reset(void)
{
    s_now_us = 0;
    for (int i = 0; i < MAX_TIMERS; i++) s_timers[i].deadline = -1;
}

static struct esp_timer *pick_next(void)
{
    struct esp_timer *best = NULL;
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (!s_timers[i].used || s_timers[i].deadline < 0) continue;
        if (!best || s_timers[i].deadline < best->deadline) best = &s_timers[i];
    }
    return best;
}

// 先重排下一次到期再执行回调：回调里 stop/start 同一个 handle 不会被这里覆盖
static void fire_timer(struct esp_timer *t)
{
    esp_timer_cb_t cb = t->cb;
    void *arg = t->arg;
    if (t->period) t->deadline = s_now_us + (int64_t)t->period;
    else t->deadline = -1;
    if (cb) cb(arg);
    if (s_pump) s_pump();   // 回调返回后先派发积压事件
}

void stub_time_advance_us(int64_t us)
{
    int64_t target = s_now_us + us;
    for (int guard = 0; guard < 100000; guard++) {
        struct esp_timer *t = pick_next();
        if (!t || t->deadline > target) break;
        if (t->deadline > s_now_us) s_now_us = t->deadline;
        fire_timer(t);
    }
    if (target > s_now_us) s_now_us = target;
}

int stub_timer_run_next(void)
{
    struct esp_timer *t = pick_next();
    if (!t) return 0;
    if (t->deadline > s_now_us) s_now_us = t->deadline;
    fire_timer(t);
    return 1;
}

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out)
{
    if (!args || !out) return ESP_FAIL;
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (s_timers[i].used) continue;
        memset(&s_timers[i], 0, sizeof(s_timers[i]));
        s_timers[i].used = 1;
        s_timers[i].cb = args->callback;
        s_timers[i].arg = args->arg;
        s_timers[i].deadline = -1;
        *out = &s_timers[i];
        return ESP_OK;
    }
    return ESP_FAIL;
}

esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t timeout_us)
{
    if (!t) return ESP_FAIL;
    t->period = 0;
    t->deadline = s_now_us + (int64_t)timeout_us;
    return ESP_OK;
}

esp_err_t esp_timer_start_periodic(esp_timer_handle_t t, uint64_t period_us)
{
    if (!t || period_us == 0) return ESP_FAIL;
    t->period = period_us;
    t->deadline = s_now_us + (int64_t)period_us;
    return ESP_OK;
}

esp_err_t esp_timer_stop(esp_timer_handle_t t)
{
    if (!t) return ESP_FAIL;
    t->deadline = -1;
    return t->used ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_timer_delete(esp_timer_handle_t t)
{
    if (!t) return ESP_FAIL;
    t->used = 0;
    t->deadline = -1;
    return ESP_OK;
}

// ---------- 错误码辅助 ----------
const char *esp_err_to_name(esp_err_t err)
{
    switch (err) {
    case ESP_OK: return "ESP_OK";
    case ESP_FAIL: return "ESP_FAIL";
    case ESP_ERR_NVS_NOT_FOUND: return "ESP_ERR_NVS_NOT_FOUND";
    case ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED: return "ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED";
    default: return "ESP_ERR_UNKNOWN";
    }
}

void stub_esp_error_check_failed(esp_err_t err, const char *file, int line)
{
    fprintf(stderr, "ESP_ERROR_CHECK failed: %s (%d) at %s:%d\n",
            esp_err_to_name(err), err, file, line);
    abort();
}
