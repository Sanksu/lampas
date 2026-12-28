#!/usr/bin/env python3
"""tests/run_tests.py — 在 PC 上编译并运行全部宿主机纯逻辑回归测试（无需硬件）

用法（仓库根目录）：
    python3 tests/run_tests.py

依赖：gcc（Linux/macOS 系统自带，Windows 使用 MinGW）与 Python 3.8+（标准库，零第三方依赖）。
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TESTS = Path(__file__).resolve().parent
MAIN = ROOT / "firmware" / "lamp-esp32c3" / "main"
COMMON = ROOT / "firmware" / "common"
CUBE_SRC = ROOT / "firmware" / "remote-nrf52840-cube" / "src"
KNOB_SRC = ROOT / "firmware" / "remote-ch592f-knob" / "src"
STUBS = TESTS / "stubs"
OUT = TESTS / "build"

EXT = ".exe" if os.name == "nt" else ""

# -I 顺序很重要：桩目录必须优先于真实 IDF 头文件
COMMON_CFLAGS = [
    "-std=gnu11",
    "-Wall",
    "-Wextra",
    "-Wno-unused-parameter",
    "-I",
    str(STUBS),
    "-I",
    str(MAIN),
    "-I",
    str(COMMON),
]

WIFI_SCENARIOS = [
    ("s1", "wifi_mgr/S1 配网成功→热点关闭→掉线后一直连不上"),
    ("s2", "wifi_mgr/S2 密码错误持续重试→恢复后连上"),
    ("s3", "wifi_mgr/S3 已连接时重新保存配置→真实掉线"),
    ("s4", "wifi_mgr/S4 一直连不上→清除配网→重新配网→掉线"),
    ("s5a", "wifi_mgr/S5a 连接中保存配置（连接中 disconnect 不产生事件）"),
    ("s5b", "wifi_mgr/S5b 连接中保存配置（连接中 disconnect 产生事件）"),
    ("s6", "wifi_mgr/S6 已连接时清除配网"),
    ("s7", "wifi_mgr/S7 重连退避 1/2/4/8/16/30/30 秒"),
    ("s8", "wifi_mgr/S8 连上后 1.5s 内掉线→AP 保持→重连后 1.5s 关闭"),
    ("s9", "wifi_mgr/S9 已连接时清除配网→重新配网→真实掉线"),
    ("s10", "wifi_mgr/S10 热点名校验（32 字节/33 字节/中文/0x7F/空串）"),
    ("s11", "wifi_mgr/S11 NVS 旧热点名不合法→回退默认"),
    ("s12", "wifi_mgr/S12 NVS 旧热点名合法→原样保留"),
    ("s13", "wifi_mgr/S13 离线关闭+未配网+正常上电→热点开、无临时定时器"),
    ("s14", "wifi_mgr/S14 离线开启+未配网+正常上电→热点关闭"),
    ("s15", "wifi_mgr/S15 离线开启+未配网+按住上电→临时热点 5 分钟后关"),
    ("s16", "wifi_mgr/S16 临时热点期间关闭离线→热点转常开"),
    ("s17", "wifi_mgr/S17 临时热点期间配网成功→1.5s 关热点→掉线 8 次重开"),
    ("s18", "wifi_mgr/S18 已配网+离线开启→上电行为照旧"),
    ("s19", "wifi_mgr/S19 已配网+离线开启+清除配网→热点关闭"),
    ("s20", "wifi_mgr/S20 热点关闭态改 AP 名→重开 AP 同步下发新 SSID"),
    ("s21", "wifi_mgr/S21 32 字节 STA SSID + 离线切回取消 reopen_ap_timer"),
    ("s22", "wifi_mgr/S22 启动静态 IP 校验 + 空 SSID 恢复 DHCP"),
]


def compile_target(
    gcc: str,
    name: str,
    sources: list[Path],
    extra_inc: list[Path] | None = None,
    libs: list[str] | None = None,
) -> Path | None:
    exe = OUT / f"{name}{EXT}"
    print(f"=== 编译 {name} ===")
    cmd = [gcc, *COMMON_CFLAGS]
    for inc in extra_inc or []:
        cmd.extend(["-I", str(inc)])
    cmd.extend(["-o", str(exe), *(str(s) for s in sources), *(libs or [])])

    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace")
    if proc.stdout:
        print(proc.stdout, end="")
    if proc.returncode != 0:
        print(f"COMPILE_FAILED ({name}, exit {proc.returncode})", file=sys.stderr)
        return None
    print("编译通过\n")
    return exe


def run_program(exe: Path, args: list[str], label: str) -> tuple[int, int]:
    print(f"=== 运行 {label} ===")
    proc = subprocess.run(
        [str(exe), *args],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    passed = 0
    failed = 0
    for line in proc.stdout.splitlines():
        print(line)
        if re.match(r"^PASS\s", line):
            passed += 1
        elif re.match(r"^FAIL\s", line):
            failed += 1
    if proc.returncode != 0 and failed == 0:
        print(f"FAIL  {label} 进程异常退出（exit {proc.returncode}）")
        failed += 1
    print()
    return passed, failed


def main() -> int:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    if hasattr(sys.stderr, "reconfigure"):
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")

    gcc = shutil.which("gcc")
    if not gcc:
        print("未找到 gcc（Linux/macOS 请安装 gcc，Windows 请安装 MinGW）", file=sys.stderr)
        return 1

    OUT.mkdir(parents=True, exist_ok=True)
    total_pass = 0
    total_fail = 0

    def run_suite(
        name: str,
        label: str,
        sources: list[Path],
        extra_inc: list[Path] | None = None,
        libs: list[str] | None = None,
        scenarios: list[tuple[str, str]] | None = None,
    ) -> None:
        nonlocal total_pass, total_fail
        exe = compile_target(gcc, name, sources, extra_inc=extra_inc, libs=libs)
        if exe is None:
            total_fail += 1
            return
        if scenarios:
            for sid, slabel in scenarios:
                p, f = run_program(exe, [sid], slabel)
                total_pass += p
                total_fail += f
        else:
            p, f = run_program(exe, [], label)
            total_pass += p
            total_fail += f

    # 1) app_state
    run_suite(
        "test_app_state",
        "app_state",
        [MAIN / "app_state.c", TESTS / "test_app_state.c", STUBS / "stubs.c"],
    )

    # 2) wifi_mgr（文件级静态状态不随 init 重置，每个场景独立进程）
    run_suite(
        "test_wifi_mgr",
        "wifi_mgr",
        [MAIN / "wifi_mgr.c", TESTS / "test_wifi_mgr.c", STUBS / "stubs.c", STUBS / "wifi_stubs.c"],
        scenarios=WIFI_SCENARIOS,
    )

    # 3) dns_answer
    run_suite(
        "test_dns_answer",
        "dns_answer",
        [MAIN / "dns_answer.c", TESTS / "test_dns_answer.c"],
    )

    # 4) anim
    run_suite(
        "test_anim",
        "anim",
        [MAIN / "anim.c", TESTS / "test_anim.c"],
        libs=["-lm"],
    )

    # 5) oled_ui
    run_suite(
        "test_oled_ui",
        "oled_ui",
        [MAIN / "anim.c", MAIN / "font6x8.c", MAIN / "oled_fb.c", MAIN / "oled_ui.c", TESTS / "test_oled_ui.c"],
        libs=["-lm"],
    )

    # 6) ble_remote_proto
    run_suite(
        "test_ble_remote",
        "ble_remote_proto",
        [COMMON / "ble_remote_proto.c", TESTS / "test_ble_remote.c"],
    )

    # 7) ha_mqtt_proto
    run_suite(
        "test_ha_mqtt",
        "ha_mqtt_proto",
        [MAIN / "ha_mqtt_proto.c", TESTS / "test_ha_mqtt.c"],
    )

    # 8) cube_gesture
    run_suite(
        "test_cube_gesture",
        "cube_gesture",
        [CUBE_SRC / "cube_gesture.c", TESTS / "test_cube_gesture.c"],
        extra_inc=[CUBE_SRC],
        libs=["-lm"],
    )

    # 9) knob_logic
    run_suite(
        "test_knob_logic",
        "knob_logic",
        [KNOB_SRC / "knob_logic.c", TESTS / "test_knob_logic.c"],
        extra_inc=[KNOB_SRC],
    )

    # 10) dim_ctrl
    run_suite(
        "test_dim_ctrl",
        "dim_ctrl",
        [MAIN / "dim_ctrl.c", TESTS / "test_dim_ctrl.c"],
        libs=["-lm"],
    )

    # 11) ec11（文件级静态状态与定时器，每个场景独立进程）
    run_suite(
        "test_ec11",
        "ec11",
        [MAIN / "ec11.c", TESTS / "test_ec11.c", STUBS / "stubs.c", STUBS / "gpio_stubs.c"],
        scenarios=[
            ("normal", "ec11/常规正交解码、弹跳与长短按"),
            ("boot", "ec11/上电初始相位与按住上电防误触"),
        ],
    )

    # 12) ota_validate
    run_suite(
        "test_ota_validate",
        "ota_validate",
        [MAIN / "ota_validate.c", TESTS / "test_ota_validate.c"],
    )

    # 13) lampas_mcp (Python)
    print("=== 运行 lampas_mcp ===")
    mcp_proc = subprocess.run(
        [sys.executable, str(TESTS / "test_lampas_mcp.py")],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    for line in mcp_proc.stdout.splitlines():
        print(line)
        if re.match(r"^PASS\s", line):
            total_pass += 1
        elif re.match(r"^FAIL\s", line):
            total_fail += 1
    if mcp_proc.returncode != 0:
        total_fail += 1
    print()

    print(f"=== 结果: {total_pass} passed, {total_fail} failed ===")
    return 0 if total_fail == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
