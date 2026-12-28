# 无线遥控控制器设计文档（CH592F 旋钮 / nRF52840 扁方块）

本文定义面向 Lampas 台灯（ESP32-C3，主力控制为板载 EC11 编码器 + Web）的可选 **BLE 无连接广播无线遥控协议**与各控制器说明：
- CH592F 旋钮固件（**已完成代码与 Makefile**，状态机已单测，待真机烧录验证）见 [`firmware/remote-ch592f-knob/README.md`](../firmware/remote-ch592f-knob/README.md)
- nRF52840 扁方块固件（**实验性**，本仓不做主流推荐，后续计划独立建仓作为通用控制器并加入微型线性马达触觉反馈）见 [`firmware/remote-nrf52840-cube/README.md`](../firmware/remote-nrf52840-cube/README.md)

---

## 一、系统架构与特性

```
┌─────────────────────────────┐      BLE ADV_NONCONN_IND      ┌──────────────────────────────┐
│  CH592F 无线旋钮（发射端）   │  ─────────────────────────►  │  ESP32-C3 Lampas（接收端）    │
│  · 仅 1 颗 EC11（硬件去抖）  │   37/38/39 信道，14B 净荷     │  · NimBLE Observer 被动扫描   │
│  · 平时 Sleep (~1~2 µA)     │   单向无连接，20~60ms 响应    │  · 与 Wi-Fi 软件时分共存      │
│  · CR2032 续航 1.5~3 年     │   SipHash-2-4 认证 + Seq 去重 │  · 网页端一键 30s 配对/解绑   │
└─────────────────────────────┘                               └──────────────────────────────┘
```

- **单向无连接广播**：省去 BLE 连接维护与重连开销，按下即发、发完即睡。
- **共享协议实现**：[`firmware/common/ble_remote_proto.h`](../firmware/common/ble_remote_proto.h) 与 [`firmware/common/ble_remote_proto.c`](../firmware/common/ble_remote_proto.c) 为纯 C11、零外部依赖，供台灯主板、nRF52840 扁方块及 CH592F 旋钮共同编译复用，确保编解码与 MIC 认证逐字节一致。

---

## 二、盲操交互定义

无线端仅有一颗带按键的 EC11 编码器，面向盲操设计，与台灯本体手感一致；无线指令触发时**直接生效**（不做息屏首格拦截），并自动唤醒台灯 OLED 显示实时状态。

| 动作 | 指令 (`cmd`) | 参数 (`arg`) | 台灯行为 |
|---|---|---|---|
| **顺 / 逆时针旋转** | `0x01` `ROTATE` | `int8_t delta`（正顺负逆） | 调节当前选中路亮度（主板速度自适应步进 + 感知空间平滑渐变） |
| **短按** | `0x02` `SHORT_PRESS` | `0` | 切换当前选中路（`Y ↔ W`）并唤醒 OLED |
| **长按（~0.8 s）** | `0x03` `LONG_PRESS` | `0` | 切换总开关（开/关两路），600 ms 延迟落盘 NVS |
| **按住并旋转** | `0x04` `PRESS_ROTATE` | `int8_t delta`（正下一项/负上一项） | 循环切换已保存的场景预设（自动适配 `Y/W` 调换） |
| **超长按（5 s）** | `0x05` `PAIR` | `0` | 发出配对广播，与网页端 30s 配对窗口绑定 |
| **明确开灯（魔杖/手势）** | `0x10` `POWER_ON` | `0` | 幂等打开总开关（Lumos），600 ms 延迟落盘 NVS |
| **明确关灯（魔杖/手势）** | `0x11` `POWER_OFF` | `0` | 幂等关闭总开关（Nox），600 ms 延迟落盘 NVS |
| **直达指定预设** | `0x12` `PRESET_IDX` | `0..7` | 直接应用第 `arg` 号预设（自动适配 `Y/W` 调换） |
| **双路同步调亮** | `0x13` `BRIGHT_ALL` | `int8_t delta` | 双路原子同步调亮（仅一路亮时零路保持熄灭；两路均亮按锚点保比例缩放） |
| **色温冷暖偏移** | `0x14` `WARM_SHIFT` | `int8_t delta` | 正值更暖（`Y+ W-`），负值更冷（`W+ Y-`），总亮度 `Y+W` 守恒并在 0/100 边界联动夹紧 |
| **直设暖光亮度** | `0x15` `SET_PCT_Y` | `0..100` | 直接设置暖光 `Y` 百分比 |
| **直设白光亮度** | `0x16` `SET_PCT_W` | `0..100` | 直接设置白光 `W` 百分比 |
| **方块翻到正面 / 倒扣** | `0x20` / `0x21` `EVT_FLIP_UP/DOWN` | `0` | 按网页手势映射执行（默认开灯 / 关灯，带渐亮/渐灭与 600 ms 延迟落盘） |
| **方块平放旋转** | `0x22` `EVT_FLAT_ROT` | `int8_t delta` | 按网页映射执行（默认调当前选中路 `Y/W/双路` 亮度；起步 16° 破静摩擦，连续 12°/格） |
| **方块倾斜旋转** | `0x23` `EVT_TILT_ROT` | `int8_t delta` | 按网页映射执行（默认恒亮调冷暖色温；起步 16° 破静摩擦，连续 12°/格；关灯态不误开灯） |
| **方块单手掀边一下** | `0x24` `EVT_EDGE_FLICK` | `0` | 按网页映射执行（默认切换单路 `Y ↔ W`；HTTP/JSON 键名保持 `doubleTap` 兼容） |
| **方块按键短按** | `0x25` `EVT_BTN_CLICK` | `0` | 按网页映射执行（默认切换单路 ↔ 双路） |
| **方块窄边立放** | `0x26` `EVT_EDGE_STAND` | `0..3` | 按网页映射执行（默认禁用，启用后直达预设 `0..3`） |
| **方块按键双击** | `0x27` `EVT_BTN_DBLCLICK` | `0` | 按网页映射执行（默认循环切换下一场景预设；HTTP/JSON 键名保持 `tripleTap` 兼容） |

---

## 三、硬件设计要点（CH592F + EC11）

### 1. 硬件去抖与上拉电阻（续航关键）
- **RC 去抖时间常数**：快拧 EC11 时脉宽约 `2~5 ms`，推荐时间常数 **`0.5~1 ms`**（例如 `100 kΩ + 10 nF`），避免超过 `5 ms` 导致快拧丢步。
- **静态漏电防坑**：
  - 优先选用 **全定位（每个定位格 A/B 均常开）** 的 EC11。
  - 若使用半定位款，旋钮静止时 A/B 可能导通到 GND；若用 `10 kΩ` 上拉，单路漏电即达 `330 µA`（两路 `660 µA`，CR2032 一周耗尽）。
  - **推荐做法**：外部上拉选用 **`100 kΩ ~ 470 kΩ`**（或由 CH592F GPIO 仅在唤醒采样期短时使能上拉），并在休眠前读取 A/B 当前电平，**动态将外部中断唤醒边沿设为与当前电平相反的边沿**（高电平设下降沿、低电平设上升沿）。

### 2. 电源与续航估算
- 启用 CH592F 内部 **DC-DC**，平时停留在 **Sleep + RTC（~1.5 µA）** 或 **Shutdown（~0.8 µA）**。
- 发射功率设 `0 dBm`（桌面 3~5 米内信号余量充足，TX 峰值 ~10~12 mA）；按每天操作 30 次、每次广播 ~150 ms 估算，CR2032（220 mAh）理论续航可达 **1.5 ~ 3 年**。

---

## 四、BLE 广播协议规范

### 1. 广播包结构（Legacy `ADV_NONCONN_IND`）
将协议净荷放入标准 **Manufacturer Specific Data（AD Type = `0xFF`）**，完整 AD 结构共 16 字节（远小于 31 字节上限）：

```text
Byte 0       : 0x0F              (AD Length = 1 + 14 = 15)
Byte 1       : 0xFF              (AD Type = Manufacturer Specific Data)
Byte 2..15   : 14 字节协议净荷（见下表，小端序）
```

### 2. 14 字节净荷布局

| 偏移 | 长度 | 字段 | 类型 | 说明 |
|---|---|---|---|---|
| `0..1` | 2 B | `company_id` | `uint16_t` | 固定 `0xFFFF`（小端：`0xFF, 0xFF`） |
| `2` | 1 B | `version` | `uint8_t` | 固定 `0x01` |
| `3..6` | 4 B | `dev_id` | `uint32_t` | CH592F 芯片唯一 ID 低 32 位（不可为 0） |
| `7..8` | 2 B | `seq` | `uint16_t` | 每次新动作自增 1；同动作重发帧保持不变 |
| `9` | 1 B | `cmd` | `uint8_t` | 指令码 `0x01..0x05` / `0x10..0x16` / `0x20..0x27` |
| `10` | 1 B | `arg` | `int8_t` | 旋转增量格数，非旋转指令填 `0` |
| `11..13` | 3 B | `mic` | `uint8_t[3]` | 前 11 字节经 SipHash-2-4 计算后的低 24 位 |

### 3. 认证与去重机制
- **MIC 认证**：使用标准 **SipHash-2-4**（密钥定义于 `ble_remote_proto.c`，发射端与接收端共用），计算前 11 字节的 64-bit 摘要并取低 24 位（小端）。接收端先校验 `company_id`、`version`、`dev_id != 0` 与 `MIC`，任一项不符立即丢弃。
- **Seq 去重与重启自愈**：接收端每台设备独立使用 16-bit 无符号差 `diff = (uint16_t)(seq - last_seq)`，仅当 `diff != 0 && diff < 0x8000` 时判定为新帧（避免有符号溢出并自动支持 `65535 -> 0` 回绕），同动作连发的多帧仅首次执行。若某已绑定设备静默超过 **2 秒**后发来 `seq ∈ [1..32]`（遥控器换电/重启重置计数），接收端自动重同步 `last_seq`，首帧即刻恢复响应；台灯重启后同样自动接受首帧同步。

---

## 五、CH592F 固件发送策略（参考）

1. **初始化**：读取芯片 64-bit UID 的低 32 位作为 `dev_id`（若全 0 则回退为固定非零值）；在 RAM/Flash 维护递增 `seq`。
2. **离散按键（短按 / 长按 / 配对）**：
   - `seq++`，调用 `ble_remote_encode(&frame, mfg)` 生成 14 字节净荷。
   - 以 `20 ms` 间隔在 37/38/39 信道连发 **6 ~ 8 帧** `ADV_NONCONN_IND`（总时长 ~140 ms），结束后立刻重新进入 Sleep/Shutdown。
3. **连续旋转聚合（防堵塞、跟手）**：
   - A/B 中断唤醒后开启 `45 ms` 聚合窗口，累加格数到 `delta`（若同时按住 KEY 则发 `PRESS_ROTATE`，否则发 `ROTATE`）。
   - 窗口到期：`seq++`，将 `delta` 打包并清零，以 `20 ms` 间隔连发 **3 帧**；若此后超过 `120 ms` 无新转动，将最后一帧补发至 **6 帧**后休眠，保证最终亮度 100% 落位。
4. **示例发送伪代码**：
   ```c
   uint8_t adv[16];
   adv[0] = 15;     // 1 (type) + 14 (payload)
   adv[1] = 0xFF;   // Manufacturer Specific Data
   ble_remote_frame_t f = {
       .dev_id = g_chip_uid32,
       .seq    = ++g_seq,
       .cmd    = BLE_REMOTE_CMD_LONG_PRESS,
       .arg    = 0,
   };
   ble_remote_encode(&f, &adv[2]);
   // 设置 ADV_NONCONN_IND 广播数据 adv[0..15]，interval=20ms，持续 150ms 后停广播休眠
   ```

---

## 六、Lampas 接收端与配对流程

### 1. ESP32-C3 接收参数（[`firmware/lamp-esp32c3/main/ble_remote.c`](../firmware/lamp-esp32c3/main/ble_remote.c)）
- 协议栈：**NimBLE Observer**（开启 Observer 角色，启用 `CONFIG_ESP_COEX_SW_COEXIST_ENABLE=y`；因 ESP-IDF v5.4.1 NimBLE `ble_gap.c` 条件编译缺陷，保留默认角色并将 `CONFIG_BT_NIMBLE_MAX_CONNECTIONS` 压至 `1`，运行时仅启动被动扫描）。
- 扫描模式：**Passive Scan（被动扫描）**，`filter_duplicates = 0`，`interval = 40 ms`，`window = 17.5 ms`（约 44% 占空比，与 Wi-Fi 稳定共存，最长盲区 22.5 ms 保障连续旋转不漏帧）。

### 2. 多遥控器配对与解绑流程（最多 4 个）
1. 打开 Lampas 网页 → 展开 **「设置」→「无线遥控（BLE）」**。
2. 点击 **「配对无线遥控（30s）」**（调用 `POST /api/remote/pair`）。
3. 30 秒内触发发射端配对广播（CH592F 旋钮长按 5 秒 / nRF52840 方块长按 5 秒或倒扣摇 3 下）。
4. 台灯收到合法 `PAIR` 帧后自动将该 `dev_id` 加入 NVS 绑定列表（键 `lamp/rem_ids`，自动兼容迁移旧键 `lamp/rem_id`；最多 4 个设备，各自独立维护 `seq` 去重）并关闭配对窗口。
5. 可在网页列表里对单个设备点击 **「解绑」**（`POST /api/remote/unbind?id=AABBCCDD`），或点击 **「全部解绑」**（`POST /api/remote/unbind`），并可在下方在线修改 7 项物理手势映射（存 NVS `lamp/rem_cfg`）。

### 3. HTTP API
| 接口 | 方法 | 说明 |
|---|---|---|
| `/api/remote` | GET | 查询绑定列表、配对窗口倒计时与 7 项手势映射配置 `cfg` |
| `/api/remote/pair` | POST | 开启 30 秒配对窗口 |
| `/api/remote/unbind` | POST | 无参解绑全部；带 `?id=<8位十六进制>` 精准解绑单个设备 |
| `/api/remote/config` | POST | 在线更新 7 项方块物理手势映射（JSON，掉电保存） |
| `/api/config/export` | GET | 导出完整设备配置 JSON（含设备名、显示、预设、已绑定遥控器 ID、手势映射） |
| `/api/config/import` | POST | 导入配置 JSON 并立即生效（同步刷新 OLED 与 BLE 绑定表） |
