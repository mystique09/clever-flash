#!/usr/bin/env bash
# Package CleverFlash.app as a macOS drag-to-Applications .dmg disk image.
# Usage: ./tools/installer/build_dmg.sh
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT_DIR"

if [ ! -d dist/CleverFlash.app ]; then
  echo "Error: dist/CleverFlash.app not found" >&2
  exit 1
fi

DMG_STAGE="build/dmg-macos"
rm -rf "$DMG_STAGE" dist/CleverFlash-macos-arm64.dmg
mkdir -p "$DMG_STAGE"

cp -R dist/CleverFlash.app "$DMG_STAGE/CleverFlash.app"
ln -s /Applications "$DMG_STAGE/Applications"
cp dist/cf_tcp_bridge "$DMG_STAGE/cf_tcp_bridge"
cp LICENSE README.md "$DMG_STAGE/"

hdiutil create \
  -volname "CleverFlash" \
  -srcfolder "$DMG_STAGE" \
  -ov \
  -format UDZO \
  dist/CleverFlash-macos-arm64.dmg

ls -lh dist/CleverFlash-macos-arm64.dmg
