---
name: lampas-desk-lamp
description: 控制局域网 ESP32-C3 双路冷暖台灯（Lampas）：开关、调节暖光(Y)/白光(W)亮度与单双路选中、场景预设、设备与遥控配置。优先使用 ha-mcp（Home Assistant），直连时使用 lampas-mcp 工具。
---

# Lampas 双路冷暖台灯控制技能

## 1. 工具路由
- **已接入 Home Assistant（`ha-mcp` / `homeassistant` 插件）**：
  - 优先调用 `light.turn_on` / `light.turn_off` 控制 `lampas_*` 主灯实体（支持 `brightness_pct: 0..100` 与 `color_temp_kelvin: 2700..6500`）。
  - 需要精细分路调光时，分别控制 `Warm (Y)` 与 `Cool (W)` 子实体。
- **直连模式（`lampas-mcp` 本地 MCP Server）**：
  - 查询完整状态与配置：`lamp_get_state`
  - 总开关：`lamp_set_power(on=true|false)`
  - 调光与单路开关：`lamp_set_yw(y?, w?, y_on?, w_on?)`
  - 切换选中通道：`lamp_select_channel(channel="Y"|"W"|"BOTH")`
  - 场景预设：`lamp_apply_preset(name=...)` / `lamp_save_presets(presets=[...])`
  - 设备选项：`lamp_set_options(swap?, oled_flip?, boot_style?, oled_sleep_sec?, boot_mode?, device_name?, ap_name?, offline?)`
  - BLE 无线遥控：`lamp_remote_control(action="pair"|"unbind"|"set_config", id?, config?)`
  - HA MQTT 配置：`lamp_set_ha_mqtt(enabled?, host?, port?, user?, pass?, prefix?)`
  - 配置备份/恢复：`lamp_config_backup(action="export"|"import", config?)`
  - 扫描周边 Wi-Fi：`lamp_scan_wifi`

## 2. 场景混光参考（Y 暖光 / W 白光）
当用户用自然语言描述氛围而非具体数值时，按以下比例映射：
- **夜灯 / 起夜 / 助眠**：`y=5, w=0`（或 2700K 5%）
- **暖光 / 放松 / 看电影**：`y=80, w=15`（或 3000K 80%）
- **阅读 / 日常办公**：`y=55, w=70`（或 4500K 85%）
- **白光 / 专注编码 / 绘图**：`y=15, w=85`（或 5800K 90%）

## 3. 安全与确认规则
- 亮度参数始终夹取在 `0..100`。
- 执行全部解绑遥控器或导入配置前先向用户确认。
- 若网络超时，直接告知用户设备离线或 IP 变更，不要反复重试。
