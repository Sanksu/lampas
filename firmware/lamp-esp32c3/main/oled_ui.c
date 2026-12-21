// oled_ui.c — OLED UI 状态机、128x32 紧凑顶栏+舒展双路版式与完整动效引擎
#include "oled_ui.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

// ---------- 时间常量（秒） ----------
#define BOOT_RISE_END         0.50f   // 风格0：字形逐字滑入结束
#define BOOT_HOLD_END         0.95f   // 风格0/1：光束微扫停留结束
#define BOOT_HANDOFF_END      1.45f   // 风格0/1：上滑退场 + 主界面滑入完成（0.50s 柔顺交接）
#define BOOT_DECODE_FLIP_END  0.84f   // 风格2：等速逐字翻牌完成（140ms/字，23ms/步，紧凑利落）
#define BOOT_DECODE_HOLD_END  1.14f   // 风格2：底部 6px 光束扫过完成（0.30s）
#define BOOT_DECODE_END       1.46f   // 风格2：上滑退场完成（0.32s，总时长 < 1.5s）
#define BOOT_CHAR_GAP         0.045f  // 逐字错峰间隔
#define BOOT_CHAR_DUR         0.30f   // 单字滑入时长

#define HOME_INTRO_DUR      0.35f   // 滑条首次入场时长
#define PAGE_TRANS_DUR      0.28f   // 主页 <-> 配网页切换时长
#define SLEEP_CURTAIN_DUR   0.26f   // 休眠柔光淡出 + 轻收幕时长（16px 行程约 62 步/秒，逐帧丝滑无台阶）
#define WAKE_CURTAIN_DUR    0.30f   // 唤醒柔光淡入 + 轻展幕时长（16px 行程约 53 步/秒，顺滑利落）
#define MASTER_PULSE_DUR    0.38f   // 总开关切换时分隔线光波扫过时长
#define MASTER_STAGGER_SEC  0.065f  // 开灯时第 2 路滑条错峰启动延迟
#define DIGIT_ROLL_DUR      0.16f   // 单字垂直滚动跳变时长（利落跟手）
#define DIGIT_ROLL_PX       9       // 单字滚动行程（与 9px 行槽一致）

// 跑马灯节奏
#define MARQUEE_PAUSE_START 1.40f
#define MARQUEE_PAUSE_END   1.00f
#define MARQUEE_SPEED_PX    20.0f   // 每秒滚动像素

// ---------- 128x32 几何版式 ----------
// 左右严格贴边 0..127，模块间距统一 4~5px：
// y 0..6   顶栏：设备名(0..89) | 4px | 拨动开关(94..106) | 4px | 蓝牙(111..116) | 4px | 网络(121..127)
// y 8      分隔线（0..127，开灯实线 / 关灯虚线）
// y 11..19 第 1 路：选中胶囊(0..12) | 4px | 百分比(17..39) | 5px | 滑条(45..127, 宽 83 奇数防虚线重叠)
// y 22..30 第 2 路：同上
#define HEADER_H            9
#define ROW_PILL_Y0         11
#define ROW_PITCH           11
#define ROW_PILL_X          0
#define ROW_PILL_W          13      // 单字 Y/W：4px 左边距 + 5px 字形 + 4px 右边距
#define ROW_PILL_H          9
#define ROW_PILL_R          2
#define AP_PILL_W           17      // 配网页双字 AP 徽标宽度

#define PCT_X               17
#define BAR_X               45
#define BAR_W               83
#define BAR_H               7
#define BAR_R               3
#define BAR_MIN_W           14

#define ICON_X              121
#define ICON_Y              0
#define BLE_X               112     // 5x7 蓝牙符文（112..116），左右与开关/Wi-Fi 各留 4px
#define BLE_Y               0
#define SW_X                104     // 未绑定无线旋钮时开关位置（104..116）
#define SW_X_BLE            95      // 绑定/配对无线旋钮时左移让出蓝牙位（95..107）
#define SW_Y                0
#define SW_W                13
#define SW_H                7
#define SW_R                3

// ---------- 图标位图（行优先，MSB 在左） ----------
static const uint8_t ICON_WIFI_DOT[7] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00
};
static const uint8_t ICON_WIFI_W1[7] = {
    0x00, 0x00, 0x38, 0x44, 0x00, 0x10, 0x00
};
static const uint8_t ICON_WIFI_W2[7] = {
    0x7C, 0x82, 0x38, 0x44, 0x00, 0x10, 0x00
};
// 离线本地旋钮图标（7x7 圆环 + 指针）
static const uint8_t ICON_OFFLINE[7] = {
    0x38, 0x44, 0x92, 0x92, 0x82, 0x44, 0x38
};
// 蓝牙符文图标（5x7，高辨识度经典造型）
static const uint8_t ICON_BLE[7] = {
    0x20,   // ..#..
    0x30,   // ..##.
    0xA8,   // #.#.#
    0x70,   // .###.
    0xA8,   // #.#.#
    0x30,   // ..##.
    0x20,   // ..#..
};

static int clamp_int(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int round_i(float v)
{
    return (v >= 0.f) ? (int)(v + 0.5f) : (int)(v - 0.5f);
}

static void format_pct3(uint8_t pct, char out[3])
{
    if (pct > 100) pct = 100;
    out[0] = (pct >= 100) ? '1' : ' ';
    out[1] = (pct >= 10)  ? (char)('0' + (pct / 10) % 10) : ' ';
    out[2] = (char)('0' + (pct % 10));
}

static void snap_digits(oled_ui_t *ui, const oled_ui_model_t *m)
{
    for (int i = 0; i < LAMP_COUNT; i++) {
        char d[3];
        format_pct3(m->lamp[i].pct, d);
        ui->digit_pct[i] = m->lamp[i].pct;
        for (int k = 0; k < 3; k++) {
            ui->digits[i][k].old_ch = d[k];
            ui->digits[i][k].new_ch = d[k];
            ui->digits[i][k].dir    = 1;
            ui->digits[i][k].t      = 1.f;
        }
    }
}

static void spring_drive(anim_spring_t *s, float target, float dt_sec)
{
    bool was_rest = anim_spring_rest(s);
    anim_spring_set(s, target);
    // 刚从静止态唤醒的首帧钳制到 12ms，避免空闲 100ms 轮询的大 dt 令弹簧首帧直接瞬移到位
    float step_dt = (was_rest && !anim_spring_rest(s) && dt_sec > 0.012f) ? 0.012f : dt_sec;
    anim_spring_update(s, step_dt);
}

static void update_digits(oled_ui_t *ui, const oled_ui_model_t *m, float dt_sec)
{
    for (int i = 0; i < LAMP_COUNT; i++) {
        uint8_t cur = m->lamp[i].pct;
        bool just_changed[3] = { false, false, false };
        if (cur != ui->digit_pct[i]) {
            char next[3];
            format_pct3(cur, next);
            int8_t dir = (cur > ui->digit_pct[i]) ? 1 : -1;
            ui->digit_pct[i] = cur;
            for (int k = 0; k < 3; k++) {
                if (next[k] != ui->digits[i][k].new_ch) {
                    ui->digits[i][k].old_ch = ui->digits[i][k].new_ch;
                    ui->digits[i][k].new_ch = next[k];
                    ui->digits[i][k].dir    = dir;
                    ui->digits[i][k].t      = 0.f;
                    just_changed[k]         = true;
                }
            }
        }
        for (int k = 0; k < 3; k++) {
            if (ui->digits[i][k].t < 1.f) {
                float step_dt = (just_changed[k] && dt_sec > 0.012f) ? 0.012f : dt_sec;
                ui->digits[i][k].t += step_dt / DIGIT_ROLL_DUR;
                if (ui->digits[i][k].t >= 1.f) {
                    ui->digits[i][k].t = 1.f;
                    ui->digits[i][k].old_ch = ui->digits[i][k].new_ch;
                }
            }
        }
    }
}

static float lamp_target_pct(const oled_ui_model_t *m, int i)
{
    bool lit = m->master && m->lamp[i].on && m->lamp[i].pct > 0;
    return lit ? (float)m->lamp[i].pct : 0.f;
}

static float target_base_contrast(const oled_ui_model_t *m)
{
    // OTA 升级期间保持高亮清晰显示进度；空闲预变暗；否则开灯/配网高亮，关灯柔暗
    if (m->ota_active) return (float)OLED_UI_CONTRAST_ON;
    if (m->idle_dim) return (float)OLED_UI_CONTRAST_DIM;
    return (m->master || m->config_page) ? (float)OLED_UI_CONTRAST_ON
                                         : (float)OLED_UI_CONTRAST_OFF;
}

static int row_pill_y(int idx)
{
    idx = clamp_int(idx, 0, LAMP_COUNT - 1);
    return ROW_PILL_Y0 + idx * ROW_PITCH;
}

static bool ble_icon_visible(const oled_ui_model_t *m)
{
    return m->ble_bound || m->ble_pairing;
}

static int master_sw_x(const oled_ui_model_t *m)
{
    return ble_icon_visible(m) ? SW_X_BLE : SW_X;
}

static int header_name_max_w(const oled_ui_model_t *m)
{
    if (!m->config_page) return master_sw_x(m) - 4;
    return ble_icon_visible(m) ? (BLE_X - 4) : (ICON_X - 4);
}

// 计算长文本跑马灯的水平偏移量（像素，>=0）
static int marquee_offset(const char *text, int max_w, float t)
{
    int tw = oled_fb_str_width(text, 1);
    int overflow = tw - max_w;
    if (overflow <= 0) return 0;

    float scroll_dur = (float)overflow / MARQUEE_SPEED_PX;
    float cycle = MARQUEE_PAUSE_START + scroll_dur + MARQUEE_PAUSE_END;
    if (cycle <= 0.f) return 0;

    float p = fmodf(t, cycle);
    if (p < 0.f) p += cycle;
    if (p <= MARQUEE_PAUSE_START) return 0;
    if (p >= MARQUEE_PAUSE_START + scroll_dur) return overflow;
    return round_i((p - MARQUEE_PAUSE_START) * MARQUEE_SPEED_PX);
}

static bool text_needs_marquee(const char *text, int max_w)
{
    return oled_fb_str_width(text, 1) > max_w;
}

static float boot_hold_end(uint8_t style)
{
    return (style == OLED_BOOT_DECODE) ? BOOT_DECODE_HOLD_END : BOOT_HOLD_END;
}

static float boot_handoff_end(uint8_t style)
{
    return (style == OLED_BOOT_DECODE) ? BOOT_DECODE_END : BOOT_HANDOFF_END;
}

float oled_ui_boot_duration(void)
{
    return BOOT_HANDOFF_END;
}

void oled_ui_init(oled_ui_t *ui, const oled_ui_model_t *m)
{
    memset(ui, 0, sizeof(*ui));
    ui->phase = OLED_UI_PHASE_BOOT;
    ui->phase_t = 0.f;
    ui->clock_t = 0.f;

    int sel = clamp_int(m->selected, 0, LAMP_COUNT - 1);
    // 选中胶囊弹簧：3.8Hz + 0.74 轻阻尼，11px 行程约 190ms，丝滑且带微弱弹性回弹
    anim_spring_init(&ui->sel_spring, (float)row_pill_y(sel), 3.8f, 0.74f, 1.0f);

    // 亮度滑条弹簧：scale = 0.75px / 1%，阈值自动对齐 1/3 像素
    for (int i = 0; i < LAMP_COUNT; i++) {
        anim_spring_init(&ui->bar_spring[i], lamp_target_pct(m, i), 3.0f, 0.82f, 0.75f);
    }

    // 顶栏拨动开关弹簧：2.8Hz 柔和弹性，行程 6px 清晰可见
    anim_spring_init(&ui->sw_spring, m->master ? 1.f : 0.f, 2.8f, 0.76f, 6.0f);

    // 对比度弹簧：临界阻尼不过冲，开关灯时屏幕亮度柔和过渡
    anim_spring_init(&ui->contrast_spring, (float)OLED_UI_CONTRAST_ON, 2.2f, 1.0f, 0.5f);

    ui->home_intro_p = 1.f;
    ui->page_is_config = m->config_page;
    ui->prev_is_config = m->config_page;
    ui->page_trans_p = 1.f;
    ui->last_master = m->master;
    snap_digits(ui, m);

    strncpy(ui->last_dev_name, m->dev_name, sizeof(ui->last_dev_name) - 1);
    strncpy(ui->last_ap_ssid, m->ap_ssid, sizeof(ui->last_ap_ssid) - 1);
}

void oled_ui_skip_boot(oled_ui_t *ui)
{
    if (ui->phase != OLED_UI_PHASE_BOOT) return;
    ui->phase = OLED_UI_PHASE_ACTIVE;
    ui->phase_t = 0.f;
    ui->home_intro_p = 1.f;
}

void oled_ui_replay_boot(oled_ui_t *ui, const oled_ui_model_t *m)
{
    ui->phase = OLED_UI_PHASE_BOOT;
    ui->phase_t = 0.f;
    ui->home_intro_p = 1.f;
    ui->page_trans_p = 1.f;
    ui->pulse_active = false;
    anim_spring_snap(&ui->contrast_spring, (float)OLED_UI_CONTRAST_ON);
    snap_digits(ui, m);
}

void oled_ui_request_sleep(oled_ui_t *ui)
{
    if (ui->phase == OLED_UI_PHASE_SLEEPING || ui->phase == OLED_UI_PHASE_ASLEEP) return;
    ui->phase = OLED_UI_PHASE_SLEEPING;
    ui->phase_t = 0.f;
}

void oled_ui_wake(oled_ui_t *ui, const oled_ui_model_t *m)
{
    if (ui->phase != OLED_UI_PHASE_SLEEPING && ui->phase != OLED_UI_PHASE_ASLEEP) return;
    ui->phase = OLED_UI_PHASE_WAKING;
    ui->phase_t = 0.f;
    ui->home_intro_p = 1.f;
    ui->page_trans_p = 1.f;
    ui->page_is_config = m->config_page;
    ui->prev_is_config = m->config_page;

    anim_spring_snap(&ui->sel_spring, (float)row_pill_y(m->selected));
    anim_spring_snap(&ui->sw_spring, m->master ? 1.f : 0.f);
    anim_spring_snap(&ui->contrast_spring, target_base_contrast(m));
    ui->last_master = m->master;
    ui->pulse_active = false;
    for (int i = 0; i < LAMP_COUNT; i++) {
        anim_spring_snap(&ui->bar_spring[i], lamp_target_pct(m, i));
        ui->bar_delay[i] = 0.f;
    }
    snap_digits(ui, m);
}

bool oled_ui_ready_to_sleep(const oled_ui_t *ui)
{
    return ui->phase == OLED_UI_PHASE_ASLEEP;
}

uint8_t oled_ui_contrast(const oled_ui_t *ui)
{
    float base = ui->contrast_spring.value;
    if (base < 0.f) base = 0.f;
    if (base > 255.f) base = 255.f;

    float mul = 1.f;
    if (ui->phase == OLED_UI_PHASE_ASLEEP) {
        mul = 0.f;
    } else if (ui->phase == OLED_UI_PHASE_SLEEPING) {
        float p = anim_remap(ui->phase_t, 0.f, SLEEP_CURTAIN_DUR, 0.f, 1.f);
        float e = anim_ease(ANIM_EASE_INOUT, p);
        mul = 1.f - e;
    } else if (ui->phase == OLED_UI_PHASE_WAKING) {
        float p = anim_remap(ui->phase_t, 0.f, WAKE_CURTAIN_DUR, 0.f, 1.f);
        // EASE_INOUT + 平方曲线：前半段柔和微亮展开，后半段自然爬升，清晰可见且无突亮
        float e = anim_ease(ANIM_EASE_INOUT, p);
        mul = e * e;
    }

    int c = round_i(base * mul);
    return (uint8_t)clamp_int(c, 0, 255);
}

void oled_ui_tick(oled_ui_t *ui, const oled_ui_model_t *m, float dt_sec)
{
    if (dt_sec < 0.f) dt_sec = 0.f;
    if (dt_sec > 0.25f) dt_sec = 0.25f;

    ui->clock_t += dt_sec;

    // 文本变动时重置跑马灯，避免新名字从中间开始滚
    if (strncmp(ui->last_dev_name, m->dev_name, sizeof(ui->last_dev_name)) != 0) {
        strncpy(ui->last_dev_name, m->dev_name, sizeof(ui->last_dev_name) - 1);
        ui->last_dev_name[sizeof(ui->last_dev_name) - 1] = '\0';
        ui->name_marquee_t = 0.f;
    } else {
        ui->name_marquee_t += dt_sec;
    }
    if (strncmp(ui->last_ap_ssid, m->ap_ssid, sizeof(ui->last_ap_ssid)) != 0) {
        strncpy(ui->last_ap_ssid, m->ap_ssid, sizeof(ui->last_ap_ssid) - 1);
        ui->last_ap_ssid[sizeof(ui->last_ap_ssid) - 1] = '\0';
        ui->ssid_marquee_t = 0.f;
    } else {
        ui->ssid_marquee_t += dt_sec;
    }

    // 休眠完成态：不再推进任何动画
    if (ui->phase == OLED_UI_PHASE_ASLEEP) return;

    // 启动动画阶段
    if (ui->phase == OLED_UI_PHASE_BOOT) {
        // 钳制单帧步长（24ms）：Wi-Fi/BLE 偶发抢占 CPU 时，保证全屏上滑交接每帧位移 <= 2px，不卡顿跳帧
        float boot_dt = dt_sec > 0.024f ? 0.024f : dt_sec;
        ui->phase_t += boot_dt;
        ui->page_is_config = m->config_page;
        ui->prev_is_config = m->config_page;
        anim_spring_snap(&ui->sel_spring, (float)row_pill_y(m->selected));
        anim_spring_snap(&ui->sw_spring, m->master ? 1.f : 0.f);
        ui->last_master = m->master;
        for (int i = 0; i < LAMP_COUNT; i++) {
            anim_spring_snap(&ui->bar_spring[i], lamp_target_pct(m, i));
            ui->bar_delay[i] = 0.f;
        }
        snap_digits(ui, m);
        // 开机交接后若总开关为关，屏幕亮度平滑过渡到柔暗档
        float hold_end = boot_hold_end(m->boot_style);
        float handoff_end = boot_handoff_end(m->boot_style);
        if (ui->phase_t >= hold_end) {
            anim_spring_set(&ui->contrast_spring, target_base_contrast(m));
            anim_spring_update(&ui->contrast_spring, boot_dt);
        }
        ui->home_intro_p = 1.f;

        if (ui->phase_t >= handoff_end) {
            ui->phase = OLED_UI_PHASE_ACTIVE;
            ui->phase_t = 0.f;
        }
        return;
    }

    // 休眠淡出 + 轻收幕阶段
    if (ui->phase == OLED_UI_PHASE_SLEEPING) {
        ui->phase_t += dt_sec;
        if (ui->phase_t >= SLEEP_CURTAIN_DUR) {
            ui->phase = OLED_UI_PHASE_ASLEEP;
            ui->phase_t = 0.f;
        }
        return;
    }

    // 唤醒淡入 + 轻展幕阶段
    if (ui->phase == OLED_UI_PHASE_WAKING) {
        ui->phase_t += dt_sec;
        if (ui->phase_t >= WAKE_CURTAIN_DUR) {
            ui->phase = OLED_UI_PHASE_ACTIVE;
            ui->phase_t = 0.f;
        }
    }

    // ---- ACTIVE / WAKING 阶段：推进交互动效 ----
    if (m->config_page != ui->page_is_config) {
        ui->prev_is_config = ui->page_is_config;
        ui->page_is_config = m->config_page;
        ui->page_trans_p = 0.f;
    }
    if (ui->page_trans_p < 1.f) {
        ui->page_trans_p += dt_sec / PAGE_TRANS_DUR;
        if (ui->page_trans_p > 1.f) ui->page_trans_p = 1.f;
    }

    if (ui->home_intro_p < 1.f) {
        ui->home_intro_p += dt_sec / HOME_INTRO_DUR;
        if (ui->home_intro_p > 1.f) ui->home_intro_p = 1.f;
    }

    // 总开关翻转边沿：触发分隔线光波脉冲 + 双路错峰波浪感
    if (m->master != ui->last_master) {
        ui->last_master = m->master;
        if (!m->config_page) {
            ui->pulse_active = true;
            ui->pulse_on = m->master;
            ui->pulse_t = 0.f;
            ui->bar_delay[0] = 0.f;
            ui->bar_delay[1] = m->master ? MASTER_STAGGER_SEC : (MASTER_STAGGER_SEC * 0.6f);
        }
    }
    if (ui->pulse_active) {
        ui->pulse_t += dt_sec;
        if (ui->pulse_t >= MASTER_PULSE_DUR) {
            ui->pulse_active = false;
        }
    }

    // 选中胶囊、亮度滑条、顶栏拨动开关、关灯柔暗对比度弹簧（首帧防大 dt 瞬移）
    spring_drive(&ui->sel_spring, (float)row_pill_y(m->selected), dt_sec);
    spring_drive(&ui->sw_spring, m->master ? 1.f : 0.f, dt_sec);
    spring_drive(&ui->contrast_spring, target_base_contrast(m), dt_sec);

    for (int i = 0; i < LAMP_COUNT; i++) {
        if (ui->bar_delay[i] > 0.f) {
            ui->bar_delay[i] -= dt_sec;
            if (ui->bar_delay[i] < 0.f) ui->bar_delay[i] = 0.f;
            anim_spring_update(&ui->bar_spring[i], dt_sec);
        } else {
            spring_drive(&ui->bar_spring[i], lamp_target_pct(m, i), dt_sec);
        }
    }
    update_digits(ui, m, dt_sec);
}

bool oled_ui_is_animating(const oled_ui_t *ui, const oled_ui_model_t *m)
{
    if (ui->phase == OLED_UI_PHASE_ASLEEP) return false;
    // OTA 升级期间降为低频刷新（100ms），避免高频 I2C 抢占 CPU/总线
    if (m->ota_active) return (ui->phase == OLED_UI_PHASE_WAKING);
    if (ui->phase != OLED_UI_PHASE_ACTIVE) return true;
    if (ui->page_trans_p < 1.f) return true;
    if (ui->home_intro_p < 1.f) return true;
    if (ui->pulse_active) return true;
    if (!anim_spring_rest(&ui->sel_spring)) return true;
    if (!anim_spring_rest(&ui->sw_spring)) return true;
    if (!anim_spring_rest(&ui->contrast_spring)) return true;
    for (int i = 0; i < LAMP_COUNT; i++) {
        if (ui->bar_delay[i] > 0.f) return true;
        if (!anim_spring_rest(&ui->bar_spring[i])) return true;
        for (int k = 0; k < 3; k++) {
            if (ui->digits[i][k].t < 1.f) return true;
        }
    }
    if (m->config_page) return true;
    if (text_needs_marquee(m->dev_name, header_name_max_w(m))) return true;
    if (m->ap_enabled && !m->sta_connected) return true;
    if (m->ble_pairing) return true;
    return false;
}

// ---------- 渲染子模块 ----------

static void render_ble_icon(oled_fb_t *fb, const oled_ui_t *ui,
                            const oled_ui_model_t *m, int y_off)
{
    if (!ble_icon_visible(m)) return;
    // 配对中以 ~2.5Hz 闪烁提示；已绑定无线控制器常亮
    if (m->ble_pairing && (((int)(ui->clock_t * 5.0f) & 1) != 0)) return;
    oled_fb_draw_bitmap8(fb, BLE_X, BLE_Y + y_off, 5, 7, ICON_BLE, 1);
}

static void render_net_icon(oled_fb_t *fb, const oled_ui_t *ui,
                            const oled_ui_model_t *m, int y_off)
{
    const uint8_t *bmp = ICON_WIFI_DOT;
    if (m->sta_connected) {
        bmp = ICON_WIFI_W2;
    } else if (m->ap_enabled || m->config_page) {
        int step = (int)(ui->clock_t * 2.6f) % 3;
        if (step == 0)      bmp = ICON_WIFI_DOT;
        else if (step == 1) bmp = ICON_WIFI_W1;
        else                bmp = ICON_WIFI_W2;
    } else if (m->offline_mode) {
        bmp = ICON_OFFLINE;
    } else {
        if (((int)(ui->clock_t * 2.0f) & 1) == 0) bmp = ICON_WIFI_DOT;
        else return;
    }
    oled_fb_draw_bitmap8(fb, ICON_X, ICON_Y + y_off, 7, 7, bmp, 1);
}

// 顶栏 13x7 动态物理拨动开关：随弹簧 p 渐进填充轨道，滑块圆点平滑过渡
static void render_master_switch(oled_fb_t *fb, const oled_ui_t *ui,
                                 const oled_ui_model_t *m, int y_off)
{
    float p = ui->sw_spring.value;
    if (p < 0.f) p = 0.f;
    if (p > 1.f) p = 1.f;

    int sx = master_sw_x(m);
    int sy = SW_Y + y_off;
    // 3x3 滑块圆点：左端 col+2，右端 col+8（行程 6px，左右各留 2px 对称边距）
    int kx = sx + 2 + round_i(p * 6.f);

    if (p >= 0.92f) {
        // 全开态：完整实心亮胶囊 + 右侧暗圆点
        oled_fb_fill_round_rect(fb, sx, sy, SW_W, SW_H, SW_R, 1);
        oled_fb_fill_rect(fb, kx, sy + 2, 3, 3, 0);
    } else if (p <= 0.08f) {
        // 全关态：空心外框 + 左侧亮圆点
        oled_fb_round_rect(fb, sx, sy, SW_W, SW_H, SW_R, 1);
        oled_fb_fill_rect(fb, kx, sy + 2, 3, 3, 1);
    } else {
        // 过渡态：外框 + 从左端随滑块推进的渐进填充 + 反色滑块圆点
        oled_fb_round_rect(fb, sx, sy, SW_W, SW_H, SW_R, 1);
        int fill_w = (kx + 2) - sx;
        if (fill_w > SW_W) fill_w = SW_W;
        if (fill_w > 0) {
            oled_fb_set_clip(fb, sx, sy, fill_w, SW_H);
            oled_fb_fill_round_rect(fb, sx, sy, SW_W, SW_H, SW_R, 1);
            oled_fb_reset_clip(fb);
        }
        oled_fb_fill_rect(fb, kx, sy + 2, 3, 3, (p >= 0.5f) ? 0 : 1);
    }
}

static void render_header(oled_fb_t *fb, const oled_ui_t *ui,
                          const oled_ui_model_t *m, int y_off)
{
    int max_w = header_name_max_w(m);
    int scroll = marquee_offset(m->dev_name, max_w, ui->name_marquee_t);

    oled_fb_set_clip(fb, 0, y_off, max_w, 7);
    oled_fb_draw_str(fb, -scroll, y_off, m->dev_name, 1);
    oled_fb_reset_clip(fb);

    if (!m->config_page) {
        render_master_switch(fb, ui, m, y_off);
    }
    render_ble_icon(fb, ui, m, y_off);
    render_net_icon(fb, ui, m, y_off);

    oled_fb_hline_dotted(fb, 0, y_off + 8, OLED_WIDTH, 0);

    // 顶部分隔线：打开为实线、关闭为虚线；切换瞬间以光波从中心展开 / 向中心收拢过渡
    if (!m->config_page) {
        int half = 0;
        if (ui->pulse_active && y_off == 0) {
            float pp = anim_remap(ui->pulse_t, 0.f, MASTER_PULSE_DUR, 0.f, 1.f);
            float pe = anim_ease(ANIM_EASE_OUT, pp);
            half = round_i(64.f * (ui->pulse_on ? pe : (1.f - pe)));
        } else if (m->master) {
            half = 64;
        }
        if (half > 0) {
            oled_fb_hline(fb, 64 - half, y_off + 8, half * 2, 1);
        }
    }
}

static void render_home_body(oled_fb_t *fb, const oled_ui_t *ui,
                             const oled_ui_model_t *m, int x_off, int y_off)
{
    float ip = anim_ease(ANIM_EASE_OUT, ui->home_intro_p);
    int bw_cur = round_i((float)BAR_W * ip);
    if (bw_cur < BAR_MIN_W) bw_cur = BAR_MIN_W;
    if (bw_cur > BAR_W)     bw_cur = BAR_W;

    for (int i = 0; i < LAMP_COUNT; i++) {
        int py = row_pill_y(i) + y_off;
        int ty = py + 1;

        // 通道标签 Y / W（支持 Web 设置调换位置）
        char ch = ((i == 0) ^ m->lamp_swap) ? 'Y' : 'W';
        oled_fb_draw_char(fb, x_off + ROW_PILL_X + 4, ty, ch, 1);

        // 百分比逐位滚动绘制（仅变化的位上下滚入/滚出，严格裁剪在 9px 行槽内）
        int16_t sx0 = fb->clip_x0, sy0 = fb->clip_y0, sx1 = fb->clip_x1, sy1 = fb->clip_y1;
        int cx0 = (x_off + PCT_X) > sx0 ? (x_off + PCT_X) : sx0;
        int cx1 = (x_off + PCT_X + 18) < sx1 ? (x_off + PCT_X + 18) : sx1;
        int cy0 = py > sy0 ? py : sy0;
        int cy1 = (py + ROW_PILL_H) < sy1 ? (py + ROW_PILL_H) : sy1;
        if (cx1 > cx0 && cy1 > cy0) {
            oled_fb_set_clip(fb, cx0, cy0, cx1 - cx0, cy1 - cy0);
            for (int k = 0; k < 3; k++) {
                int dx = x_off + PCT_X + k * 6;
                float t = ui->digits[i][k].t;
                if (t >= 1.f) {
                    if (ui->digits[i][k].new_ch != ' ') {
                        oled_fb_draw_char(fb, dx, ty, ui->digits[i][k].new_ch, 1);
                    }
                } else {
                    float e = anim_ease(ANIM_EASE_OUT, t);
                    int off = round_i((float)DIGIT_ROLL_PX * e);
                    int dir = (int)ui->digits[i][k].dir;
                    if (ui->digits[i][k].old_ch != ' ') {
                        oled_fb_draw_char(fb, dx, ty - dir * off, ui->digits[i][k].old_ch, 1);
                    }
                    if (ui->digits[i][k].new_ch != ' ') {
                        oled_fb_draw_char(fb, dx, ty + dir * (DIGIT_ROLL_PX - off),
                                          ui->digits[i][k].new_ch, 1);
                    }
                }
            }
        }
        fb->clip_x0 = sx0; fb->clip_y0 = sy0; fb->clip_x1 = sx1; fb->clip_y1 = sy1;
        oled_fb_draw_char(fb, x_off + PCT_X + 18, ty, '%', 1);

        float v = ui->bar_spring[i].value;
        if (v < 0.f) v = 0.f;
        if (v > 100.f) v = 100.f;

        bool active_visual = (m->master && m->lamp[i].on && m->lamp[i].pct > 0) || (v > 0.5f);
        int bx = x_off + BAR_X;
        if (active_visual) {
            oled_fb_round_rect(fb, bx, ty, bw_cur, BAR_H, BAR_R, 1);
            // 内填充紧贴 1px 外框内壁（h=5, r=1，起点 bx+1，最大宽 bw_cur-2），圆弧处零缝隙
            int max_fill = bw_cur - 2;
            if (max_fill > 0) {
                int fill = round_i(v * (float)max_fill / 100.f);
                if (fill > max_fill) fill = max_fill;
                if (fill > 0) {
                    oled_fb_fill_round_rect(fb, bx + 1, ty + 1, fill, BAR_H - 2, 1, 1);
                }
            }
        } else {
            oled_fb_round_rect_dotted(fb, bx, ty, bw_cur, BAR_H, BAR_R);
        }
    }

    if (m->selected >= LAMP_COUNT) {
        // 两路同时选中：同时反色点亮两枚通道胶囊
        for (int i = 0; i < LAMP_COUNT; i++) {
            int py = row_pill_y(i) + y_off;
            oled_fb_invert_round_rect(fb, x_off + ROW_PILL_X, py, ROW_PILL_W, ROW_PILL_H, ROW_PILL_R);
        }
    } else {
        int sel_y = round_i(ui->sel_spring.value) + y_off;
        oled_fb_invert_round_rect(fb, x_off + ROW_PILL_X, sel_y, ROW_PILL_W, ROW_PILL_H, ROW_PILL_R);
    }
}

static void render_config_body(oled_fb_t *fb, const oled_ui_t *ui,
                               const oled_ui_model_t *m, int x_off, int y_off)
{
    int row0_y = ROW_PILL_Y0 + y_off;
    oled_fb_draw_str(fb, x_off + ROW_PILL_X + 3, row0_y + 1, "AP", 1);
    oled_fb_invert_round_rect(fb, x_off + ROW_PILL_X, row0_y, AP_PILL_W, ROW_PILL_H, ROW_PILL_R);

    int dots = ((int)(ui->clock_t * 2.2f) % 4);
    char wait_str[16] = "WAIT WIFI";
    for (int i = 0; i < dots; i++) wait_str[9 + i] = '.';
    wait_str[9 + dots] = '\0';
    oled_fb_draw_str(fb, x_off + 22, row0_y + 1, wait_str, 1);

    int row1_y = ROW_PILL_Y0 + ROW_PITCH + y_off;
    oled_fb_draw_str(fb, x_off, row1_y + 1, "ID:", 1);

    int ssid_x = x_off + 20;
    int ssid_w = OLED_WIDTH - 20;
    int scroll = marquee_offset(m->ap_ssid, ssid_w, ui->ssid_marquee_t);

    int cx0 = ssid_x > fb->clip_x0 ? ssid_x : fb->clip_x0;
    int cx1 = (x_off + OLED_WIDTH) < fb->clip_x1 ? (x_off + OLED_WIDTH) : fb->clip_x1;
    int cy0 = fb->clip_y0;
    int cy1 = fb->clip_y1;
    if (cx1 > cx0) {
        oled_fb_set_clip(fb, cx0, cy0, cx1 - cx0, cy1 - cy0);
        oled_fb_draw_str(fb, ssid_x - scroll, row1_y + 1, m->ap_ssid, 1);
    }
    oled_fb_reset_clip(fb);
}

// 风格 0：极简光束（逐字上浮 + 底部展开光束微扫）
static void render_boot_beam(oled_fb_t *fb, const char *name, int len,
                             int scale, int cx, int cy, int tw, int th,
                             float t, int y_shift)
{
    int step = 6 * scale;
    for (int i = 0; i < len; i++) {
        float t0 = (float)i * BOOT_CHAR_GAP;
        float cp = anim_remap(t, t0, t0 + BOOT_CHAR_DUR, 0.f, 1.f);
        if (cp <= 0.f) continue;
        float ce = anim_ease(ANIM_EASE_OUT, cp);
        int rise = round_i((1.f - ce) * 8.f);
        oled_fb_draw_char_scaled(fb, cx + i * step, cy + rise + y_shift,
                                 name[i], scale, 1);
    }

    float bp = anim_remap(t, 0.15f, BOOT_RISE_END, 0.f, 1.f);
    int max_beam = tw + 16;
    if (max_beam > OLED_WIDTH - 12) max_beam = OLED_WIDTH - 12;
    int beam_w = round_i((float)max_beam * anim_ease(ANIM_EASE_OUT, bp));
    int beam_y = cy + th + 3 + y_shift;
    if (beam_w > 0 && beam_y >= 0 && beam_y < OLED_HEIGHT) {
        int bx0 = (OLED_WIDTH - beam_w) / 2;
        oled_fb_hline(fb, bx0, beam_y, beam_w, 1);
        if (t >= BOOT_RISE_END && t < BOOT_HOLD_END && beam_y + 1 < OLED_HEIGHT) {
            float sp = anim_remap(t, BOOT_RISE_END, BOOT_HOLD_END, 0.f, 1.f);
            int sx = bx0 + round_i((float)(beam_w - 6) * anim_ease(ANIM_EASE_INOUT, sp));
            oled_fb_hline(fb, sx, beam_y + 1, 6, 1);
        }
    }
}

// 风格 1：反色胶囊扫光（实心亮白胶囊左→右扫过，XOR 印出 2x 设备名后优雅退去）
static void render_boot_pill_wipe(oled_fb_t *fb, const char *name,
                                  int scale, int cx, int cy, int tw, int th,
                                  float t, int y_shift)
{
    int pad_x = 6, pad_y = 3;
    int box_x0 = cx - pad_x;
    int box_x1 = cx + tw + pad_x;
    if (box_x0 < 2) box_x0 = 2;
    if (box_x1 > OLED_WIDTH - 2) box_x1 = OLED_WIDTH - 2;
    int box_w = box_x1 - box_x0;
    int box_y = cy - pad_y + y_shift;
    int box_h = th + pad_y * 2;
    if (box_y < 0 && y_shift == 0) { box_h += box_y; box_y = 0; }

    // 0.00..0.34s：白胶囊右边缘扫出，覆盖处文字反色显现
    // 0.34..0.72s：白胶囊左边缘向右退去，留下正显设备名
    float p_in  = anim_ease(ANIM_EASE_OUT,   anim_remap(t, 0.00f, 0.34f, 0.f, 1.f));
    float p_out = anim_ease(ANIM_EASE_INOUT, anim_remap(t, 0.34f, 0.72f, 0.f, 1.f));

    int wipe_r = box_x0 + round_i((float)box_w * p_in);
    int wipe_l = box_x0 + round_i((float)box_w * p_out);

    // 1) 在 [0, wipe_r) 裁剪区内绘制文字（随胶囊前沿逐列露出）
    if (wipe_r > box_x0) {
        oled_fb_set_clip(fb, 0, 0, wipe_r, OLED_HEIGHT);
        oled_fb_draw_str_scaled(fb, cx, cy + y_shift, name, scale, 1);
        oled_fb_reset_clip(fb);
    }

    // 2) 在 [wipe_l, wipe_r) 上叠一层 XOR 反色圆角胶囊
    int pill_w = wipe_r - wipe_l;
    if (pill_w >= 2 && box_h > 0) {
        oled_fb_invert_round_rect(fb, wipe_l, box_y, pill_w, box_h, 4);
    }
}

// 风格 2：机械翻牌 + 极简光束（各字符按 A-Z / a-z / 0-9 顺序翻滚直到目标字母锁定，
// 底部同步展开极简光束并在锁定后扫过 6px 高光）
// 每个字母固定按顺序翻 5 步落到目标（模 26/10 环形），保证所有字母的翻牌时长与单步速度完全一致
#define BOOT_DECODE_STEPS 5

static int decode_char_steps(char target)
{
    if ((target >= 'A' && target <= 'Z') ||
        (target >= 'a' && target <= 'z') ||
        (target >= '0' && target <= '9')) {
        return BOOT_DECODE_STEPS;
    }
    return 0;
}

static char decode_char_at(char target, int step)
{
    if (step >= BOOT_DECODE_STEPS) return target;
    int offset = BOOT_DECODE_STEPS - step;
    if (target >= 'A' && target <= 'Z') {
        int idx = ((int)(target - 'A') - offset + 26) % 26;
        return (char)('A' + idx);
    }
    if (target >= 'a' && target <= 'z') {
        int idx = ((int)(target - 'a') - offset + 26) % 26;
        return (char)('a' + idx);
    }
    if (target >= '0' && target <= '9') {
        int idx = ((int)(target - '0') - offset + 10) % 10;
        return (char)('0' + idx);
    }
    return target;
}

static void render_boot_decode(oled_fb_t *fb, const char *name, int len,
                               int scale, int cx, int cy, int tw, int th,
                               float t, int y_shift)
{
    // 全程整数毫秒运算（避免 RV32IMC 无 FPU 的软浮点除法开销）：
    // 0..840ms：等速逐字从左到右 5 步翻牌锁定 + 底部光束匀速右展；
    // 840..1140ms：6px 高光在线条下方从左向右扫过。
    if (len < 1) return;
    int t_ms = (t <= 0.f) ? 0 : (int)(t * 1000.f);
    int total_flip_ms = (int)(BOOT_DECODE_FLIP_END * 1000.f);
    int hold_end_ms   = (int)(BOOT_DECODE_HOLD_END * 1000.f);

    int slot_ms = total_flip_ms / len;
    if (slot_ms > 220) slot_ms = 220;
    if (slot_ms < 20)  slot_ms = 20;
    int flip_ms = (slot_ms * 82) / 100;   // 槽内前 82% 翻牌，后 18% 锁定停顿
    if (flip_ms < 1) flip_ms = 1;
    int actual_flip_ms = slot_ms * len;

    int step_px = 6 * scale;
    for (int i = 0; i < len; i++) {
        int start_ms = i * slot_ms;
        if (t_ms < start_ms) break;   // 后续字符尚未到达时间槽，直接提前退出循环

        int target_steps = decode_char_steps(name[i]);
        int local_ms = t_ms - start_ms;
        char ch;
        int lock_ms;
        if (target_steps == 0) {
            ch = name[i];
            lock_ms = start_ms;
        } else if (local_ms >= flip_ms) {
            ch = name[i];
            lock_ms = start_ms + flip_ms;
        } else {
            int step = (local_ms * target_steps) / flip_ms;
            ch = decode_char_at(name[i], step);
            lock_ms = start_ms + flip_ms;
        }

        int x = cx + i * step_px;
        oled_fb_draw_char_scaled(fb, x, cy + y_shift, ch, scale, 1);

        // 字母刚锁定瞬间（40ms 内）在下方闪一道 1px 刻度确认
        if (t_ms >= lock_ms && t_ms < lock_ms + 40) {
            int uy = cy + th + 1 + y_shift;
            if (uy >= 0 && uy < OLED_HEIGHT) {
                oled_fb_hline(fb, x, uy, 5 * scale, 1);
            }
        }
    }

    // 底部极简光束：从左端 bx0 匀速向右展开至满宽，全部锁定后 6px 高光自左向右扫过
    int max_beam = tw + 16;
    if (max_beam > OLED_WIDTH - 12) max_beam = OLED_WIDTH - 12;
    int bx0 = (OLED_WIDTH - max_beam) / 2;
    int beam_w = (t_ms >= actual_flip_ms)
                 ? max_beam
                 : (t_ms * max_beam + actual_flip_ms / 2) / actual_flip_ms;
    int beam_y = cy + th + 3 + y_shift;
    if (beam_w > 0 && beam_y >= 0 && beam_y < OLED_HEIGHT) {
        oled_fb_hline(fb, bx0, beam_y, beam_w, 1);
        if (t_ms >= actual_flip_ms && t_ms < hold_end_ms && beam_y + 1 < OLED_HEIGHT) {
            int span_ms = hold_end_ms - actual_flip_ms;
            if (span_ms > 0) {
                float sp = (float)(t_ms - actual_flip_ms) / (float)span_ms;
                int sx = bx0 + round_i((float)(max_beam - 6) * anim_ease(ANIM_EASE_INOUT, sp));
                oled_fb_hline(fb, sx, beam_y + 1, 6, 1);
            }
        }
    }
}

static void render_boot(oled_fb_t *fb, const oled_ui_t *ui, const oled_ui_model_t *m)
{
    const char *name = m->dev_name[0] ? m->dev_name : "Lampas";
    int len = (int)strlen(name);
    int scale = (len * 6 * 2 <= OLED_WIDTH - 4) ? 2 : 1;
    int tw = oled_fb_str_width(name, scale);
    int th = 7 * scale;
    int cx = (OLED_WIDTH - tw) / 2;
    int cy = (OLED_HEIGHT - th) / 2 - 1;
    if (cy < 2) cy = 2;

    float t = ui->phase_t;
    int boot_y_shift = 0;
    int ui_y_shift = OLED_HEIGHT;
    float hold_end = boot_hold_end(m->boot_style);
    float handoff_end = boot_handoff_end(m->boot_style);

    if (t >= hold_end) {
        float hp = anim_remap(t, hold_end, handoff_end, 0.f, 1.f);
        // EASE_INOUT 缓入缓出：峰值速度仅 EASE_OUT 的一半，全屏 512B I2C 刷屏下每帧 1~2px 丝滑过渡
        float he = anim_ease(ANIM_EASE_INOUT, hp);
        boot_y_shift = -round_i((float)OLED_HEIGHT * he);
        ui_y_shift = OLED_HEIGHT - round_i((float)OLED_HEIGHT * he);
    }

    if (boot_y_shift > -OLED_HEIGHT) {
        if (m->boot_style == OLED_BOOT_PILL_WIPE) {
            render_boot_pill_wipe(fb, name, scale, cx, cy, tw, th, t, boot_y_shift);
        } else if (m->boot_style == OLED_BOOT_DECODE) {
            render_boot_decode(fb, name, len, scale, cx, cy, tw, th, t, boot_y_shift);
        } else {
            render_boot_beam(fb, name, len, scale, cx, cy, tw, th, t, boot_y_shift);
        }
    }

    if (ui_y_shift < OLED_HEIGHT) {
        render_header(fb, ui, m, ui_y_shift);
        oled_fb_set_clip(fb, 0, HEADER_H + ui_y_shift, OLED_WIDTH, OLED_HEIGHT - HEADER_H);
        if (m->config_page) render_config_body(fb, ui, m, 0, ui_y_shift);
        else                render_home_body(fb, ui, m, 0, ui_y_shift);
        oled_fb_reset_clip(fb);
    }
}

static void render_active_scene(oled_fb_t *fb, const oled_ui_t *ui, const oled_ui_model_t *m)
{
    render_header(fb, ui, m, 0);

    oled_fb_set_clip(fb, 0, HEADER_H, OLED_WIDTH, OLED_HEIGHT - HEADER_H);
    if (ui->page_trans_p >= 1.f) {
        if (ui->page_is_config) render_config_body(fb, ui, m, 0, 0);
        else                    render_home_body(fb, ui, m, 0, 0);
    } else {
        float e = anim_ease(ANIM_EASE_INOUT, ui->page_trans_p);
        int shift = round_i((float)OLED_WIDTH * e);
        if (ui->prev_is_config) render_config_body(fb, ui, m, -shift, 0);
        else                    render_home_body(fb, ui, m, -shift, 0);

        oled_fb_set_clip(fb, 0, HEADER_H, OLED_WIDTH, OLED_HEIGHT - HEADER_H);
        if (ui->page_is_config) render_config_body(fb, ui, m, OLED_WIDTH - shift, 0);
        else                    render_home_body(fb, ui, m, OLED_WIDTH - shift, 0);
    }
    oled_fb_reset_clip(fb);
}

// 轻收幕/轻展幕遮罩（配合硬件对比度淡入淡出，收尾干净、不刺眼）
static void apply_soft_curtain(oled_fb_t *fb, float open_p)
{
    if (open_p >= 0.999f) return;
    if (open_p <= 0.001f) {
        oled_fb_clear(fb);
        return;
    }

    int half_h = round_i((float)(OLED_HEIGHT / 2) * open_p);
    int top_h = (OLED_HEIGHT / 2) - half_h;
    int bot_y = (OLED_HEIGHT / 2) + half_h;

    if (top_h > 0) oled_fb_fill_rect(fb, 0, 0, OLED_WIDTH, top_h, 0);
    if (bot_y < OLED_HEIGHT) oled_fb_fill_rect(fb, 0, bot_y, OLED_WIDTH, OLED_HEIGHT - bot_y, 0);
}

static void render_ota_scene(oled_fb_t *fb, const oled_ui_model_t *m)
{
    uint8_t pct = (m->ota_pct > 100u) ? 100u : m->ota_pct;

    // 顶栏：左侧 OTA 状态，右侧百分比
    oled_fb_draw_str(fb, 0, 0, (pct >= 100u) ? "OTA REBOOT..." : "OTA UPDATING", 1);
    char pbuf[8];
    snprintf(pbuf, sizeof(pbuf), "%3u%%", (unsigned)pct);
    oled_fb_draw_str(fb, OLED_WIDTH - 24, 0, pbuf, 1);

    // 分隔线
    oled_fb_hline(fb, 0, 8, OLED_WIDTH, 1);

    // 居中全宽圆角进度条（x=2..125, y=15..23）
    const int bx = 2, by = 15, bw = 124, bh = 9, br = 4;
    oled_fb_round_rect(fb, bx, by, bw, bh, br, 1);
    int max_fill = bw - 4;
    int fill = round_i((float)pct * (float)max_fill / 100.f);
    if (fill > max_fill) fill = max_fill;
    if (fill > 0) {
        oled_fb_fill_round_rect(fb, bx + 2, by + 2, fill, bh - 4, 2, 1);
    }
}

void oled_ui_render(const oled_ui_t *ui, const oled_ui_model_t *m, oled_fb_t *fb)
{
    oled_fb_clear(fb);

    switch (ui->phase) {
    case OLED_UI_PHASE_ASLEEP:
        break;
    case OLED_UI_PHASE_BOOT:
        if (m->ota_active) render_ota_scene(fb, m);
        else               render_boot(fb, ui, m);
        break;
    case OLED_UI_PHASE_ACTIVE:
        if (m->ota_active) render_ota_scene(fb, m);
        else               render_active_scene(fb, ui, m);
        break;
    case OLED_UI_PHASE_SLEEPING: {
        render_active_scene(fb, ui, m);
        float p = anim_remap(ui->phase_t, 0.f, SLEEP_CURTAIN_DUR, 0.f, 1.f);
        // 柔和收幕配合硬件对比度淡出
        float open_p = 1.f - anim_ease(ANIM_EASE_INOUT, p);
        apply_soft_curtain(fb, open_p);
        break;
    }
    case OLED_UI_PHASE_WAKING: {
        if (m->ota_active) render_ota_scene(fb, m);
        else               render_active_scene(fb, ui, m);
        float p = anim_remap(ui->phase_t, 0.f, WAKE_CURTAIN_DUR, 0.f, 1.f);
        // 唤醒从中心微缝平滑展开（0.08 -> 1.0），配合 EASE_INOUT 柔光淡入，清晰优雅
        float open_p = 0.08f + 0.92f * anim_ease(ANIM_EASE_INOUT, p);
        apply_soft_curtain(fb, open_p);
        break;
    }
    }
}
