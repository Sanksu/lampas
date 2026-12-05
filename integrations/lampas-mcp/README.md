# Lampas × Agent 接入指南

支持两种接入方式：通过 Home Assistant（`ha-mcp`）统一管理，或通过 `lampas_mcp.py` 局域网直连。

## 方式一：Home Assistant（`ha-mcp`）

1. 打开台灯网页 → **设置 → Home Assistant（本地 MQTT）**，启用自动发现并填写局域网 MQTT Broker 地址、端口与凭据后保存，HA 会自动发现主灯及 `Warm (Y)`、`Cool (W)` 三个实体。
2. 在 Agent 中安装并配置 HA 插件：

**OpenClaw**
```bash
openclaw skills install ha-mcp
```
在 `~/.openclaw/openclaw.json` 中配置：
```json
{
  "skills": {
    "entries": {
      "homeassistant": {
        "enabled": true,
        "env": {
          "HA_URL": "http://192.168.1.10:8123",
          "HA_TOKEN": "YOUR_HA_LONG_LIVED_TOKEN"
        }
      }
    }
  }
}
```
随后重启网关：`openclaw gateway restart`。

**Hermes Agent**
```bash
hermes plugins install homeassistant
```
在 `~/.hermes/.env` 中写入：
```env
HASS_URL=http://192.168.1.10:8123
HASS_TOKEN=YOUR_HA_LONG_LIVED_TOKEN
```

## 方式二：局域网直连 MCP Server（`lampas_mcp.py`）

使用 Python 3.8+ 标准库运行，适用于 OpenClaw、Hermes、Claude Desktop、Cursor 等支持 stdio MCP 的客户端：

```json
{
  "mcpServers": {
    "lampas": {
      "command": "python3",
      "args": ["/path/to/lampas/integrations/lampas-mcp/lampas_mcp.py"],
      "env": {
        "LAMPAS_URL": "http://192.168.1.210"
      }
    }
  }
}
```

可将同目录下的 [`SKILL.md`](SKILL.md) 复制到 Agent 的 skills 目录，使其自动理解常用灯光场景的 Y/W 混光比例。

### 暴露的工具（11 个）

| 工具 | 用途 |
|---|---|
| `lamp_get_state` | 读取开关、Y/W 亮度、选中通道（`Y`/`W`/`BOTH`）、名称、OLED/上电选项、预设、遥控、HA 与网络摘要 |
| `lamp_set_power` | 控制总开关（`on: true/false`） |
| `lamp_set_yw` | 设置暖光 `y` / 白光 `w` 亮度（`0..100`）或单路开关（`y_on` / `w_on`），自动适配通道调换 |
| `lamp_select_channel` | 切换板载旋钮与 OLED 当前选中通道（`Y` / `W` / `BOTH`） |
| `lamp_apply_preset` / `lamp_save_presets` | 应用或覆盖保存快捷场景预设（最多 8 组） |
| `lamp_set_options` | 修改通道调换、OLED 翻转/开屏动画/熄屏时间、上电行为、设备名、热点名与离线模式 |
| `lamp_remote_control` | 开启 BLE 30 秒配对窗口、精准解绑单台或全部遥控器、修改动作映射 |
| `lamp_set_ha_mqtt` | 配置 Home Assistant 本地 MQTT 自动发现参数 |
| `lamp_config_backup` | 导出或导入设备完整 JSON 配置 |
| `lamp_scan_wifi` | 扫描周边 Wi-Fi（只读） |
