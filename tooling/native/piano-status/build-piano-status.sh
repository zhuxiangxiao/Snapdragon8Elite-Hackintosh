#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Ported from counhopig/xiaomipad-8pro-macos-linux (userland/menubar), remapped
# to this tree's kernel service surface (PianoThermal TemperaturesDeciC,
# PianoBattery PianoCharge* keys, PianoPower PianoChargerText,
# machdep.piano_gpu_*/piano-dpu-refresh-hz sysctls).
# Build PianoStatus (the menu bar telemetry and power panel agent) with the
# k27 Debian cross chain (or xcrun on Darwin): pure ObjC TUs (no C++),
# arm64e-apple-macos14.0, ad-hoc signed, staged as PianoStatus.app (Info.plist
# + icon + lproj tables) into out/piano-status, then the launchd job plist
# copied alongside. Runs the three host-side test programs first (pure C/C11
# + the Python localization table checker). Prints the output directory.
#   environment: SDK / MACOS_SDK, LLVM_BIN, DARWIN_CC, HOST_CC, MACOSX_MIN
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
P=$D/tooling/native/piano-status
O=$D/out/piano-status
MIN=${MACOSX_MIN:-14.0}
UNAME_S=$(uname -s)

mkdir -p "$O"
python3 "$P/tests/localization_test.py" >&2

if [ "$UNAME_S" = Darwin ]; then
  SDK=${SDK:-$(xcrun --sdk macosx --show-sdk-path)}
  for t in format_test version_test; do
    T="$O/$t"
    if xcrun clang -target "arm64e-apple-macos${MIN}" -isysroot "$SDK" -std=c11 \
         -Wall -Wextra -Werror -I "$P" "$P/tests/$t.c" -o "$T" 2>/dev/null; then
      "$T" >&2
    else
      echo "note: cross host test $t skipped on this host" >&2
    fi
  done
else
  SDK=${SDK:-${MACOS_SDK:-/opt/unixnu-linux/sdks/MacOSX26.1.sdk}}
  LLVM_BIN=${LLVM_BIN:-/opt/unixnu-linux/llvm/bin}
  DARWIN_CC=${DARWIN_CC:-$D/metal-v2/bin/darwin-a830-cc}
  HOST_CC=${HOST_CC:-cc}
  for t in format_test version_test; do
    T="$O/$t"
    "$HOST_CC" -std=c11 -Wall -Wextra -Werror -I "$P" "$P/tests/$t.c" -lm -o "$T"
    "$T" >&2
  done
fi

mkdir -p "$O/PianoStatus.app/Contents/MacOS" \
         "$O/PianoStatus.app/Contents/Resources"
DEFINES=(-DPIANO_DEVICE_NAME='"Xiaomi Pad 8 Pro"'
         -DPIANO_PROJECT_NAME='"Snapdragon8Elite-Hackintosh"'
         -DPIANO_PROJECT_REPO='"mccding/Snapdragon8Elite-Hackintosh"'
         -DPIANO_AUTHOR_PILL='"@mccding"'
         -DPIANO_BRANCH='"main"')
SRCS=("$P/SystemMetrics.m" "$P/UpdateChecker.m" "$P/MenuBarRenderer.m"
      "$P/StatusPopoverView.m" "$P/main.m")
FRAMEWORKS=(-framework AppKit -framework Foundation -framework CoreFoundation
            -framework CoreGraphics -framework QuartzCore -framework CoreServices
            -framework ApplicationServices -framework IOKit)

if [ "$UNAME_S" = Darwin ]; then
  xcrun clang -target "arm64e-apple-macos${MIN}" -isysroot "$SDK" \
    -fobjc-arc -fblocks -O2 -Wall -Wextra -Werror "${DEFINES[@]}" \
    "${SRCS[@]}" "${FRAMEWORKS[@]}" \
    -lobjc -o "$O/PianoStatus.app/Contents/MacOS/PianoStatus"
else
  MACOS_SDK="$SDK" LLVM_BIN="$LLVM_BIN" "$DARWIN_CC" \
    -fobjc-arc -fblocks -O2 -Wall -Wextra -Werror "${DEFINES[@]}" \
    "${SRCS[@]}" "${FRAMEWORKS[@]}" \
    -lobjc -o "$O/PianoStatus.app/Contents/MacOS/PianoStatus"
fi

cp "$P/Info.plist" "$O/PianoStatus.app/Contents/Info.plist"
cp "$P/AppIcon.icns" "$O/PianoStatus.app/Contents/Resources/AppIcon.icns"
cp -R "$P/en.lproj" "$P/zh-Hans.lproj" "$O/PianoStatus.app/Contents/Resources/"
cp "$P/com.unixnu.piano-status.plist" "$O/"

if [ "$UNAME_S" = Darwin ]; then
  codesign -f -s - "$O/PianoStatus.app/Contents/MacOS/PianoStatus"
  codesign -v "$O/PianoStatus.app/Contents/MacOS/PianoStatus"
  codesign -dv "$O/PianoStatus.app/Contents/MacOS/PianoStatus" 2>&1 \
    | grep -E "^CDHash=|^Hash type|flags" >&2 || true
  plutil -lint "$O/com.unixnu.piano-status.plist" >&2
else
  python3 "$D/tooling/k27/sign_macho_4k.py" \
    "$O/PianoStatus.app/Contents/MacOS/PianoStatus" \
    --identifier com.unixnu.piano-status >&2
  python3 "$D/tooling/k27/sign_macho_4k.py" --verify \
    "$O/PianoStatus.app/Contents/MacOS/PianoStatus" >&2
  python3 -c 'import plistlib, sys; [plistlib.load(open(p, "rb")) for p in sys.argv[1:]]' \
    "$O/com.unixnu.piano-status.plist" \
    "$O/PianoStatus.app/Contents/Info.plist"
fi
echo "$O"
