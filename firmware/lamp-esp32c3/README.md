# Lampas Mainboard — ESP32-C3 双路调光台灯主板固件（ESP-IDF v5.4）

Lampas 台灯主板固件独立工程，负责两路 25 kHz PWM 调光（LGS63042EP ×2）、EC11 编码器、0.91" SSD1306 OLED 动效显示、Web / WebSocket 控制、Captive Portal 配网、Home Assistant 本地 MQTT 自动发现，以及 NimBLE 被动扫描接收多台无线遥控器（复用跨端共享组件 [`firmware/common/`](../common/)）。

---

## 硬件引脚对照

| GPIO | 用途 | 说明 |
|---|---|---|
| `GPIO3` | LED1 PWM | → LGS63042 #1 EN，25 kHz |
| `GPIO4` | LED2 PWM | → LGS63042 #2 EN，25 kHz |
| `GPIO9` | I²C SCL | 0.91" SSD1306 OLED（strapping 脚，靠 OLED 上拉维持高电平） |
| `GPIO8` | I²C SDA | 0.91" SSD1306 OLED（I²C 地址 `0x3C`） |
| `GPIO5` | EC11 A | 10 kΩ 上拉 + 100 nF 硬件去抖 |
| `GPIO6` | EC11 B | 10 kΩ 上拉 + 100 nF 硬件去抖 |
| `GPIO7` | EC11 Key | 10 kΩ 上拉 + 100 nF；支持短按切换 `Y / W / 双路`、长按开关总开关 |

- **供电**：CH224K 诱骗 20 V → 两路 LGS63042 恒流驱动 LED；降压 3.3 V 供 ESP32-C3 与 OLED。

---

## 编译与烧录

> **路径要求**：工程路径须全 ASCII（中文路径会导致 `ldgen` 阶段 `objdump` 报错）。

1. 准备 **ESP-IDF v5.4.x**（已验证 v5.4.1）环境，进入本目录编译：
   ```bash
   cd firmware/lamp-esp32c3
   idf.py set-target esp32c3   # 仅首次构建需要；已有 sdkconfig 时勿重复执行
   idf.py build
   idf.py -p <串口> flash monitor
   ```
2. **自定义 AP 密码**（推荐，勿入 Git）：首次构建前在本目录新建 `sdkconfig.defaults.local`（已被 `.gitignore` 忽略），写入：
   ```ini
   CONFIG_LAMP_AP_PASSWORD="你的8-63位密码"
   ```
3. **前端资源更新**：修改 `main/web/` 下的 `index.html` / `app.js` / `style.css` 后，在仓库根目录执行 `python3 tools/gzip_web.py` 重新生成 `.gz`，再 `idf.py build`。

编译产物：`build/esp32c3.bin`（双槽 OTA 分区 `ota_0`/`ota_1` 各 1.94 MB，支持回滚；首次从旧单分区迁移需先用串口线刷一次新分区表与固件，之后可通过网页或 `POST /api/ota` 无线更新）。

---

## 局域网 HTTP & WebSocket 接口

- `GET  /api/state` · `WS /ws`：实时状态读取与推送
- `POST /api/master?on=0|1` · `POST /api/lamp?idx=0|1&pct=0..100` / `?p0=0..100&p1=0..100` · `POST /api/select?idx=0|1|2`
- `POST /api/swap?swap=0|1` · `POST /api/oled/flip?flip=0|1` · `POST /api/oled/boot?style=0|1|2` · `POST /api/oled/sleep?sec=0|5..3600`
- `GET/POST /api/presets`（最多 8 组）· `GET/POST /api/ha`（HA MQTT）
- `GET /api/remote` · `POST /api/remote/pair` · `POST /api/remote/unbind[?id=HEX]` · `POST /api/remote/config`
- `GET /api/config/export` · `POST /api/config/import`（完整 JSON 备份与恢复）
- `GET/POST /api/net` · `POST /api/net/clear` · `GET /api/scan` · `GET/POST /api/boot` · `GET/POST /api/name`
- `GET /api/ota`（固件版本/分区信息）· `POST /api/ota`（流式二进制 `.bin` OTA 升级，需带 `Content-Type: application/octet-stream` 与 `X-Lampas-OTA: 1`，例如 `curl -X POST -H "Content-Type: application/octet-stream" -H "X-Lampas-OTA: 1" --data-binary @build/esp32c3.bin http://<IP>/api/ota`）

详细状态模型与边界行为见 [`docs/usage-logic.md`](../../docs/usage-logic.md) 与 [`docs/wireless-remote.md`](../../docs/wireless-remote.md)。
