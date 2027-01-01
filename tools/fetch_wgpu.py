#!/usr/bin/env python3
"""Fetch and cache prebuilt gfx-rs/wgpu-native C SDK (headers + shared/static libs).

Pure Python stdlib (no third-party packages). Supports Windows (x64 GNU/MSVC),
Linux (x64 / arm64), and macOS (arm64 / x64).

Usage:
  python3 tools/fetch_wgpu.py [--version v29.0.1.1] [--dest build/wgpu] [--target ...]
"""

from __future__ import annotations

import argparse
import os
import platform
import shutil
import sys
import urllib.request
import zipfile
from pathlib import Path

DEFAULT_VERSION = "v29.0.1.1"
RELEASE_URL_TMPL = (
    "https://github.com/gfx-rs/wgpu-native/releases/download/{version}/"
    "wgpu-{target}-release.zip"
)


def detect_target() -> str:
    sys_name = platform.system().lower()
    mach = platform.machine().lower()
    is_arm64 = mach in ("arm64", "aarch64")
    if sys_name == "windows":
        if is_arm64:
            return "windows-aarch64-msvc"
        return "windows-x86_64-gnu"
    if sys_name == "darwin":
        return "macos-aarch64" if is_arm64 else "macos-x86_64"
    if sys_name == "linux":
        return "linux-aarch64" if is_arm64 else "linux-x86_64"
    raise SystemExit(f"Unsupported host platform for wgpu-native: {sys_name} / {mach}")


def main() -> int:
    parser = argparse.ArgumentParser(description="Fetch and cache wgpu-native C SDK")
    parser.add_argument("--version", default=os.environ.get("WGPU_NATIVE_VERSION", DEFAULT_VERSION))
    parser.add_argument("--dest", default="build/wgpu")
    parser.add_argument("--target", default=os.environ.get("WGPU_NATIVE_TARGET", ""))
    parser.add_argument("--force", action="store_true")
    args = parser.parse_args()

    target = args.target or detect_target()
    dest = Path(args.dest).resolve()
    sentinel = dest / ".wgpu-sdk-ready"
    stamp = f"{args.version}:{target}"

    hdr_wgpu = dest / "include" / "webgpu" / "wgpu.h"
    hdr_webgpu = dest / "include" / "webgpu" / "webgpu.h"
    if not args.force and sentinel.is_file() and hdr_wgpu.is_file() and hdr_webgpu.is_file():
        if sentinel.read_text(encoding="utf-8").strip() == stamp:
            print(f"wgpu-native {stamp} already cached at {dest}")
            return 0

    dest.mkdir(parents=True, exist_ok=True)
    url = RELEASE_URL_TMPL.format(version=args.version, target=target)
    zip_path = dest / f"wgpu-{target}-release.zip"

    if args.force or not zip_path.is_file():
        print(f"Downloading {url} ...")
        req = urllib.request.Request(url, headers={"User-Agent": "CleverFlash-Build/1.1"})
        tmp_path = zip_path.with_suffix(".zip.part")
        with urllib.request.urlopen(req, timeout=120) as resp, tmp_path.open("wb") as out:
            shutil.copyfileobj(resp, out)
        tmp_path.replace(zip_path)

    print(f"Extracting {zip_path.name} -> {dest} ...")
    with zipfile.ZipFile(zip_path, "r") as zf:
        zf.extractall(dest)

    # Preserve execute bits on shared libraries on POSIX
    for lib_dir in (dest / "lib",):
        if lib_dir.is_dir():
            for p in lib_dir.iterdir():
                if p.suffix in (".so", ".dylib"):
                    try:
                        p.chmod(0o755)
                    except OSError:
                        pass

    if not hdr_webgpu.is_file() or not hdr_wgpu.is_file():
        raise SystemExit(f"wgpu-native headers missing after extraction in {dest}")

    sentinel.write_text(stamp + "\n", encoding="utf-8")
    print(f"wgpu-native {stamp} ready at {dest}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
