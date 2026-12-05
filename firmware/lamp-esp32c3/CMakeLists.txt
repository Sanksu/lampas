# Lampas 台灯主板固件 — ESP-IDF 工程文件
cmake_minimum_required(VERSION 3.16)

# 引入跨端共享 BLE 广播协议组件（firmware/common）
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../common")

# 项目名用于生成 esp32c3.bin / .elf 等产物前缀。
# 这里用芯片型号而非产品名：工程标识跟芯片走，产品标识（Lampas）只在仓库名、
# 设备名和热点名前缀里出现。改名时无需动构建产物。
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32c3)
