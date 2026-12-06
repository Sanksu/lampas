# Lampas

基于 ESP32-C3 的双路冷暖 PWM 调光台灯固件与配套控制器仓库。日常以**板载 EC11 编码器 + Web 界面**作为主力控制，支持 Home Assistant MQTT 自动发现、本地 MCP 接入与 BLE 无线遥控。

## 功能

- **双路调光与显示**：25 kHz Gamma 2.2 感知空间平滑渐变调光（支持 `Y` / `W` 单路、双路保比例同步与速度自适应步进），搭配 0.91" 128×32 OLED 弹簧动效、开屏风格切换与可配置熄屏时间。
- **Web 控制台与离线模式**：实时 WebSocket 状态同步、8 组自定义场景预设、完整 JSON 配置导入/导出；支持纯本地离线使用。
- **生态接入**：内置 Home Assistant 本地 MQTT Discovery（主灯色温 + 双单路实体），另提供本地 MCP Server 对接 OpenClaw / Hermes 等 Agent。
- **可选 BLE 无线遥控**：基于无连接广播协议，最多同时绑定 4 台遥控器，支持网页 30 秒配对、单设备解绑与手势在线重映射。

> 详细状态机行为见 [`docs/usage-logic.md`](docs/usage-logic.md)，无线遥控协议与硬件说明见 [`docs/wireless-remote.md`](docs/wireless-remote.md)。

## 子工程

| 模块 | 目录 | 平台 | 状态 |
|---|---|---|---|
| 跨端 BLE 广播协议 | [`firmware/common/`](firmware/common/) | C11 | 已完成 |
| 台灯主板（主力） | [`firmware/lamp-esp32c3/`](firmware/lamp-esp32c3/README.md) | ESP32-C3 / ESP-IDF v5.4 | 已验证 |
| 无线旋钮遥控 | [`firmware/remote-ch592f-knob/`](firmware/remote-ch592f-knob/README.md) | CH592F / WCH EVT | 进行中 |
| 手势方块遥控 | [`firmware/remote-nrf52840-cube/`](firmware/remote-nrf52840-cube/README.md) | nRF52840 / Zephyr | 实验性 |
| Agent / MCP 集成 | [`integrations/lampas-mcp/`](integrations/lampas-mcp/README.md) | Python 3.8+ | 已完成 |

## 快速上手

### 1. 刷入固件
从 Releases 下载 `esp32c3-full.bin` 烧录到 ESP32-C3（Release 使用公开默认热点密码，建议配网后停用热点或自行替换密码编译）：
```bash
esptool.py --chip esp32c3 -p <串口> write_flash 0x0 esp32c3-full.bin
```

### 2. 通电配网
1. 上电后未配网时设备会开启热点 `Lampas-<MAC后4位>`，关灯态呈呼吸灯提示。
2. 连接该热点，Android 端会自动弹出配网页（未弹页时浏览器访问 `http://192.168.4.1`）。
3. 在 **「设置 → 网络」** 填写家里 Wi-Fi 并保存，连上路由器 1.5 秒后热点自动关闭；若只作本地使用，勾选 **「离线使用」** 即可。

### 3. 日常控制
- **板载 EC11 编码器**：短按循环切换 `Y → W → 双路`，旋转调光，长按开关总电源；离线模式下按住按键上电可开启 5 分钟临时热点。
- **Web 界面**：在局域网访问设备 IP，可控制双路亮度、场景预设、OLED 选项、HA MQTT 与配置备份。
- **绑定无线遥控（可选）**：打开网页 **「设置 → 无线遥控（BLE）」**，点击 **「配对无线遥控（30s）」**，随后在遥控器端触发配对广播即可。

## 本地开发

> 编译 ESP-IDF 工程时仓库路径须为全 ASCII。

### 台灯主板（ESP-IDF v5.4.x）
1. **设置 AP 密码**（推荐）：在 `firmware/lamp-esp32c3/` 下新建 `sdkconfig.defaults.local`（已被 `.gitignore` 忽略）：
   ```ini
   CONFIG_LAMP_AP_PASSWORD="你的8-63位密码"
   ```
2. **编译与烧录**：
   ```bash
   cd firmware/lamp-esp32c3
   idf.py set-target esp32c3   # 仅首次需要
   idf.py build
   idf.py -p <串口> flash monitor
   ```
3. **更新前端页面**：修改 `firmware/lamp-esp32c3/main/web/` 后，在仓库根目录执行 `python3 tools/gzip_web.py` 重新生成 `.gz` 再编译。

### 宿主机回归测试
在 PC 上用 `gcc` 和 `python3` 运行全部纯逻辑测试（状态机、调光渐变与自适应步进、Wi-Fi 退避、DNS、OLED 动效、BLE 协议、HA MQTT 与遥控状态机）：
```bash
python3 tests/run_tests.py
```

### 无线控制器构建
- **CH592F 旋钮**：见 [`firmware/remote-ch592f-knob/README.md`](firmware/remote-ch592f-knob/README.md)。
- **nRF52840 手势方块**：见 [`firmware/remote-nrf52840-cube/README.md`](firmware/remote-nrf52840-cube/README.md)。

## 默认配置

| 配置项 | 默认值 | 说明 |
|---|---|---|
| `CONFIG_LAMP_AP_PASSWORD` | 占位密码 | 热点密码（8~63 位），构建前请用 `sdkconfig.defaults.local` 覆盖 |
| 上电行为 (`bootMode`) | `0`（恢复上次） | `0=恢复上次` / `1=自动全开` / `2=默认全关` |
| OLED 熄屏时间 (`oledSleep`) | `15 s` | `5~3600 s` 或 `0`（常亮） |
| 离线模式 (`offline`) | `false` | 开启后未配网时关闭热点，按住 EC11 上电开 5 分钟临时热点 |
| 无线遥控上限 | `4` 台 | 每台独立槽位与序号去重，重启静默 2 s 后自动重同步 |

## 后续路线图（TODO）

- [ ] **通道数与 GPIO 引脚可配置化**：重构当前写死的两路 LEDC 通道、引脚与前端页面，支持自定义通道数量和引脚映射。
- [ ] **CH592F 无线旋钮**：完成 WCH CH59x EVT SDK 的底层驱动适配与 CR2032 续航实测。
- [ ] **nRF52840 扁方块独立建仓**：拆分独立项目演化为通用无线控制器，规划加入微型线性马达（LRA）触觉反馈、BTHome v2 支持与底部硅胶防滑结构。
- [ ] **iOS 配网弹窗实测**：补齐 iOS 真机 Captive Portal 验证。
- [ ] **主板公共逻辑去重**：收敛静态 IP 校验、查询参数解析与请求体读取等重复代码。

## 目录结构

```text
.github/                  CI（主板编译 + 主机测试）与 Release 工作流
firmware/
  common/                 跨端共享 BLE 广播协议（14 B 帧、SipHash-2-4）
  lamp-esp32c3/           ESP32-C3 台灯主板固件与内嵌 Web 前端
  remote-ch592f-knob/     CH592F 无线旋钮固件与状态机
  remote-nrf52840-cube/   nRF52840 + LSM6DSVTR 手势方块固件
integrations/
  lampas-mcp/             本地 MCP Server 与 Agent Skill
docs/                     使用逻辑、无线协议与已知问题文档
tests/                    宿主机纯逻辑测试套件（python3 tests/run_tests.py）
tools/                    前端压缩（gzip_web.py）与 OLED 字模生成（gen_font.py）
```

## 安全与已知问题

- **电气安全**：LED 恒流驱动使用 **20 V** 供电，接线、焊接与通电调试存在短路及器件损坏风险，请断电操作并自行承担电气安全责任。
- **已知问题与安全边界**：见 [`docs/known-issues.md`](docs/known-issues.md)。

## 贡献与许可证

欢迎在本项目的基础上进行二次开发、改造与定制，也欢迎提交 Issue 或 Pull Request：跨端协议改动请同步更新 `firmware/common/` 与 `tests/test_ble_remote.c`；修改前端后执行 `python3 tools/gzip_web.py`；提交前确保 `python3 tests/run_tests.py` 通过。

本项目以 [MIT License](LICENSE) 开源。
