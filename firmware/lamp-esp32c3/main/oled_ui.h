// oled_ui.h — 纯软件 OLED UI 状态机、版式布局与动效引擎（零 IDF 依赖，可主机测试）
//
// 架构边界：
//   - 不直接读取 app_state / wifi_mgr / esp_timer / I2C
//   - 调用方（ui_task 或主机测试）构建 oled_ui_model_t，每帧调用 tick + render
//   - 输出写入 oled_fb_t 与建议硬件对比度 oled_ui_contrast()，由调用方推送硬件
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "app_config.h"
#include "anim.h"
#include "oled_fb.h"

// 硬件对比度档位（SSD1306 0x81 命令 0..255）
#define OLED_UI_CONTRAST_ON   0x90
#define OLED_UI_CONTRAST_OFF  0x26
#define OLED_UI_CONTRAST_DIM  0x14   // 息屏前预变暗预告档（sleep>=10s 时提前 3s，否则 1.5s）

// 开屏动画风格
typedef enum {
    OLED_BOOT_BEAM      = 0,  // 极简光束（逐字上浮 + 底部微光扫过）
    OLED_BOOT_PILL_WIPE = 1,  // 反色胶囊扫光（实心白胶囊 XOR 印出文字）
    OLED_BOOT_DECODE    = 2,  // 机械翻牌解码（随机字符逐字锁定 + 进度光丝）
} oled_boot_style_t;

// 单帧 UI 输入快照（纯数据，无指针生命周期隐患）
typedef struct {
    char    dev_name[24];
    char    ap_ssid[33];
    bool    config_page;      // 未配网且热点开启 → 配网提示页
    bool    sta_connected;    // 路由器已连接
    bool    ap_enabled;       // 设备热点开启中
    bool    offline_mode;     // 离线使用生效中
    bool    ble_bound;        // 已绑定无线旋钮（顶栏常亮蓝牙标识）
    bool    ble_pairing;      // 无线旋钮配对窗口中（顶栏闪烁蓝牙标识）
    bool    master;           // 总开关
    bool    lamp_swap;        // 通道 Y/W 标签互换（false: 0=Y 1=W；true: 0=W 1=Y）
    bool    idle_dim;         // 息屏前预变暗预告（sleep>=10s 时提前 3s，否则 1.5s）
    bool    ota_active;       // OTA 固件升级进行中（全屏进度页，防误拔电）
    uint8_t ota_pct;          // OTA 进度 0..100
    uint8_t boot_style;       // 开屏动画风格（oled_boot_style_t）
    int     selected;         // 当前选中路 0..LAMP_COUNT-1
    struct {
        bool    on;
        uint8_t pct;
    } lamp[LAMP_COUNT];
} oled_ui_model_t;

typedef enum {
    OLED_UI_PHASE_BOOT = 0,     // 上电启动动画（含向主界面滑入衔接）
    OLED_UI_PHASE_ACTIVE,       // 正常交互态（主控页 / 配网页 + 过渡）
    OLED_UI_PHASE_SLEEPING,     // 休眠柔光淡出 + 轻收幕
    OLED_UI_PHASE_ASLEEP,       // 淡出完毕，可关屏
    OLED_UI_PHASE_WAKING,       // 唤醒柔光淡入 + 轻展幕
} oled_ui_phase_t;

typedef struct {
    oled_ui_phase_t phase;
    float           phase_t;          // 当前阶段已过时间（秒）
    float           clock_t;          // 连续时钟（用于图标脉动、跑马灯）

    // 弹簧：滑条亮度 + 选中胶囊 Y 坐标 + 顶栏总开关滑块 + 背景对比度
    anim_spring_t   bar_spring[LAMP_COUNT];
    anim_spring_t   sel_spring;
    anim_spring_t   sw_spring;        // 0.0 (OFF) <-> 1.0 (ON)
    anim_spring_t   contrast_spring;  // OLED_UI_CONTRAST_OFF <-> OLED_UI_CONTRAST_ON
    float           home_intro_p;     // 主页滑条首次入场进度 0..1

    // 页面水平切换动画（主页 <-> 配网页）
    bool            page_is_config;   // 当前目标页
    bool            prev_is_config;   // 切出页
    float           page_trans_p;     // 0..1，1 表示切换完成

    // 总开关切换动效（分隔线光波脉冲 + 双路错峰延迟）
    bool            last_master;
    bool            pulse_active;
    bool            pulse_on;
    float           pulse_t;
    float           bar_delay[LAMP_COUNT];

    // 跑马灯计时（名称/SSID 变动时复位，避免跳到半截）
    float           name_marquee_t;
    float           ssid_marquee_t;
    char            last_dev_name[24];
    char            last_ap_ssid[33];

    // 百分比数字逐位滚动跳变动画（百/十/个位独立滚动，仅变化的位动）
    uint8_t         digit_pct[LAMP_COUNT];
    struct {
        char   old_ch;
        char   new_ch;
        int8_t dir;       // +1 增大上滚，-1 减小下滚
        float  t;         // 0..1，1 表示静止
    } digits[LAMP_COUNT][3];
} oled_ui_t;

// 初始化 UI 状态机并进入启动动画
void oled_ui_init(oled_ui_t *ui, const oled_ui_model_t *initial_model);

// 跳过启动动画（如上电期间用户操作旋钮），直接进入当前页面
void oled_ui_skip_boot(oled_ui_t *ui);

// 立即重播一次开屏动画（用于 Web 切换风格时的实时预览）
void oled_ui_replay_boot(oled_ui_t *ui, const oled_ui_model_t *model);

// 请求进入休眠淡出/收幕动画（完成后 oled_ui_ready_to_sleep() 返回 true）
void oled_ui_request_sleep(oled_ui_t *ui);

// 唤醒并播放柔光淡入/展幕动画（同步当前模型，避免唤醒时旧值闪现）
void oled_ui_wake(oled_ui_t *ui, const oled_ui_model_t *model);

// 推进 dt_sec 秒状态机与所有动画
void oled_ui_tick(oled_ui_t *ui, const oled_ui_model_t *model, float dt_sec);

// 渲染当前帧到帧缓冲
void oled_ui_render(const oled_ui_t *ui, const oled_ui_model_t *model, oled_fb_t *fb);

// 当前帧建议的 SSD1306 硬件对比度（0..255），融合了关灯柔暗屏与唤醒/休眠淡入淡出
uint8_t oled_ui_contrast(const oled_ui_t *ui);

// 当前是否处于需要高帧率刷新的动效状态
bool oled_ui_is_animating(const oled_ui_t *ui, const oled_ui_model_t *model);

// 休眠动画是否已结束（调用方可安全执行 SSD1306 display off）
bool oled_ui_ready_to_sleep(const oled_ui_t *ui);

// 启动动画总时长（秒）
float oled_ui_boot_duration(void);
