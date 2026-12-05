#!/usr/bin/env python3
"""tools/gzip_web.py — 将 firmware/lamp-esp32c3/main/web 下的前端源文件压缩为 .gz

用法（仓库根目录）：
    python3 tools/gzip_web.py
"""
from __future__ import annotations

import gzip
import sys
from pathlib import Path

WEB_FILES = ("index.html", "app.js", "style.css")


def main() -> int:
    proj = Path(__file__).resolve().parent.parent
    web_dir = proj / "firmware" / "lamp-esp32c3" / "main" / "web"

    missing = 0
    for name in WEB_FILES:
        src = web_dir / name
        dst = web_dir / f"{name}.gz"
        if not src.is_file():
            print(f"警告: 缺文件 {src}", file=sys.stderr)
            missing += 1
            continue

        raw = src.read_bytes()
        with dst.open("wb") as f:
            with gzip.GzipFile(filename="", mode="wb", compresslevel=9, fileobj=f, mtime=0) as gz:
                gz.write(raw)

        print(f"{name}: {len(raw)} -> {dst.stat().st_size} bytes")

    return 1 if missing else 0


if __name__ == "__main__":
    raise SystemExit(main())
