// ui_task.h — UI 子任务（EC11 + OLED + 休眠），与主进程解耦
// 独立 FreeRTOS 任务；OLED/EC11 任一初始化失败都自降级，主功能（灯/WiFi/HTTP）不受影响。
#pragma once
#include <stdbool.h>

// 上电时读一次旋钮按键是否按住（不启动编码器/UI 任务）。
// 必须在 wifi_mgr_init() 之前调用：按住 + 离线使用 + 未配网 → 临时开 5 分钟配网热点。
bool ui_boot_key_held(void);

// 启动 UI 任务（在 app_state / led_pwm / 网络就绪后调用）
void ui_start(void);
// 通知 UI 有外部操作（如网页操作），用于唤醒 OLED / 重置空闲计时
void ui_touch(void);
// 设备名被修改后调用：让 UI 重读 NVS 中的设备名并重绘
void ui_devname_changed(void);
// 请求立即重播一次开屏动画（Web 切换开屏风格预览用）
void ui_replay_boot(void);
// 是否正在播放开屏动画（供 wifi_mgr 避开动画期关闭 AP，防单核卡顿）
bool ui_is_booting(void);
