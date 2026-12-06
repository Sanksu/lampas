// dim_ctrl.h — 感知空间平滑调光渐变引擎 + 速度自适应步进（纯 C11，零 IDF 依赖，可主机测试）
//
// 职责：
//   1. dim_fader_t：按通道在「感知亮度(%)」浮点空间插值，再经单调 Gamma 曲线转 PWM 占空比：
//      - 开灯渐亮（0 → >=8%）：定时三次 Ease-Out（~360ms），起亮干脆、末尾柔收
//      - 关灯渐灭（>0 → 0）：定时三次 Ease-In-Out（低亮 100ms ~ 高亮 420ms），柔和熄灭
//      - 连续调光 / 中途改目标 / 场景切换：一阶指数追随（tau=60ms），无过冲、不顿挫、反向零滞后
//   2. dim_stepper_t：旋转编码器 / 无线方块的速度自适应步进：
//      - 慢拧（<5 格/秒）与反向首格：1% 精细微调
//      - 中速（5~11 格/秒）：低亮区 2%、中亮以上 3%
//      - 快速（11~20 格/秒）：低亮区 3%、中亮以上 5%
//      - 极速（>=20 格/秒）：7% 大跨度
//   3. dim_pct_to_duty()：1% 严守 duty_min，1..100% 严格单调递增，0.05% 以下干脆归零。
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "app_config.h"

// ---------- 1. 感知亮度 → PWM 占空比（单调抬底 Gamma 曲线）----------
// pct_f <= 0.05f 时返回 0（彻底关闭，避免在恒流芯片不稳定区闪烁）；
// 0.05f < pct_f <= 1.0f 时返回 duty_min（最低稳定夜灯档）；
// pct_f > 1.0f 时在 [duty_min, duty_max] 上按轻微线性趾部 + Gamma 映射，保证 1..100% 每 1% 严格单调递增。
uint32_t dim_pct_to_duty(float pct_f, uint32_t duty_min, uint32_t duty_max, float gamma);

// ---------- 2. 感知空间平滑渐变器 ----------
typedef enum {
    DIM_FADE_IDLE = 0,
    DIM_FADE_FOLLOW,    // 连续调光指数追随（无过冲、可随时无缝改目标）
    DIM_FADE_RAMP_ON,   // 开灯渐亮（Ease-Out）
    DIM_FADE_RAMP_OFF,  // 关灯渐灭（Ease-In-Out）
} dim_fade_mode_t;

typedef struct {
    float           cur_pct;
    float           start_pct;
    float           target_pct;
    float           elapsed_s;
    float           duration_s;
    dim_fade_mode_t mode;
} dim_fader_ch_t;

typedef struct {
    dim_fader_ch_t ch[LAMP_COUNT];
} dim_fader_t;

// 初始化所有通道为 0% 静止态
void dim_fader_init(dim_fader_t *f);

// 设定某通道目标感知亮度（0..100）；与当前目标相同时幂等不重置正在进行的动画
void dim_fader_set_target(dim_fader_t *f, int idx, float target_pct);

// 立即同步某通道当前实际亮度并置静止（用于未配网呼吸灯交接，避免退出呼吸时闪跳）
void dim_fader_sync_external(dim_fader_t *f, int idx, float cur_pct);

// 推进 dt_s 秒；返回 true 表示仍有通道处于过渡中
bool dim_fader_tick(dim_fader_t *f, float dt_s);

// 查询是否仍有任意通道处于过渡中
bool dim_fader_is_active(const dim_fader_t *f);

// 读取某通道当前渲染的感知亮度（0..100）
float dim_fader_current(const dim_fader_t *f, int idx);

// ---------- 3. 速度自适应步进器 ----------
typedef struct {
    int64_t last_ms;
    int8_t  last_dir;
    float   rate_sps;      // 指数平滑后的旋转速率（格/秒）
    bool    has_prev;
    // 双路保比例缩放锚点：连续双路调光时避免整数取整漂移，外部改值后自动重锚
    uint8_t dual_ref[LAMP_COUNT];
    uint8_t dual_last[LAMP_COUNT];
    bool    has_dual_ref;
} dim_stepper_t;

void dim_stepper_init(dim_stepper_t *s);

// 记录一次物理旋转事件（双路同步/色温偏移等一次动作仅调用一次！），返回平滑速率（格/秒）
float dim_stepper_record(dim_stepper_t *s, int delta, int64_t now_ms);

// 按当前亮度、格数增量与平滑速率计算新亮度（0..100）
int dim_stepper_apply(int cur_pct, int delta, float rate_sps);

// 双路同步调亮（保比例 + 零路不误带亮）：
// - 仅一路 >0 时只调该路，另一路保持 0（如夜灯调亮不带亮白光）
// - 两路均 >0 时以较亮路为标尺、按锚点比例同步缩放，并保持较暗路 >=1 直到双路同归 0
// - 两路均为 0 时正向同起步、反向保持 0
void dim_stepper_apply_dual(dim_stepper_t *s, int pct0, int pct1, int delta,
                            float rate_sps, int *out0, int *out1);

// 冷暖色温偏移（总亮度 Y+W 守恒）：
// delta > 0 偏暖（Y+ W-），delta < 0 偏冷（Y- W+）；两路采用统一速率步长，
// 任一路触及 0 或 100 边界时联动夹紧，避免单边漂移导致总亮度变化。
void dim_step_warm_shift(int y_pct, int w_pct, int delta, float rate_sps,
                         int *out_y, int *out_w);
