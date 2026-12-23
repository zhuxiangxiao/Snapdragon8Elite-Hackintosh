#!/usr/bin/env bash
# Unified Debian verification & cross-compile script for USB-C Arbiter, Power Wake/OTG/Mux (03), and piano-usbc-ctl (06).
set -euo pipefail

ARBITER_DIR="$(cd "$(dirname "$0")" && pwd)"
SRC_SNAPSHOT="${SRC_SNAPSHOT:-~/piano-macos-build/usb-host-hdmi/src-snapshot}"
PATCH_DIR="${PATCH_DIR:-~/piano-macos-build/usb-host-hdmi/patches}"
OUT_DIR="${OUT_DIR:-$ARBITER_DIR}"
WORK="${WORK_DIR:-${TMPDIR:-/tmp}/piano-usbc-work-$$}"

SDK="${SDK:-/opt/unixnu-linux/sdks/MacOSX26.1.sdk}"
DARWIN_CLANG="${DARWIN_CLANG:-/opt/unixnu-linux/llvm/bin/clang}"
BIN_DIR="${BIN_DIR:-~/piano-macos-build/bin}"
SIGN4K="${SIGN4K:-$BIN_DIR/sign_macho_4k.py}"
K27_TREE="${PIANO_K27_TREE:-~/piano-macos-build/Snapdragon8Elite-Hackintosh/out/k273/k27-tree}"
TRUST_SCRIPT="${TRUST_SCRIPT:-$K27_TREE/sources/UniXNU/scripts/trust-append-module.py}"
TRUST_INPUT="${TRUST_INPUT:-~/piano-macos-build/Snapdragon8Elite-Hackintosh/out/inputs/kernel.macho.trustcache}"

export CC="${CC:-clang}"
export CXX="${CXX:-clang++}"
export JOBS="${JOBS:-2}"
export ASAN_OPTIONS="detect_leaks=0"

P03="$PATCH_DIR/03-piano-power-ucsi-wake-otg-mux.patch"
P06="$PATCH_DIR/06-piano-usbc-ctl-tool.patch"
if [ ! -f "$P03" ] || [ ! -f "$P06" ]; then
    echo "ERROR: patches 03 / 06 not found in $PATCH_DIR" >&2
    exit 1
fi
if [ ! -d "$SRC_SNAPSHOT" ]; then
    echo "ERROR: src-snapshot not found at $SRC_SNAPSHOT" >&2
    exit 1
fi

UP_TMP="$(mktemp -d)"
cleanup() {
    rm -rf "$WORK" "$UP_TMP"
}
trap cleanup EXIT

echo "==> [1/6] Copying clean src-snapshot into $WORK"
rm -rf "$WORK"
cp -a "$SRC_SNAPSHOT" "$WORK"

echo "==> [2/6] Verifying git apply --check (03 alone, 06 alone, 03 + 06 stacked)"
git -C "$WORK" apply --check "$P03"
echo "  git apply --check 03-piano-power-ucsi-wake-otg-mux.patch: OK"
git -C "$WORK" apply --check "$P06"
echo "  git apply --check 06-piano-usbc-ctl-tool.patch: OK"
git -C "$WORK" apply "$P03"
git -C "$WORK" apply "$P06"
echo "  git apply 03 + 06 stacked: OK"

echo "==> [3/6] Compiling and running Worker 2 ASan/UBSan host tests"
SAN_CXX_FLAGS=(-std=c++20 -O1 -g -Wall -Wextra -Werror -Wframe-larger-than=2048 -fsanitize=address,undefined -fno-sanitize-recover=all)
"$CXX" "${SAN_CXX_FLAGS[@]}" \
    -I"$WORK/package/PianoPower" -I"$WORK/package/include" \
    "$WORK/package/PianoPower/tests/usbc_wake_otg_mux_host.cpp" \
    -o "$UP_TMP/usbc_wake_otg_mux_host"
"$UP_TMP/usbc_wake_otg_mux_host"

"$CC" -std=c11 -Wall -Wextra -Werror -I"$WORK/package/PianoPower" -I"$WORK/package/include" -c "$WORK/package/PianoPower/PianoMca.c" -o "$UP_TMP/PianoMca.o"
"$CC" -std=c11 -Wall -Wextra -Werror -I"$WORK/package/PianoPower" -I"$WORK/package/include" -c "$WORK/package/PianoPower/UsbcRelay.c" -o "$UP_TMP/UsbcRelay.o"
"$CC" -std=c11 -Wall -Wextra -Werror -I"$WORK/package/PianoPower" -I"$WORK/package/include" -c "$WORK/package/PianoPower/QcomQrtr.c" -o "$UP_TMP/QcomQrtr.o"
"$CC" -std=c11 -Wall -Wextra -Werror -I"$WORK/package/include" -c "$WORK/package/PianoPower/QrtrPorts.c" -o "$UP_TMP/QrtrPorts.o"
"$CC" -std=c11 -Wall -Wextra -Werror -I"$WORK/package/PianoPower" -I"$WORK/package/include" -c "$WORK/package/PianoPower/QcomGlink.c" -o "$UP_TMP/QcomGlink.o"

"$CXX" -std=c++20 -Wall -Wextra -Werror -I"$WORK/package/PianoPower" -I"$WORK/package/include" \
    "$WORK/package/PianoPower/tests/usbc_host.cpp" "$UP_TMP/UsbcRelay.o" "$UP_TMP/PianoMca.o" -o "$UP_TMP/usbc_host"
"$UP_TMP/usbc_host"

"$CXX" -std=c++20 -Wall -Wextra -Werror -I"$WORK/package/PianoPower" -I"$WORK/package/include" \
    "$WORK/package/PianoPower/tests/ports_host.cpp" "$UP_TMP/QrtrPorts.o" "$UP_TMP/QcomQrtr.o" "$UP_TMP/PianoMca.o" "$UP_TMP/QcomGlink.o" \
    -o "$UP_TMP/ports_host"
"$UP_TMP/ports_host"

echo "==> [4/6] Running piano-usbc-ctl host tests (Patch 06 & arbiter) + arbiter standalone binaries"
make -C "$WORK/tooling/native/piano-usbc" test
"$ARBITER_DIR/test_piano_usbc_ctl_host.sh"
if [ -x "$ARBITER_DIR/test_arbiter_c1_host" ]; then
    "$ARBITER_DIR/test_arbiter_c1_host"
fi
if [ -x "$ARBITER_DIR/test_qmp_combo_lease_host" ]; then
    "$ARBITER_DIR/test_qmp_combo_lease_host"
fi

echo "==> [5/6] Cross-compiling piano-usbc-ctl (arm64e Mach-O) + 4K signing + trustcache dry-run"
make -C "$WORK/tooling/native/piano-usbc" OUT="$UP_TMP/piano-usbc-out" all verify
cp "$UP_TMP/piano-usbc-out/piano-usbc-ctl" "$OUT_DIR/piano-usbc-ctl"
chmod 0755 "$OUT_DIR/piano-usbc-ctl"
CDHASH="$(python3 "$SIGN4K" --verify --cdhash "$OUT_DIR/piano-usbc-ctl" | tail -n 1)"
SHA256="$(sha256sum "$OUT_DIR/piano-usbc-ctl" | awk '{print $1}')"
echo "piano-usbc-ctl SHA256: $SHA256"
echo "piano-usbc-ctl CDHASH: $CDHASH"

if [ -f "$TRUST_SCRIPT" ] && [ -f "$TRUST_INPUT" ]; then
    cp "$TRUST_INPUT" "$UP_TMP/kernel.macho.trustcache.scratch"
    python3 "$TRUST_SCRIPT" "$UP_TMP/kernel.macho.trustcache.scratch" "$UP_TMP/test-trust.bin" "$CDHASH"
fi

echo "==> [6/6] Checking PianoPower arm64e kext compilation & imports"
if [ -d "$K27_TREE" ]; then
    PP_OBJ="$UP_TMP/PianoPower-obj"
    mkdir -p "$PP_OBJ/gen"
    printf '#pragma once\n#define PIANO_POWER_MIPPS_FILE 0\n' > "$PP_OBJ/gen/PianoPowerMippsFile.h"
    P="$WORK/package/PianoPower"
    PIANO_K27_TREE="$K27_TREE" PIANO_POWER_MIPPS=0 python3 "$WORK/tooling/k27/build-native-kext.py" PianoPower \
      "$P/PianoPower.cpp" "$P/PianoAdsp.cpp" "$P/PianoBattery.cpp" "$WORK/tooling/k27/NativeKextGlue.cpp" \
      "$P/PianoMca.c" "$P/ChargePolicy.c" "$P/ChargePumpSession.c" "$P/PianoQrtr.c" "$P/PianoAdspFirmware.c" \
      "$P/QcomSmem.c" "$P/QcomSmp2p.c" "$P/QcomGlink.c" "$P/QcomQmp.c" "$P/QcomRpmh.c" "$P/QcomMdt.c" \
      "$P/QcomQrtr.c" "$P/QrtrPorts.c" "$P/PortEvents.c" "$P/FatVolume.c" "$P/Sm8750Scm.c" \
      "$P/UsbcRelay.c" "$P/PianoUsbcRelay.cpp" "$P/ChargeMipps.c" \
      -I "$P" -I "$PP_OBJ/gen" --out "$PP_OBJ" --obj "k27-native-obj"
fi

echo "==> ALL PATCH 03/06, HOST TEST, AND 4K SIGN GATES PASSED"
