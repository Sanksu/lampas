# Lampas 扁方块无线手势遥控器（nRF52840 Pro Micro + LSM6DSVTR，SlimeVR Stacked SPI 接线）
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(lampas_cube_nrf52840)

# 直接复用跨端共享零依赖 BLE 广播协议实现（保证与 ESP32-C3 台灯端逐字节一致）
set(LAMPAS_COMMON_DIR "${CMAKE_CURRENT_LIST_DIR}/../common")

target_include_directories(app PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/src"
    "${LAMPAS_COMMON_DIR}"
)

target_sources(app PRIVATE
    src/main.c
    src/lsm6dsv_spi.c
    src/cube_gesture.c
    "${LAMPAS_COMMON_DIR}/ble_remote_proto.c"
)
