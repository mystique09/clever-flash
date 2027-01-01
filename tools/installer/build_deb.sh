#!/usr/bin/env bash
# Package CleverFlash Linux x64 as a Debian/Ubuntu .deb installer.
# Usage: ./tools/installer/build_deb.sh [version]
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT_DIR"

RAW_VER="${1:-1.0.0}"
DEB_VER="${RAW_VER#v}"
# Debian package versions must start with a digit
if ! [[ "$DEB_VER" =~ ^[0-9] ]]; then
  DEB_VER="1.0.0"
fi

PKG_DIR="build/deb-linux-x64"
rm -rf "$PKG_DIR"
mkdir -p \
  "$PKG_DIR/DEBIAN" \
  "$PKG_DIR/usr/bin" \
  "$PKG_DIR/usr/share/applications" \
  "$PKG_DIR/usr/share/icons/hicolor/128x128/apps" \
  "$PKG_DIR/usr/share/doc/cleverflash"

install -m 0755 dist/CleverFlash "$PKG_DIR/usr/bin/cleverflash"
install -m 0755 dist/cf_tcp_bridge "$PKG_DIR/usr/bin/cf_tcp_bridge"
if [ -f dist/libwgpu_native.so ]; then
  mkdir -p "$PKG_DIR/usr/lib/cleverflash"
  install -m 0644 dist/libwgpu_native.so "$PKG_DIR/usr/lib/cleverflash/libwgpu_native.so"
fi
install -m 0644 extension/icons/icon128.png "$PKG_DIR/usr/share/icons/hicolor/128x128/apps/cleverflash.png"
install -m 0644 LICENSE "$PKG_DIR/usr/share/doc/cleverflash/LICENSE"
install -m 0644 README.md "$PKG_DIR/usr/share/doc/cleverflash/README.md"

cat > "$PKG_DIR/usr/share/applications/cleverflash.desktop" <<'DESKTOP'
[Desktop Entry]
Type=Application
Name=CleverFlash
Comment=Clean-slate Adobe Flash (SWF) emulator written in pure CleverLang
Exec=/usr/bin/cleverflash %f
Icon=cleverflash
Terminal=false
Categories=Game;Emulator;Utility;
MimeType=application/x-shockwave-flash;
StartupNotify=true
DESKTOP
chmod 0644 "$PKG_DIR/usr/share/applications/cleverflash.desktop"

INSTALLED_KB="$(du -sk "$PKG_DIR/usr" | awk '{print $1}')"
cat > "$PKG_DIR/DEBIAN/control" <<CONTROL
Package: cleverflash
Version: ${DEB_VER}
Section: games
Priority: optional
Architecture: amd64
Installed-Size: ${INSTALLED_KB}
Maintainer: CleverFlash Contributors <https://github.com/mystique09/clever-flash>
Homepage: https://github.com/mystique09/clever-flash
Depends: libx11-6, libvulkan1 | libgl1, libcurl4 | libcurl4t64, libasound2 | libasound2t64, libjpeg-turbo8 | libjpeg8 | libjpeg62-turbo
Description: Clean-slate Adobe Flash (SWF) emulator written in pure CleverLang
 Native wgpu (Vulkan / OpenGL) Flash (SWF) player supporting AVM1/AVM2, GPU
 pixel filters, Stage3D AGAL->WGSL, audio/video decoding, and native TCP/HTTP.
CONTROL
chmod 0644 "$PKG_DIR/DEBIAN/control"

mkdir -p dist
dpkg-deb --root-owner-group --build "$PKG_DIR" dist/CleverFlash-linux-x64.deb
ls -lh dist/CleverFlash-linux-x64.deb
