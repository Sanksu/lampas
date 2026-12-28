#!/usr/bin/env python3
"""
lampas_mcp.py — ESP32-C3 Lampas 本地控制 MCP Server（stdio / JSON-RPC 2.0）
基于 Python 3.8+ 标准库实现，通过局域网 HTTP API 对接 Lampas 台灯。

环境变量：
  LAMPAS_URL  设备地址，默认 http://192.168.1.210
"""
from __future__ import annotations

import json
import os
import re
import sys
import urllib.error
import urllib.parse
import urllib.request

BASE_URL = os.environ.get("LAMPAS_URL", "http://192.168.1.210").rstrip("/")
TIMEOUT = 4.0
SCAN_TIMEOUT = 10.0
MAX_HTTP_RESP_BYTES = 65536
SUPPORTED_PROTOCOLS = ("2024-11-05", "2025-03-26")
HEX_ID_RE = re.compile(r"^[0-9A-Fa-f]{1,8}$")


def validate_base_url(url: str) -> str:
    parsed = urllib.parse.urlparse(url)
    if parsed.scheme not in ("http", "https") or not parsed.netloc:
        raise ValueError(f"LAMPAS_URL 须为 http:// 或 https:// 地址，当前: {url!r}")
    if parsed.query or parsed.fragment or parsed.username is not None or parsed.password is not None:
        raise ValueError(f"LAMPAS_URL 不得包含 query/fragment/userinfo，当前: {url!r}")
    return url.rstrip("/")


def _require_bool(val, field: str) -> bool:
    if not isinstance(val, bool):
        raise ValueError(f"{field} 必须为布尔值（true/false）")
    return val


def _require_int(val, field: str, lo: int, hi: int) -> int:
    if isinstance(val, bool) or not isinstance(val, int):
        raise ValueError(f"{field} 必须为整数")
    if val < lo or val > hi:
        raise ValueError(f"{field} 必须在 {lo}..{hi} 范围内")
    return val


def _require_str(val, field: str, min_len: int = 0, max_len: int | None = None) -> str:
    if not isinstance(val, str):
        raise ValueError(f"{field} 必须为字符串")
    if len(val) < min_len:
        raise ValueError(f"{field} 长度不能小于 {min_len}")
    if max_len is not None and len(val) > max_len:
        raise ValueError(f"{field} 长度不能超过 {max_len}")
    return val

TOOLS = [
    {
        "name": "lamp_get_state",
        "description": "读取 Lampas 完整状态：总开关、Y(暖光)/W(白光)亮度、选中通道（Y/W/BOTH）、设备名与热点名、OLED 与上电选项、场景预设、无线遥控、HA MQTT 及网络只读摘要。",
        "inputSchema": {"type": "object", "properties": {}, "additionalProperties": False},
    },
    {
        "name": "lamp_set_power",
        "description": "打开或关闭 Lampas 总开关。",
        "inputSchema": {
            "type": "object",
            "properties": {"on": {"type": "boolean", "description": "true=开灯，false=关灯"}},
            "required": ["on"],
            "additionalProperties": False,
        },
    },
    {
        "name": "lamp_set_yw",
        "description": "设置暖光 (Y) / 白光 (W) 的亮度百分比（0..100）或单路开关，自动适配通道调换设置。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "y": {"type": "integer", "minimum": 0, "maximum": 100, "description": "暖光 Y 亮度 0..100"},
                "w": {"type": "integer", "minimum": 0, "maximum": 100, "description": "白光 W 亮度 0..100"},
                "y_on": {"type": "boolean", "description": "暖光 Y 单路开关（开时恢复上次亮度记忆）"},
                "w_on": {"type": "boolean", "description": "白光 W 单路开关（开时恢复上次亮度记忆）"},
            },
            "additionalProperties": False,
        },
    },
    {
        "name": "lamp_select_channel",
        "description": "切换板载编码器与 OLED 当前选中的通道（Y 暖光 / W 白光 / BOTH 双路同步）。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "channel": {"type": "string", "enum": ["Y", "W", "BOTH"], "description": "目标通道：Y、W 或 BOTH"},
            },
            "required": ["channel"],
            "additionalProperties": False,
        },
    },
    {
        "name": "lamp_apply_preset",
        "description": "按名称应用设备已保存的场景预设（如 夜灯 / 暖光 / 阅读 / 白光）。",
        "inputSchema": {
            "type": "object",
            "properties": {"name": {"type": "string", "description": "预设名称"}},
            "required": ["name"],
            "additionalProperties": False,
        },
    },
    {
        "name": "lamp_save_presets",
        "description": "覆盖保存设备的场景预设列表（最多 8 组，持久化到 NVS）。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "presets": {
                    "type": "array",
                    "maxItems": 8,
                    "items": {
                        "type": "object",
                        "properties": {
                            "name": {"type": "string", "minLength": 1, "maxLength": 23},
                            "y": {"type": "integer", "minimum": 0, "maximum": 100},
                            "w": {"type": "integer", "minimum": 0, "maximum": 100},
                        },
                        "required": ["name", "y", "w"],
                        "additionalProperties": False,
                    },
                }
            },
            "required": ["presets"],
            "additionalProperties": False,
        },
    },
    {
        "name": "lamp_set_options",
        "description": "修改设备选项（仅更新传入字段，立即保存至 NVS）。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "swap": {"type": "boolean", "description": "是否调换 Y / W 通道位置"},
                "oled_flip": {"type": "boolean", "description": "OLED 屏幕 180° 翻转"},
                "boot_style": {
                    "type": "integer",
                    "enum": [0, 1, 2],
                    "description": "OLED 开屏动画（0=极简光束，1=反色胶囊，2=翻牌光束；修改后实时预览）",
                },
                "oled_sleep_sec": {
                    "type": "integer",
                    "minimum": 0,
                    "maximum": 3600,
                    "description": "自动熄屏时间（秒）：0=常亮，或 5..3600（默认 15）",
                },
                "boot_mode": {
                    "type": "integer",
                    "enum": [0, 1, 2],
                    "description": "上电行为：0=恢复上次，1=自动全开，2=默认全关",
                },
                "device_name": {
                    "type": "string",
                    "minLength": 1,
                    "maxLength": 21,
                    "description": "设备名（可打印 ASCII，最多 21 字符）",
                },
                "ap_name": {
                    "type": "string",
                    "maxLength": 32,
                    "description": "热点 SSID（可打印 ASCII，最多 32 字节；空串恢复默认）",
                },
                "offline": {
                    "type": "boolean",
                    "description": "离线使用模式（true=未配网时关闭热点与呼吸提示）",
                },
            },
            "additionalProperties": False,
        },
    },
    {
        "name": "lamp_remote_control",
        "description": "管理 BLE 无线遥控器（最多 4 台）：开启 30 秒配对窗口、精准解绑单台或全部设备、修改动作映射。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {
                    "type": "string",
                    "enum": ["pair", "unbind", "set_config"],
                    "description": "pair=开启30s配对，unbind=解绑（传 id 解绑单台，省略则全部解绑），set_config=更新动作映射",
                },
                "id": {
                    "type": "string",
                    "description": "8 位十六进制设备 ID（如 A1B2C3D4），仅 action=unbind 时可选",
                },
                "config": {
                    "type": "object",
                    "description": "动作映射对象，仅 action=set_config 时使用",
                    "properties": {
                        "flip": {"type": "integer", "enum": [0, 1], "description": "翻面：0=禁用，1=正面开/倒扣关"},
                        "flatRot": {"type": "integer", "enum": [0, 1, 2, 3, 4], "description": "平放旋转：0=禁用 1=调选中路 2=调总亮 3=调色温 4=切预设"},
                        "tiltRot": {"type": "integer", "enum": [0, 1, 2, 3, 4], "description": "倾斜旋转：同上"},
                        "doubleTap": {"type": "integer", "enum": [0, 1, 2, 3, 4], "description": "掀边：0=禁用 1=切单路 2=切预设 3=翻转总开关 4=切单双路"},
                        "tripleTap": {"type": "integer", "enum": [0, 1, 2, 3, 4], "description": "双击按键：同上"},
                        "btnClick": {"type": "integer", "enum": [0, 1, 2, 3, 4], "description": "短按按键：同上"},
                        "edgePreset": {"type": "integer", "enum": [0, 1], "description": "4窄边立放直达预设：0=禁用，1=启用"},
                    },
                    "additionalProperties": False,
                },
            },
            "required": ["action"],
            "additionalProperties": False,
        },
    },
    {
        "name": "lamp_set_ha_mqtt",
        "description": "配置 Home Assistant 本地 MQTT 自动发现参数（仅更新传入字段）。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "enabled": {"type": "boolean", "description": "是否启用 HA MQTT Discovery"},
                "host": {"type": "string", "description": "MQTT Broker IP 或主机名"},
                "port": {"type": "integer", "minimum": 1, "maximum": 65535, "description": "MQTT 端口（默认 1883）"},
                "user": {"type": "string", "description": "MQTT 用户名"},
                "pass": {"type": "string", "description": "MQTT 密码（留空则保留原密码）"},
                "clear_pass": {"type": "boolean", "description": "设为 true 时清空已保存的 MQTT 密码（切回匿名 Broker）"},
                "prefix": {"type": "string", "description": "HA Discovery 前缀（默认 homeassistant）"},
            },
            "additionalProperties": False,
        },
    },
    {
        "name": "lamp_config_backup",
        "description": "导出或导入 Lampas 完整 JSON 配置（设备名、选项、预设、已绑定遥控器与映射）。",
        "inputSchema": {
            "type": "object",
            "properties": {
                "action": {"type": "string", "enum": ["export", "import"], "description": "export=导出 JSON，import=导入 JSON"},
                "config": {"type": "object", "description": "导入的配置对象（仅 action=import 时必填）"},
            },
            "required": ["action"],
            "additionalProperties": False,
        },
    },
    {
        "name": "lamp_scan_wifi",
        "description": "扫描台灯周边可用 Wi-Fi 列表（只读）。",
        "inputSchema": {"type": "object", "properties": {}, "additionalProperties": False},
    },
]


def http_json(method: str, path: str, body=None, timeout: float | None = None):
    url = validate_base_url(BASE_URL) + path
    data = None
    headers = {}
    if body is not None:
        data = json.dumps(body, ensure_ascii=False).encode("utf-8")
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=TIMEOUT if timeout is None else timeout) as resp:
            raw = resp.read(MAX_HTTP_RESP_BYTES + 1)
            if len(raw) > MAX_HTTP_RESP_BYTES:
                raise RuntimeError(f"响应体超过 {MAX_HTTP_RESP_BYTES} 字节上限")
            return json.loads(raw.decode("utf-8"))
    except urllib.error.HTTPError as exc:
        detail = ""
        try:
            detail = exc.read().decode("utf-8", errors="replace").strip()
        except Exception:
            pass
        msg = f"HTTP {exc.code} {exc.reason}"
        if detail:
            msg = f"{msg}: {detail}"
        raise RuntimeError(msg) from exc


def format_state(st: dict) -> dict:
    swap = bool(st.get("swap", False))
    lamps = st.get("lamp", [{"pct": 0, "on": False}, {"pct": 0, "on": False}])
    y_lamp = lamps[1] if swap else lamps[0]
    w_lamp = lamps[0] if swap else lamps[1]
    sel_idx = int(st.get("selected", 0))
    if sel_idx == 2:
        sel_ch = "BOTH"
    elif sel_idx == 0:
        sel_ch = "W" if swap else "Y"
    else:
        sel_ch = "Y" if swap else "W"
    return {
        "allOn": bool(st.get("allOn", False)),
        "selected": sel_ch,
        "y": {"on": bool(y_lamp.get("on")), "pct": int(y_lamp.get("pct", 0))},
        "w": {"on": bool(w_lamp.get("on")), "pct": int(w_lamp.get("pct", 0))},
        "options": {
            "swap": swap,
            "oled_flip": bool(st.get("oledFlip", False)),
            "boot_style": int(st.get("bootStyle", 0)),
            "oled_sleep_sec": int(st.get("oledSleep", 15)),
        },
        "ap": st.get("ap", ""),
        "ip": st.get("ip", ""),
        "sta": bool(st.get("sta", False)),
    }


def call_tool(name: str, args: dict):
    if name == "lamp_get_state":
        st = format_state(http_json("GET", "/api/state"))
        errors = {}
        for key, path in (
            ("presets", "/api/presets"),
            ("boot", "/api/boot"),
            ("name", "/api/name"),
            ("remote", "/api/remote"),
            ("ha", "/api/ha"),
            ("net", "/api/net"),
        ):
            try:
                val = http_json("GET", path)
                if key == "boot" and isinstance(val, dict):
                    st["options"]["boot_mode"] = val.get("mode", 0)
                elif key == "name" and isinstance(val, dict):
                    st["options"]["device_name"] = val.get("device", "")
                    st["options"]["ap_name"] = val.get("ap", "")
                    st["apOn"] = bool(val.get("apOn", False))
                elif key == "net" and isinstance(val, dict):
                    st["options"]["offline"] = bool(val.get("offline", False))
                    st["net"] = {
                        "ssid": val.get("ssid", ""),
                        "useStatic": bool(val.get("useStatic", False)),
                        "sta": bool(val.get("sta", False)),
                        "ip": val.get("ip", ""),
                    }
                else:
                    st[key] = val
            except Exception as exc:
                errors[key] = str(exc)
        if errors:
            st["errors"] = errors
        return st

    if name == "lamp_set_power":
        on = 1 if _require_bool(args.get("on"), "on") else 0
        return format_state(http_json("POST", f"/api/master?on={on}"))

    if name == "lamp_set_yw":
        has_y = "y" in args and args["y"] is not None
        has_w = "w" in args and args["w"] is not None
        has_y_on = "y_on" in args and args["y_on"] is not None
        has_w_on = "w_on" in args and args["w_on"] is not None
        if not (has_y or has_w or has_y_on or has_w_on):
            raise ValueError("请至少传入 y、w、y_on 或 w_on 之一")

        if has_y:
            y_val = _require_int(args["y"], "y", 0, 100)
        if has_w:
            w_val = _require_int(args["w"], "w", 0, 100)
        if has_y_on:
            y_on = _require_bool(args["y_on"], "y_on")
        if has_w_on:
            w_on = _require_bool(args["w_on"], "w_on")
        if has_y and has_y_on and ((y_val > 0 and not y_on) or (y_val == 0 and y_on)):
            raise ValueError("y 与 y_on 语义矛盾")
        if has_w and has_w_on and ((w_val > 0 and not w_on) or (w_val == 0 and w_on)):
            raise ValueError("w 与 w_on 语义矛盾")

        cur = http_json("GET", "/api/state")
        swap = bool(cur.get("swap", False))
        # 同时设双路亮度且不涉及单路开关时走原子端点，防止瞬间 (0,0) 触发关灯渐灭闪烁
        if has_y and has_w and not has_y_on and not has_w_on:
            p0, p1 = (w_val, y_val) if swap else (y_val, w_val)
            return format_state(http_json("POST", f"/api/lamp?p0={p0}&p1={p1}"))

        y_idx, w_idx = (1, 0) if swap else (0, 1)
        st = cur
        if has_y or has_y_on:
            q = [f"idx={y_idx}"]
            if has_y:
                q.append(f"pct={y_val}")
            if has_y_on:
                q.append(f"on={1 if y_on else 0}")
            st = http_json("POST", "/api/lamp?" + "&".join(q))
        if has_w or has_w_on:
            q = [f"idx={w_idx}"]
            if has_w:
                q.append(f"pct={w_val}")
            if has_w_on:
                q.append(f"on={1 if w_on else 0}")
            st = http_json("POST", "/api/lamp?" + "&".join(q))
        return format_state(st)

    if name == "lamp_select_channel":
        ch = _require_str(args.get("channel"), "channel", 1, 8).upper()
        if ch not in ("Y", "W", "BOTH"):
            raise ValueError("channel 必须是 'Y'、'W' 或 'BOTH'")
        if ch == "BOTH":
            idx = 2
        else:
            cur = http_json("GET", "/api/state")
            swap = bool(cur.get("swap", False))
            idx = (1 if swap else 0) if ch == "Y" else (0 if swap else 1)
        return format_state(http_json("POST", f"/api/select?idx={idx}"))

    if name == "lamp_apply_preset":
        target = str(args.get("name", "")).strip()
        presets = http_json("GET", "/api/presets")
        match = next((p for p in presets if p.get("name") == target), None)
        if not match:
            avail = [p.get("name", "") for p in presets]
            raise ValueError(f"未找到预设 '{target}'，可用预设: {avail}")
        return call_tool("lamp_set_yw", {"y": match["y"], "w": match["w"]})

    if name == "lamp_save_presets":
        items = args.get("presets")
        if not isinstance(items, list) or len(items) > 8:
            raise ValueError("presets 须为长度 <= 8 的数组")
        saved = http_json("POST", "/api/presets", body=items)
        return {"saved": saved}

    if name == "lamp_set_options":
        # 先完成全字段严格校验再逐项下发，杜绝半生效
        swap_v = _require_bool(args["swap"], "swap") if "swap" in args else None
        flip_v = _require_bool(args["oled_flip"], "oled_flip") if "oled_flip" in args else None
        bstyle_v = _require_int(args["boot_style"], "boot_style", 0, 2) if "boot_style" in args else None
        osleep_v = None
        if "oled_sleep_sec" in args:
            osleep_v = _require_int(args["oled_sleep_sec"], "oled_sleep_sec", 0, 3600)
            if osleep_v != 0 and osleep_v < 5:
                raise ValueError("oled_sleep_sec 必须为 0（常亮）或 5..3600")
        bmode_v = _require_int(args["boot_mode"], "boot_mode", 0, 2) if "boot_mode" in args else None
        name_payload = {}
        if "device_name" in args:
            dn = _require_str(args["device_name"], "device_name", 1, 21)
            if not dn.strip():
                raise ValueError("device_name 不能为空白")
            name_payload["device"] = dn
        if "ap_name" in args:
            apn = _require_str(args["ap_name"], "ap_name", 0, 32)
            name_payload["ap"] = apn
        off_v = _require_bool(args["offline"], "offline") if "offline" in args else None

        applied = {}
        if swap_v is not None:
            http_json("POST", f"/api/swap?swap={1 if swap_v else 0}")
            applied["swap"] = swap_v
        if flip_v is not None:
            http_json("POST", f"/api/oled/flip?flip={1 if flip_v else 0}")
            applied["oled_flip"] = flip_v
        if bstyle_v is not None:
            http_json("POST", f"/api/oled/boot?style={bstyle_v}")
            applied["boot_style"] = bstyle_v
        if osleep_v is not None:
            http_json("POST", f"/api/oled/sleep?sec={osleep_v}")
            applied["oled_sleep_sec"] = osleep_v
        if bmode_v is not None:
            http_json("POST", f"/api/boot?mode={bmode_v}")
            applied["boot_mode"] = bmode_v
        if name_payload:
            http_json("POST", "/api/name", body=name_payload)
            if "device" in name_payload:
                applied["device_name"] = name_payload["device"]
            if "ap" in name_payload:
                applied["ap_name"] = name_payload["ap"]
        if off_v is not None:
            http_json("POST", "/api/net", body={"offline": off_v})
            applied["offline"] = off_v
        if not applied:
            raise ValueError("请至少传入一个要修改的选项字段")
        res = format_state(http_json("GET", "/api/state"))
        res["applied"] = applied
        return res

    if name == "lamp_remote_control":
        act = args.get("action")
        if act == "pair":
            return http_json("POST", "/api/remote/pair")
        if act == "unbind":
            if "id" not in args or args["id"] is None:
                return http_json("POST", "/api/remote/unbind")
            rid = _require_str(args["id"], "id", 1, 8)
            if not HEX_ID_RE.match(rid) or int(rid, 16) == 0:
                raise ValueError("id 须为非零 1~8 位十六进制设备 ID")
            qs = urllib.parse.urlencode({"id": rid.upper()})
            return http_json("POST", f"/api/remote/unbind?{qs}")
        if act == "set_config":
            cfg = args.get("config")
            if not isinstance(cfg, dict) or not cfg:
                raise ValueError("set_config 须提供非空 config 对象")
            return http_json("POST", "/api/remote/config", body=cfg)
        raise ValueError("action 必须为 'pair'、'unbind' 或 'set_config'")

    if name == "lamp_set_ha_mqtt":
        payload = {k: args[k] for k in ("enabled", "host", "port", "user", "pass", "prefix") if k in args}
        if "enabled" in payload:
            payload["enabled"] = _require_bool(payload["enabled"], "enabled")
        if "port" in payload:
            payload["port"] = _require_int(payload["port"], "port", 1, 65535)
        if "clear_pass" in args:
            payload["clearPass"] = _require_bool(args["clear_pass"], "clear_pass")
        if not payload:
            raise ValueError("请至少传入一个 HA MQTT 配置字段")
        return http_json("POST", "/api/ha", body=payload)

    if name == "lamp_config_backup":
        act = args.get("action")
        if act == "export":
            return http_json("GET", "/api/config/export")
        if act == "import":
            cfg = args.get("config")
            if not isinstance(cfg, dict) or not cfg:
                raise ValueError("import 须提供非空 config 对象")
            return http_json("POST", "/api/config/import", body=cfg)
        raise ValueError("action 必须为 'export' 或 'import'")

    if name == "lamp_scan_wifi":
        return {"aps": http_json("GET", "/api/scan", timeout=SCAN_TIMEOUT)}

    raise ValueError(f"Unknown tool: {name}")


def send(obj: dict):
    sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
    sys.stdout.flush()


def handle(req: dict):
    req_id = req.get("id")
    method = req.get("method")
    if not isinstance(method, str):
        if req_id is not None:
            send({"jsonrpc": "2.0", "id": req_id, "error": {"code": -32600, "message": "Invalid Request: method must be string"}})
        return
    raw_params = req.get("params")
    if raw_params is None:
        params = {}
    elif isinstance(raw_params, dict):
        params = raw_params
    else:
        if req_id is not None:
            send({"jsonrpc": "2.0", "id": req_id, "error": {"code": -32602, "message": "Invalid params: expect object"}})
        return

    if method == "initialize":
        client_ver = params.get("protocolVersion")
        proto_ver = client_ver if client_ver in SUPPORTED_PROTOCOLS else SUPPORTED_PROTOCOLS[-1]
        send({
            "jsonrpc": "2.0",
            "id": req_id,
            "result": {
                "protocolVersion": proto_ver,
                "capabilities": {"tools": {}},
                "serverInfo": {"name": "lampas-mcp", "version": "1.2.0"},
            },
        })
        return

    if method == "ping":
        send({"jsonrpc": "2.0", "id": req_id, "result": {}})
        return

    if method.startswith("notifications/"):
        return

    if method == "tools/list":
        send({"jsonrpc": "2.0", "id": req_id, "result": {"tools": TOOLS}})
        return

    if method == "tools/call":
        tname = params.get("name", "")
        raw_args = params.get("arguments")
        if raw_args is None:
            targs = {}
        elif isinstance(raw_args, dict):
            targs = raw_args
        else:
            send({
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": "Lampas 调用失败: arguments 必须为对象"}],
                    "isError": True,
                },
            })
            return
        try:
            res = call_tool(tname, targs)
            send({
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": json.dumps(res, ensure_ascii=False)}],
                    "isError": False,
                },
            })
        except Exception as exc:
            send({
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": f"Lampas 调用失败: {exc}"}],
                    "isError": True,
                },
            })
        return

    if req_id is not None:
        send({
            "jsonrpc": "2.0",
            "id": req_id,
            "error": {"code": -32601, "message": f"Method not found: {method}"},
        })


def main():
    if hasattr(sys.stdin, "reconfigure"):
        sys.stdin.reconfigure(encoding="utf-8", errors="replace")
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")

    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            req = json.loads(line)
        except json.JSONDecodeError as exc:
            send({"jsonrpc": "2.0", "id": None, "error": {"code": -32700, "message": f"Parse error: {exc}"}})
            continue
        if not isinstance(req, dict):
            send({"jsonrpc": "2.0", "id": None, "error": {"code": -32600, "message": "Invalid Request"}})
            continue
        handle(req)


if __name__ == "__main__":
    main()
