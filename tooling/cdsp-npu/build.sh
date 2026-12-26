#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Linux host with Hexagon LLVM, Darwin lld and an owner-supplied macOS SDK.
# Set SWIFTC to a Darwin-capable Swift cross compiler to also build the Live Text probe.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:-"$D/out/cdsp-npu"}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
cd "$D/tooling/cdsp-npu"

SDK=${SDK:-${MACOS_SDK:-${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}/sdks/MacOSX26.1.sdk}}
LLVM_BIN=${LLVM_BIN:-${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}/llvm/bin}
if [[ -z "${LLD_BIN:-}" ]]; then
  if [[ -x "$LLVM_BIN/ld64.lld" ]]; then
    LLD_BIN="$LLVM_BIN"
  elif lld_path=$(command -v ld64.lld 2>/dev/null); then
    LLD_BIN=$(dirname "$lld_path")
  else
    LLD_BIN="$LLVM_BIN"
  fi
fi
[[ -x "$LLD_BIN/ld64.lld" ]] || { echo "Error: ld64.lld not found in $LLD_BIN (set LLD_BIN to its directory)" >&2; exit 1; }
if [[ -z "${HEXAGON_BIN:-}" ]]; then
  hex_found=""
  for cand in "$LLVM_BIN" "$(command -v clang >/dev/null 2>&1 && dirname "$(command -v clang)" || true)"; do
    [[ -n "$cand" && -x "$cand/clang" ]] || continue
    if "$cand/clang" --target=hexagon -mv73 -x c -c /dev/null -o /dev/null 2>/dev/null; then
      hex_found="$cand"
      break
    fi
  done
  HEXAGON_BIN="${hex_found:-$LLVM_BIN}"
fi
[[ -x "$HEXAGON_BIN/clang" ]] || { echo "Error: Hexagon clang not found in $HEXAGON_BIN (set HEXAGON_BIN to its directory)" >&2; exit 1; }
[[ -d "$SDK" ]] || { echo "Set MACOS_SDK to the extracted macOS SDK" >&2; exit 1; }
DARWIN=(-target arm64-apple-macos14.0 -isysroot "$SDK" -fuse-ld=lld --ld-path="$LLD_BIN/ld64.lld" -O2)
CC=("$LLVM_BIN/clang" "${DARWIN[@]}")
CXX=("$LLVM_BIN/clang++" "${DARWIN[@]}" -nostdinc++ -isystem "$SDK/usr/include/c++/v1")
IOKIT=(-framework CoreFoundation -framework IOKit)

# Keep the verified v73 instruction subset on V79, including 128-byte HVX.
PATH="$HEXAGON_BIN:$LLD_BIN:$PATH" "$HEXAGON_BIN/clang" --target=hexagon -mv73 -mhvx -mhvx-length=128b \
  -ffreestanding -nostdinc -isystem "$("$HEXAGON_BIN/clang" --target=hexagon -print-resource-dir)/include" \
  -O2 -fPIC -shared -nostdlib -fuse-ld=lld -Wl,--hash-style=sysv -T hexagon_skel.lds \
  -o "$OUT/libpiano_npu_skel.so" npu_skel.c

sign_and_verify() {
  local signer="$D/tooling/k27/sign_macho_4k.py" name=$1
  shift
  python3 "$signer" "$OUT/$name" --identifier "com.piano.$name" "$@"
  python3 "$signer" "$OUT/$name" --verify
}

RPC="$OUT/libcdsprpc.dylib"
"${CC[@]}" -dynamiclib libcdsprpc.c "$D/drivers/PianoCdsp/PianoFastRpcCore.c" "${IOKIT[@]}" \
  -install_name /usr/local/lib/libcdsprpc.dylib -o "$RPC"
"${CC[@]}" npud/piano_npud.c "$RPC" -o "$OUT/piano-npud"
"${CC[@]}" ../native/piano-cdsp-ctl.c "${IOKIT[@]}" -o "$OUT/piano-cdsp-ctl"
"${CC[@]}" ane_bridge/piano_ane_stat.c "${IOKIT[@]}" -o "$OUT/piano-ane-stat"
"${CXX[@]}" -std=c++17 -DACCELERATE_NEW_LAPACK -fobjc-arc -fblocks ane_system/piano_aned.mm \
  -framework Foundation -framework IOSurface -framework Accelerate "${IOKIT[@]}" -lobjc -o "$OUT/piano-aned"
sign_and_verify piano-aned --entitlements ane_system/piano-aned.entitlements

"${CC[@]}" x1e_npu_bench.c "$RPC" -lm -o "$OUT/piano-cdsp-bench"
"${CC[@]}" tests/test_kill9_stress.c "$RPC" "${IOKIT[@]}" -o "$OUT/test-kill9-stress"
"${CC[@]}" tests/test_op_probe.c "$RPC" -lm -o "$OUT/test-op-probe"
"${CC[@]}" npud/test_npud_60procs.c "$RPC" -o "$OUT/test-npud-60procs"
for f in libcdsprpc.dylib piano-npud piano-cdsp-ctl piano-ane-stat piano-cdsp-bench \
         test-kill9-stress test-op-probe test-npud-60procs; do
  sign_and_verify "$f"
done

if [[ -n ${SWIFTC:-} ]]; then
  "$SWIFTC" -swift-version 5 -O -sdk "$SDK" -target arm64-apple-macos13.0 \
    tests/live-text.swift -o "$OUT/live-text"
  sign_and_verify live-text
else
  echo "Skipping optional Live Text probe (SWIFTC unset)" >&2
fi
echo "CDSP_NPU_BUILD_OK $OUT"
