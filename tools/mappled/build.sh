#!/bin/bash
# Builds mappled (tools/mappled/mappled.c) and its companions for the phone: iOS 16 arm64, ad-hoc signed.
# Uses Xcode's iOS SDK when present (the xnu CI job builds them into the xnu-kernel artifact).
# Without it (Command Line Tools only) it compiles against the macOS SDK headers with
# -target arm64-apple-ios16.0 and links against a libSystem .tbd generated from the objects'
# undefined symbols (everything these tools use lives in libSystem).
# Usage: tools/mappled/build.sh [OUT]   (OUT = path of mappled; the others go next to it)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:-$HERE/out/mappled}"
DIR="$(dirname "$OUT")"
mkdir -p "$DIR"

if SDK="$(xcrun --sdk iphoneos --show-sdk-path 2>/dev/null)" && [ -n "$SDK" ]; then
  build() {  # build OUTPUT SOURCE..
    xcrun --sdk iphoneos clang -target arm64-apple-ios16.0 -O2 -Wall -o "$1" "${@:2}"
    codesign -s - -f "$1"
  }
else
  echo "build.sh: no iOS SDK, using the macOS SDK headers + a generated libSystem.tbd" >&2
  MSDK="$(xcrun --show-sdk-path)"
  TMP="$(mktemp -d)"
  trap 'rm -rf "$TMP"' EXIT
  build() {
    local obj="$TMP/$(basename "$1").o"
    clang -target arm64-apple-ios16.0 -isysroot "$MSDK" -Wno-incompatible-sysroot -O2 -Wall -c -o "$obj" "$2"
    mkdir -p "$TMP/sdk/usr/lib"
    {
      echo '--- !tapi-tbd'
      echo 'tbd-version: 4'
      echo 'targets: [ arm64-ios ]'
      echo "install-name: '/usr/lib/libSystem.B.dylib'"
      echo 'current-version: 1311'
      echo 'exports:'
      echo '  - targets: [ arm64-ios ]'
      echo "    symbols: [ $(nm -u "$obj" | grep -v '^dyld_stub_binder$' | paste -sd, - | sed 's/,/, /g') ]"
      echo '...'
    } > "$TMP/sdk/usr/lib/libSystem.tbd"
    clang -target arm64-apple-ios16.0 -Wno-incompatible-sysroot -nostdlib -Wl,-syslibroot,"$TMP/sdk" \
      -L"$TMP/sdk/usr/lib" -lSystem -o "$1" "$obj"
    codesign -s - -f "$1"
  }
fi

build "$OUT" "$HERE/mappled.c"
file "$OUT"
# vln (symbolic links: iOS has no ln), next to mappled
build "$DIR/vln" "$HERE/vln.c"
# bootrec (raw MAPPLEBR record, tools/mapple-link.py bootrec), next to mappled
build "$DIR/bootrec" "$HERE/bootrec.c"
# mstat (load, processes, memory: tools/mappled/mstat.c), next to mappled
build "$DIR/mstat" "$HERE/mstat.c" "$HERE/mstat_log.m" "$HERE/mstat_stack.c" -fobjc-arc -framework Foundation -framework OSLog -framework CoreFoundation
codesign -s - -f --entitlements "$HERE/mstat.entitlements" "$DIR/mstat"   # mstat log: the system log store; mstat stack: stackshots
# mapple-captured (the torch and a test-pattern camera for iOS's capture clients: mapple-captured.c), next to mappled
build "$DIR/mapple-captured" "$HERE/mapple-captured.c" -framework CoreFoundation -framework CoreGraphics \
  -framework CoreMedia -framework ImageIO -framework IOSurface -lobjc
# mapple-nanoregistry (the paired-watch registry, always empty: mapple-nanoregistry.m), next to mappled
build "$DIR/mapple-nanoregistry" "$HERE/mapple-nanoregistry.m" -fobjc-arc -framework Foundation
# mapple-usbd (PTP + usbmux of the std USB persona, docs/VIVA-USB-PERSONA.md), next to mappled
build "$DIR/mapple-usbd" "$HERE/mapple-usbd.c"
file "$DIR/mapple-usbd"
# logcap (keeps the log store's folders under fixed sizes: logcap.c), next to mappled; run from autorun
build "$DIR/logcap" "$HERE/logcap.c"
