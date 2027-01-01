#!/usr/bin/env python3
"""
Package the CleverFlash MV3 Chrome Extension into:
  - build/extension/                    (ready for Chrome -> Load unpacked)
  - dist/CleverFlash-chrome-extension.zip (ready for release upload / Chrome Web Store)
"""
import argparse
import pathlib
import shutil
import sys
import zipfile


def main() -> int:
    ap = argparse.ArgumentParser(description="Package CleverFlash Chrome Extension")
    ap.add_argument("--root", default=".", help="Repository root directory")
    ap.add_argument("--wasm", default="dist/clever_flash.wasm", help="Path to built clever_flash.wasm")
    ap.add_argument("--out-dir", default="build/extension", help="Unpacked extension output directory")
    ap.add_argument("--out-zip", default="dist/CleverFlash-chrome-extension.zip", help="Output zip path")
    args = ap.parse_args()

    root = pathlib.Path(args.root).resolve()
    ext_src = root / "extension"
    wasm_path = (root / args.wasm) if not pathlib.Path(args.wasm).is_absolute() else pathlib.Path(args.wasm)
    out_dir = (root / args.out_dir) if not pathlib.Path(args.out_dir).is_absolute() else pathlib.Path(args.out_dir)
    out_zip = (root / args.out_zip) if not pathlib.Path(args.out_zip).is_absolute() else pathlib.Path(args.out_zip)

    required = [
        ext_src / "manifest.json",
        ext_src / "background.js",
        ext_src / "plugin_polyfill.js",
        ext_src / "content.js",
        ext_src / "popup.html",
        ext_src / "popup.js",
        ext_src / "player.html",
        ext_src / "player.mjs",
        root / "web" / "app.mjs",
        root / "web" / "webgl2_renderer.mjs",
        root / "web" / "webgpu_renderer.mjs",
        wasm_path,
    ]
    missing = [str(p) for p in required if not p.is_file()]
    if missing:
        print("Missing required files for Chrome extension packaging:", file=sys.stderr)
        for m in missing:
            print(f"  - {m}", file=sys.stderr)
        return 1

    if out_dir.exists():
        shutil.rmtree(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "icons").mkdir(parents=True, exist_ok=True)

    for name in ["manifest.json", "background.js", "plugin_polyfill.js", "content.js", "popup.html", "popup.js", "player.html", "player.mjs"]:
        shutil.copy2(ext_src / name, out_dir / name)

    for icon in sorted((ext_src / "icons").glob("*.png")):
        shutil.copy2(icon, out_dir / "icons" / icon.name)

    shutil.copy2(root / "web" / "app.mjs", out_dir / "app.mjs")
    shutil.copy2(root / "web" / "webgl2_renderer.mjs", out_dir / "webgl2_renderer.mjs")
    shutil.copy2(root / "web" / "webgpu_renderer.mjs", out_dir / "webgpu_renderer.mjs")
    shutil.copy2(wasm_path, out_dir / "clever_flash.wasm")

    out_zip.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(out_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for p in sorted(out_dir.rglob("*")):
            if p.is_file():
                zf.write(p, p.relative_to(out_dir).as_posix())

    size_kb = out_zip.stat().st_size / 1024.0
    print(f"Packaged Chrome extension -> {out_zip} ({size_kb:.1f} KB) & {out_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
