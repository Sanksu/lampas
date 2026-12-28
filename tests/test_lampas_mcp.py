#!/usr/bin/env python3
"""tests/test_lampas_mcp.py — integrations/lampas-mcp/lampas_mcp.py 宿主机回归测试"""
from __future__ import annotations

import importlib.util
import io
import json
import sys
from contextlib import redirect_stdout
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
MCP_PATH = ROOT / "integrations" / "lampas-mcp" / "lampas_mcp.py"

spec = importlib.util.spec_from_file_location("lampas_mcp", MCP_PATH)
assert spec and spec.loader
mcp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mcp)

g_pass = 0
g_fail = 0


def check(cond: bool, msg: str) -> None:
    global g_pass, g_fail
    if cond:
        g_pass += 1
        print(f"PASS  {msg}")
    else:
        g_fail += 1
        print(f"FAIL  {msg}")


def test_validate_base_url() -> None:
    check(mcp.validate_base_url("http://192.168.1.210/") == "http://192.168.1.210", "接受 http URL 并去掉尾斜杠")
    check(mcp.validate_base_url("https://lamp.local:8443") == "https://lamp.local:8443", "接受 https URL")
    for bad in ("file:///etc/passwd", "ftp://192.168.1.1", "192.168.1.1", "",
                "http://192.168.1.1?foo=1", "http://192.168.1.1#frag", "http://user:pass@192.168.1.1"):
        raised = False
        try:
            mcp.validate_base_url(bad)
        except ValueError:
            raised = True
        check(raised, f"拒绝非法 URL: {bad!r}")


def test_bool_validation_and_atomic_yw() -> None:
    # "false" 字符串必须拒绝，不能误判为真开灯
    raised = False
    try:
        mcp.call_tool("lamp_set_power", {"on": "false"})
    except ValueError:
        raised = True
    check(raised, "lamp_set_power 拒绝字符串 'false'")

    calls: list[tuple[str, str, float | None]] = []

    def fake_http(method: str, path: str, body=None, timeout=None):
        calls.append((method, path, timeout))
        if path == "/api/state":
            return {"lamp": [{"on": True, "pct": 10}, {"on": False, "pct": 0}], "allOn": True, "selected": 0, "swap": True}
        return {"lamp": [{"on": True, "pct": 50}, {"on": False, "pct": 0}], "allOn": True, "selected": 0, "swap": True}

    with mock.patch.object(mcp, "http_json", side_effect=fake_http):
        mcp.call_tool("lamp_set_yw", {"y": 0, "w": 50})
    check(calls == [("GET", "/api/state", None), ("POST", "/api/lamp?p0=50&p1=0", None)],
          f"lamp_set_yw 双路调光走原子接口并适配 swap（实际 {calls}）")

    calls.clear()
    with mock.patch.object(mcp, "http_json", side_effect=fake_http):
        mcp.call_tool("lamp_scan_wifi", {})
    check(len(calls) == 1 and calls[0][1] == "/api/scan" and (calls[0][2] or 0) >= 8.0,
          f"lamp_scan_wifi 放宽超时 >= 8s（实际 {calls}）")


def test_get_state_errors_and_handle_robustness() -> None:
    def fake_http(method: str, path: str, body=None, timeout=None):
        if path == "/api/state":
            return {"lamp": [{"on": False, "pct": 0}, {"on": False, "pct": 0}], "allOn": False, "selected": 0}
        if path == "/api/presets":
            raise RuntimeError("HTTP 500 boom")
        return {}

    with mock.patch.object(mcp, "http_json", side_effect=fake_http):
        st = mcp.call_tool("lamp_get_state", {})
    check("errors" in st and "presets" in st["errors"],
          f"lamp_get_state 透传子接口错误而非静默吞掉（实际 {st.get('errors')}）")

    def run_handle(req: dict) -> dict:
        buf = io.StringIO()
        with redirect_stdout(buf):
            mcp.handle(req)
        return json.loads(buf.getvalue())

    r1 = run_handle({"jsonrpc": "2.0", "id": 1, "method": "tools/list", "params": "bad"})
    check(r1.get("error", {}).get("code") == -32602, f"handle 对非对象 params 返回 -32602（实际 {r1}）")

    r2 = run_handle({"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {"name": "lamp_set_power", "arguments": [1, 2]}})
    check(r2.get("result", {}).get("isError") is True, f"handle 对非对象 arguments 返回 isError（实际 {r2}）")

    r3 = run_handle({"jsonrpc": "2.0", "id": 3, "method": "tools/call", "params": {"name": "lamp_set_options", "arguments": {"boot_style": "oops"}}})
    check(r3.get("result", {}).get("isError") is True, f"handle 捕获非法参数类型不崩溃（实际 {r3}）")

    r4 = run_handle({"jsonrpc": "2.0", "id": 4, "method": 123})
    check(r4.get("error", {}).get("code") == -32600, f"handle 对非字符串 method 返回 -32600（实际 {r4}）")


def test_round2_validation_and_limits() -> None:
    # _require_int 拒绝 bool / float / str / 越界
    for bad in (True, False, 1.5, "50", -1, 101):
        raised = False
        try:
            mcp._require_int(bad, "y", 0, 100)
        except ValueError:
            raised = True
        check(raised, f"_require_int 拒绝非法值: {bad!r}")

    # lamp_set_yw 拒绝 y 与 y_on 语义矛盾且不发 HTTP
    calls: list[tuple[str, str, dict | None]] = []

    def rec_http(method: str, path: str, body=None, timeout=None):
        calls.append((method, path, body))
        return {"ok": True}

    with mock.patch.object(mcp, "http_json", side_effect=rec_http):
        for bad_args in ({"y": 50, "y_on": False}, {"y": 0, "y_on": True}, {"w": 10, "w_on": False}):
            raised = False
            try:
                mcp.call_tool("lamp_set_yw", bad_args)
            except ValueError:
                raised = True
            check(raised, f"lamp_set_yw 拒绝矛盾参数 {bad_args}")
    check(calls == [], f"lamp_set_yw 参数矛盾时未发 HTTP 请求（实际 {calls}）")

    # lamp_set_options 原子前校验：后续字段非法时零 HTTP 请求，且拒绝纯空白 device_name
    with mock.patch.object(mcp, "http_json", side_effect=rec_http):
        for bad_opts in (
            {"swap": True, "oled_sleep_sec": 3},
            {"swap": True, "device_name": "   "},
            {"swap": True, "boot_mode": True},
        ):
            raised = False
            try:
                mcp.call_tool("lamp_set_options", bad_opts)
            except ValueError:
                raised = True
            check(raised, f"lamp_set_options 拒绝非法参数 {bad_opts}")
    check(calls == [], f"lamp_set_options 前置校验失败未发任何 HTTP 请求（实际 {calls}）")

    # lamp_remote_control(unbind)：None/省略允许全部解绑；"" 和 "0" 必须拒绝
    with mock.patch.object(mcp, "http_json", side_effect=rec_http):
        mcp.call_tool("lamp_remote_control", {"action": "unbind"})
        mcp.call_tool("lamp_remote_control", {"action": "unbind", "id": None})
        for bad_id in ("", "0", "00000000", "ZZZZ", "123456789"):
            raised = False
            try:
                mcp.call_tool("lamp_remote_control", {"action": "unbind", "id": bad_id})
            except ValueError:
                raised = True
            check(raised, f"lamp_remote_control(unbind) 拒绝非法 id={bad_id!r}")
    check(calls == [("POST", "/api/remote/unbind", None), ("POST", "/api/remote/unbind", None)],
          f"lamp_remote_control 仅在省略/None id 时执行全解绑（实际 {calls}）")

    # lamp_set_ha_mqtt clear_pass -> clearPass
    calls.clear()
    with mock.patch.object(mcp, "http_json", side_effect=rec_http):
        mcp.call_tool("lamp_set_ha_mqtt", {"enabled": True, "port": 1883, "clear_pass": True})
    check(calls == [("POST", "/api/ha", {"enabled": True, "port": 1883, "clearPass": True})],
          f"lamp_set_ha_mqtt 映射 clear_pass->clearPass（实际 {calls}）")

    # http_json 拒绝超过 MAX_HTTP_RESP_BYTES 的响应体
    class FakeResp:
        def __enter__(self):
            return self
        def __exit__(self, *args):
            return False
        def read(self, n):
            return b"x" * n

    with mock.patch.object(mcp.urllib.request, "urlopen", return_value=FakeResp()):
        raised = False
        try:
            mcp.http_json("GET", "/api/state")
        except RuntimeError:
            raised = True
        check(raised, "http_json 拒绝超过上限的响应体")


def main() -> int:
    print("=== lampas_mcp 宿主机测试 ===\n")
    test_validate_base_url()
    test_bool_validation_and_atomic_yw()
    test_get_state_errors_and_handle_robustness()
    test_round2_validation_and_limits()
    print(f"\n=== 结果: {g_pass} passed, {g_fail} failed ===")
    return 0 if g_fail == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
