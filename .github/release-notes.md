## ⚠️ 默认热点密码是公开的

这个 Release 的固件使用仓库里的默认占位密码（`CONFIG_LAMP_AP_PASSWORD`）编译。刷入后，
附近任何人都能连上设备热点，控制灯、修改 WiFi 设置。

热点密码在编译时写进固件，刷这个包无法单独修改。需要换密码时，请克隆仓库，
按 README「AP 密码」一节把密码换成自己的，再重新编译。

## 固件文件

| 文件 | 烧录方式 | 说明 |
|---|---|---|
| `esp32c3-full.bin` | `esptool` 烧录偏移 `0x0` | 整包固件（已包含 bootloader、分区表和应用固件，适合首次刷机/救砖） |
| `esp32c3-ota.bin` | Web 界面 **「设置 → 固件更新（OTA）」** | 纯应用镜像（供已刷入本仓库双槽分区表的设备在线升级） |

## 烧录

```bash
esptool.py --chip esp32c3 -p <串口> write_flash 0x0 esp32c3-full.bin
```

烧录后串口波特率 115200。首次使用和配网步骤见 README。

## 说明

- 目标芯片 ESP32-C3，4 MB flash
- 使用 ESP-IDF v5.4.1 构建
