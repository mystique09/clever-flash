#!/usr/bin/env bash
# Build CleverFlash Native OpenGL 3.3 Core Desktop Player on Linux or macOS.
#
# Prerequisites:
#   - CleverLang toolchain (`clever`) in PATH (or pre-generated build/clever_flash.c)
#   - Linux: clang/gcc, libx11-dev, libgl-dev, libcurl4-openssl-dev, optional libasound2-dev & libjpeg-dev
#   - macOS: Xcode Command Line Tools (`clang` with Cocoa, OpenGL, AudioToolbox, ImageIO, libcurl)

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT_DIR"

mkdir -p build dist

if [ ! -f build/clever_flash.c ] || [ "${CF_REBUILD_CORE:-1}" = "1" ]; then
  echo "[1/3] Compiling pure CleverLang core -> build/clever_flash.c..."
  clever c src/clever_flash.clvr -o build/clever_flash.c

  python3 - <<'PY'
import pathlib, re, sys

c_path = pathlib.Path("build/clever_flash.c")
hdr = "\n".join(c_path.read_text(encoding="utf-8", errors="replace").splitlines()[:6000])
m_alloc = re.search(r"static\s+uint8_t\s*\*\s*(clv_f\d+_[A-Za-z0-9_]*cfSessionAllocBuf)\s*\(", hdr)
m_op    = re.search(r"static\s+uint8_t\s*\*\s*(clv_f\d+_[A-Za-z0-9_]*cfSessionMetaOpBuf)\s*\(", hdr)
m_step  = re.search(r"static\s+uint8_t\s*\*\s*(clv_f\d+_[A-Za-z0-9_]*cfSessionStepBuf)\s*\(", hdr)
if not (m_alloc and m_op and m_step):
    sys.exit("Failed to locate cfSession*Buf symbols in build/clever_flash.c")

defs = f"""
/* ---- Auto-injected CleverFlash Persistent Session Shim ---- */
#define CF_FN_ALLOC      {m_alloc.group(1)}
#define CF_FN_OP         {m_op.group(1)}
#define CF_FN_STEP       {m_step.group(1)}
#define CF_FN_BYTES_NEW  clv_bytes_new
#define CF_FN_BYTES_DATA clv_bytes_data
#define CF_FN_BYTES_LEN  clv_bytes_len
#define CF_FN_DROP       clv_drop

"""
shim = pathlib.Path("host/src/cf_session_shim.inc").read_text(encoding="utf-8")
with c_path.open("a", encoding="utf-8") as f:
    f.write(defs)
    f.write(shim)
print("Injected cf_session_shim.inc into build/clever_flash.c")
PY
fi

CC="${CC:-clang}"
if ! command -v "$CC" >/dev/null 2>&1; then
  CC="cc"
fi

OS="$(uname -s)"
echo "[2/3] Compiling CleverFlash host + core ($OS / $CC)..."

"$CC" -std=c11 -O3 -DCLV_STACK_FOREIGN=8388608u -Wno-everything -c build/clever_flash.c -o build/clever_flash.o
"$CC" -std=c11 -O3 -Wall -Wextra -Werror -Wno-unused-parameter -Ihost/include -c host/src/cf_io_posix.c -o build/cf_io_posix.o

if [ "$OS" = "Darwin" ]; then
  "$CC" -std=c11 -O3 -Wall -Wextra -Werror -Wno-unused-parameter -Ihost/include -c host/src/cf_gl.c -o build/cf_gl.o
  "$CC" -std=c11 -O3 -Wall -Wextra -Werror -Wno-unused-parameter -Ihost/include -c host/src/cf_audio_posix.c -o build/cf_audio_posix.o
  "$CC" -O3 -Wall -Wextra -Werror -Wno-unused-parameter -Wno-deprecated-declarations -fobjc-arc -Ihost/include -c host/src/cf_main_macos.m -o build/cf_main_macos.o
  "$CC" -O3 build/cf_main_macos.o build/cf_gl.o build/cf_io_posix.o build/cf_audio_posix.o build/clever_flash.o \
    -framework Cocoa -framework OpenGL -framework AudioToolbox -framework CoreGraphics -framework ImageIO -framework CoreFoundation \
    -lcurl -lpthread -lm -o dist/CleverFlash

  # Assemble macOS .app bundle
  APP_DIR="dist/CleverFlash.app"
  rm -rf "$APP_DIR"
  mkdir -p "$APP_DIR/Contents/MacOS" "$APP_DIR/Contents/Resources"
  cp dist/CleverFlash "$APP_DIR/Contents/MacOS/CleverFlash"
  if [ -f host/res/cleverflash.icns ]; then
    cp host/res/cleverflash.icns "$APP_DIR/Contents/Resources/cleverflash.icns"
  fi
  cat > "$APP_DIR/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>CleverFlash</string>
  <key>CFBundleDisplayName</key><string>CleverFlash</string>
  <key>CFBundleIdentifier</key><string>org.cleverflash.player</string>
  <key>CFBundleVersion</key><string>1.0.3</string>
  <key>CFBundleShortVersionString</key><string>1.0.3</string>
  <key>CFBundleExecutable</key><string>CleverFlash</string>
  <key>CFBundleIconFile</key><string>cleverflash.icns</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>CFBundleDocumentTypes</key>
  <array>
    <dict>
      <key>CFBundleTypeExtensions</key>
      <array>
        <string>swf</string>
      </array>
      <key>CFBundleTypeMIMETypes</key>
      <array>
        <string>application/x-shockwave-flash</string>
      </array>
      <key>CFBundleTypeName</key><string>Shockwave Flash Movie</string>
      <key>CFBundleTypeRole</key><string>Viewer</string>
    </dict>
  </array>
</dict>
</plist>
PLIST
else
  GL_EXTRA_CFLAGS=""
  GL_EXTRA_LIBS=""
  if pkg-config --exists libjpeg 2>/dev/null || [ -f /usr/include/jpeglib.h ]; then
    GL_EXTRA_CFLAGS="$GL_EXTRA_CFLAGS -DCF_HAVE_LIBJPEG"
    GL_EXTRA_LIBS="$GL_EXTRA_LIBS -ljpeg"
  fi
  AUD_EXTRA_CFLAGS=""
  AUD_EXTRA_LIBS=""
  if pkg-config --exists alsa 2>/dev/null || [ -f /usr/include/alsa/asoundlib.h ]; then
    AUD_EXTRA_CFLAGS="-DCF_HAVE_ALSA"
    AUD_EXTRA_LIBS="-lasound"
  fi
  # shellcheck disable=SC2086
  "$CC" -std=c11 -O3 -Wall -Wextra -Werror -Wno-unused-parameter $GL_EXTRA_CFLAGS -Ihost/include -c host/src/cf_gl.c -o build/cf_gl.o
  # shellcheck disable=SC2086
  "$CC" -std=c11 -O3 -Wall -Wextra -Werror -Wno-unused-parameter $AUD_EXTRA_CFLAGS -Ihost/include -c host/src/cf_audio_posix.c -o build/cf_audio_posix.o
  "$CC" -std=c11 -O3 -Wall -Wextra -Werror -Wno-unused-parameter -Ihost/include -c host/src/cf_main_linux.c -o build/cf_main_linux.o
  # shellcheck disable=SC2086
  "$CC" -O3 build/cf_main_linux.o build/cf_gl.o build/cf_io_posix.o build/cf_audio_posix.o build/clever_flash.o \
    -lX11 -lGL -lcurl $GL_EXTRA_LIBS $AUD_EXTRA_LIBS -lpthread -lm -o dist/CleverFlash
fi

echo "[3/3] Compiling companion WebSocket <-> TCP bridge -> dist/cf_tcp_bridge..."
"$CC" -std=c11 -O3 -Wall -Wextra -Werror tools/cf_tcp_bridge.c -o dist/cf_tcp_bridge

ls -lh dist/CleverFlash dist/cf_tcp_bridge
echo "DONE! CleverFlash ($OS) built cleanly."
