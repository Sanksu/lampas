// tests/stubs/sdkconfig.h — 主机测试没有 menuconfig，给一个合法的占位密码
#pragma once

// 与 main/Kconfig.projbuild 的默认值一致；WPA2 要求 8~63 位
#define CONFIG_LAMP_AP_PASSWORD "change-me-please"
