// anim.h — OLED 动效的数值内核（纯函数，无 IDF 依赖，可主机测试）
//
// 独立实现的轻量级运动原语，用于 128×32 OLED 的丝滑动画：
//   1) 二阶阻尼弹簧：给「目标值」下指令，输出按阻尼振荡追上去。用于滑块、
//      游标、进度条——变化有加速度感，而不是瞬间跳变。
//   2) 三次贝塞尔缓动曲线：给定归一化时间 0..1 返回进度 0..1，带过冲。用于
//      启动动画这种一次性编排（每段各自计时）。
#pragma once
#include <stdbool.h>

// ---------- 二阶阻尼弹簧 ----------
// 方程：y'' = (x - y - k1*y') / k2，x 为目标、y 为输出。
// 参数用「频率 Hz + 阻尼比」这种有物理意义的量表达，比直接给 k1/k2 好调。
typedef struct {
    float value;    // 当前输出
    float vel;      // 当前速度
    float target;   // 目标值
    float f_hz;     // 固有频率：越大越快
    float zeta;     // 阻尼比：<1 会过冲振荡，=1 临界阻尼不过冲
    float eps;      // 静止阈值（输出单位）：残差小于它且速度够小就吸附并休眠
    bool  rest;     // true = 已静止，update 直接返回，省 CPU
} anim_spring_t;

// 初始化：value 为初始值，scale 是「一个输出单位对应多少屏幕像素」，
// 用来把静止阈值换算成「不到半像素就不动」，避免 1bit 屏上抖出闪烁。
void anim_spring_init(anim_spring_t *s, float value, float f_hz, float zeta, float scale);
// 设定新目标；与当前目标相同则什么都不做（避免每帧重新唤醒）
void anim_spring_set(anim_spring_t *s, float target);
// 直接跳到某值并静止（无动画）
void anim_spring_snap(anim_spring_t *s, float value);
// 推进 dt 秒。内部按频率自动细分步长，保证显式积分不发散。
void anim_spring_update(anim_spring_t *s, float dt);
// 已静止则 true——调用方可据此跳过重绘
static inline bool anim_spring_rest(const anim_spring_t *s) { return s->rest; }

// ---------- 缓动 ----------
typedef enum {
    ANIM_EASE_LINEAR = 0,
    ANIM_EASE_OUT,      // 快进慢出：元素落位
    ANIM_EASE_IN,       // 慢进快出：元素离场
    ANIM_EASE_INOUT,    // 两头慢中间快：横扫
    ANIM_EASE_OVERSHOOT,// 末端过冲再回落：有弹性的落位
    ANIM_EASE_COUNT
} anim_ease_t;

// t 会被夹到 0..1；返回值可能 >1（OVERSHOOT）或 <0，调用方按需夹取
float anim_ease(anim_ease_t e, float t);
// 把 t 从 [in0, in1] 线性重映射到 [out0, out1] 并夹取，编排时间轴用
float anim_remap(float t, float in0, float in1, float out0, float out1);
// 通用三次贝塞尔缓动（x1,y1,x2,y2 为两个控制点，与 CSS cubic-bezier 同义）
float anim_bezier(float x1, float y1, float x2, float y2, float t);
