# firmware/common — 跨端共享 BLE 广播协议（纯 C11，零外部依赖）
# 同时被 ESP-IDF（作为 EXTRA_COMPONENT_DIRS 组件）与 Zephyr / 主机测试复用
if(ESP_PLATFORM)
    idf_component_register(
        SRCS "ble_remote_proto.c"
        INCLUDE_DIRS "."
    )
endif()
