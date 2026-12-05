# Lampas Knob — CH592F 无线旋钮控制器（进行中）

基于 **CH592F + EC11** 的 BLE 无连接广播无线旋钮，复用 [`firmware/common/ble_remote_proto.c`](../common/ble_remote_proto.c)，支持与多台遥控器共存。

> **进度**：交互状态机（`src/knob_logic.[ch]`）已完成并通过宿主机单测；WCH CH59x EVT SDK 底层驱动已抽象为 `src/hal_ch592f.[ch]` 骨架，硬件适配进行中。

---

## 目录结构

```text
remote-ch592f-knob/
├── README.md
└── src/
    ├── main.c          # 主循环：采样 EC11、驱动状态机、发包后立即休眠
    ├── knob_logic.[ch] # 正交解码、短按/长按/按住旋转/5s 配对与 45ms 聚合
    └── hal_ch592f.[ch] # CH592F HAL 抽象层与 WCH EVT SDK 接入骨架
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

| 功能 | 建议引脚 | 硬件设计要点 |
|---|---|---|
| EC11 A / B | `PA4` / `PA5` | 选用**全定位** EC11；外接 `100 kΩ ~ 470 kΩ` 上拉 + `10 nF` RC 去抖（时间常数 `0.5~1 ms`） |
| EC11 KEY | `PA6` | 低电平有效，外接 `100 kΩ ~ 470 kΩ` 上拉 |
| 状态 LED | `PA8` | 可选，发包闪 20 ms、配对闪 120 ms |
| 电源 | CR2032 | 启用 CH592F 内部 DC-DC + 相反边沿唤醒，待机 ~1.5 µA（理论续航 1.5~3 年） |

---

## 接入 WCH EVT SDK 步骤（MounRiver Studio）

1. 从沁恒官网下载 **CH592EVT**，以 `BLE/Broadcaster` 例程为基础新建 MounRiver Studio 工程。
2. 将本目录 `src/*.c` 与共享协议 [`../common/ble_remote_proto.c`](../common/ble_remote_proto.c) 加入源文件列表，并把 `src/` 与 `../common/` 加入 Include Path。
3. 在工程预处理器宏中添加 `CH59X_EVT_SDK`，并在 `src/hal_ch592f.c` 中按实际 PCB 引脚补齐 6 个 `TODO(WCH-EVT)` 硬件函数即可构建。
