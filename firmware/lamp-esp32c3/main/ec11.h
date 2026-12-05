// ec11.h — EC11 编码器：旋钮(正交解码)、短按切灯路、长按开关
#pragma once
#include <stdint.h>
#include <stdbool.h>

typedef enum {
    EC11_EVT_NONE = 0,
    EC11_EVT_ROTATE_CW,    // 顺时针 +1
    EC11_EVT_ROTATE_CCW,   // 逆时针 -1
    EC11_EVT_SHORT_PRESS,  // 短按（切换选中灯路）
    EC11_EVT_LONG_PRESS,   // 长按（切换当前灯开关）
} ec11_event_t;

// 上电时读一次按键电平（会配置该引脚，但不启动编码器）：按住返回 true。
// 必须在 wifi_mgr_init() 之前调用，用于决定是否临时开启配网热点。
bool ec11_boot_key_held(void);

// 初始化：返回 false 表示编码器不可用（主功能不受影响）
bool ec11_init(void);
// 主动取一个待处理事件（无则返回 NONE）
ec11_event_t ec11_poll(void);
