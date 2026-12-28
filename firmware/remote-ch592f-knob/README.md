# Lampas Knob — CH592F 无线旋钮控制器

基于 **CH592F + EC11** 的 BLE 无连接广播无线旋钮，复用 [`firmware/common/ble_remote_proto.c`](../common/ble_remote_proto.c)，支持与多台遥控器共存。

> **进度**：交互状态机（`src/knob_logic.[ch]`）已通过宿主机单测；WCH CH592 EVT SDK 底层驱动（`src/hal_ch592f.[ch]`：GPIOB 相反边沿唤醒、非阻塞 TMOS BLE Broadcaster、64 位 RTC 单调时钟与低功耗 Sleep）及 `Makefile` 构建系统已完成，可直接编译 `.hex` / `.bin` 通过 WCHISPStudio 烧录。

---

## 目录结构

```text
remote-ch592f-knob/
├── Makefile            # 命令行编译脚本（对接 WCH CH592EVT，输出 .hex / .bin）
├── README.md
└── src/
    ├── main.c          # 主循环：消费中断正交环缓冲、驱动状态机、空闲即休眠
    ├── knob_logic.[ch] # 正交解码、短按/长按/按住旋转/5s 配对与 45ms 聚合
    └── hal_ch592f.[ch] # CH592F HAL 实现（WCH EVT SDK / TMOS / BLE Broadcaster / Sleep）
```

---

## 盲操交互定义

| 动作 | 发送指令 | 台灯默认行为 |
|---|---|---|
| **顺 / 逆时针旋转** | `ROTATE` (`0x01`, `±delta`) | 调节当前选中路（`Y / W / 双路`）亮度（45 ms 聚合防丢步） |
| **短按释放**（30~799 ms） | `SHORT_PRESS` (`0x02`) | 切换单路（`Y ↔ W`） |
| **长按释放**（0.8~5 s） | `LONG_PRESS` (`0x03`) | 翻转总开关（释放触发，避免 5 s 配对中途误开关灯） |
| **按住并旋转** | `PRESS_ROTATE` (`0x04`, `±delta`) | 循环切换已保存的场景预设（松手不误触发短/长按） |
| **超长按 5 秒** | `PAIR` (`0x05`) | 发出配对广播，与台灯网页 30 s 配对窗口绑定 |

---

## 硬件与 CR2032 续航要点

完整协议与电气参数见 [`docs/wireless-remote.md`](../../docs/wireless-remote.md)：

| 功能 | 引脚 | 硬件设计要点 |
|---|---|---|
| EC11 A / B | `PB14` (`EC11_A`) / `PB15` (`EC11_B`) | 选用**全定位** EC11；避开 USB（`PB10/PB11`），WCHISPStudio 配置关闭两线仿真调试接口即可作普通 GPIO；电池供电推荐 `100 kΩ ~ 470 kΩ` 上拉 + `10 nF` 去抖（开发板 USB 调试用 `10 kΩ` 上拉亦可） |
| EC11 BUTTON | `PB13` (`EC11_BUTTON`) | 低电平有效，固件默认对 `PB13` 启用片内上拉（常态开路零漏电，防无外接上拉电阻时引脚浮空） |
| 状态 LED | `PA8` | 可选，旋转闪 20 ms、离散按键闪 25 ms、配对闪 400 ms |
| 电源 | CR2032 | 启用 CH592F 内部 DC-DC + 相反边沿唤醒，待机 ~1.5 µA（理论续航 1.5~3 年） |

---

## 构建与烧录（WCHISPStudio USB）

### 方式一：命令行 Makefile 编译（推荐）
准备好 **MounRiver Studio 2** 自带的 RISC-V GCC（`riscv-none-embed-gcc`）和官方 **CH592EVT** SDK 后，在 `firmware/remote-ch592f-knob/` 执行：
```bash
# 将 MounRiver 工具链与 make 加入 PATH 后执行：
make EVT=/path/to/CH592EVT/EXAM              # 默认开启 DCDC + HAL_SLEEP + PA9 串口日志
make EVT=/path/to/CH592EVT/EXAM DEBUG=0      # 低功耗量产版（关闭串口日志）
```
编译产物位于 `build/lampas_knob_ch592f.hex` 和 `build/lampas_knob_ch592f.bin`。

### 方式二：WCHISPStudio USB 烧录步骤
1. 打开 **WCHISPStudio**，芯片选择 **CH592F**，下载方式选择 **USB**。
2. 芯片配置中保持**不勾选「使能两线仿真调试接口」**（默认关闭），以释放 `PB14 / PB15` 给 EC11 使用；下载引脚保持默认 `PB22`。
3. 按住开发板 `DOWNLOAD (PB22)` 键后插入 USB（或按一次 `RESET`）进入 ISP 模式。
4. 选择 `build/lampas_knob_ch592f.hex` 点击下载即可；烧录后按住编码器按键 **5 秒**（PA8 LED 闪 400 ms）配合台灯网页「配对无线遥控（30s）」完成绑定。
