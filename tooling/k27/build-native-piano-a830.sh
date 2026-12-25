#!/bin/bash
# Build PianoA830 (the Adreno830 A830 kernel GPU driver with piano's board glue, docs/drivers/gpu.md) as a k27 native kext:
#   1. the board inputs: drivers/PianoA830/board/PianoGpuInputs.h must match piano's boot DT and the recorded live-DT values
#      (tooling/k27/gen-piano-gpu-inputs.py --check);
#   2. the firmware: OSS runtime mode by default (--runtime writes PianoGpuFirmwarePins.h without embedding .incbin blobs and stages
#      blobs to out/firmware/PianoA830/ when PIANO_GPU_FW is present; PIANO_GPU_EMBED_FW=1 restores legacy embedded .incbin);
#   3. Adreno830's host tests (ASan/UBSan) with piano's firmware pins, upstream and ADRENO830_MACOS (tooling/k27/run-a830-host-tests.py;
#      PIANO_A830_HOST_TESTS=0 skips them, =1 forces them, default: when the sources changed);
#   4. the objects with the k27 kernel recipe (-DADRENO830_MACOS: WindowServer as the render server, macOS client lists, no staged
#      IOAcceleratorES), the weak definitions coalesced (tooling/k27/coalesce-weak.py) into out/native-kexts/PianoA830/objects.json,
#      and every import checked against the k27 kernel's symbols (tooling/k27/check-kext-imports.py);
#   5. out/k27/kext/PianoA830.json (tooling/k27/kext/PianoA830.json with @OUT@ filled in), printed last, for a test KC:
#      PIANO_EXTRA_KEXTS=$(tooling/k27/build-native-piano-a830.sh | tail -1) tooling/k27/build-native-image.sh
# Inert without the boot argument piano-gpu (1 read-only survey, 2 staged bring-up S1..S10 polled).
#   environment: PIANO_K27_TREE (the k27 tree, read only: compile recipes, kernel), K27_OBJ (default k27-native-obj), MACOS_SDK /
#                PIANO_MACOS_SDK (an SDK whose Kernel.framework has IOKit/graphics/IOAccelerator.h; probed at the common local
#                locations, xcrun only on Darwin), PIANO_GPU_FW (the firmware source directory)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
# shellcheck source=tooling/lib/portable.sh
. "$D/tooling/lib/portable.sh"
P=$D/drivers/PianoA830; A=$P/adreno830; B=$P/board; K=$P/kits
O=$D/out/native-kexts/PianoA830
. "$D/tooling/k27/k27-tree.sh"; K27=$PIANO_K27_TREE
mkdir -p "$O" "$D/out/k27/kext"
python3 "$D/tooling/k27/gen-piano-gpu-inputs.py" --check
"$D/drivers/include/tests/run.sh" >&2   # PianoScmLock.h: the secure-call lock the board takes (docs/scm-lock.md)
python3 "$D/drivers/common/tests/run-firmware-tests.py" >&2
fw_args=()
if [ -n "${PIANO_GPU_NO_FIRMWARE:-}" ]; then
  fw_args+=(--no-firmware)
elif [ "${PIANO_GPU_EMBED_FW:-0}" = 1 ]; then
  if [ -n "${PIANO_GPU_PINS_FILE:-}" ]; then
    fw_args+=(--auto-pins --pins-file "$PIANO_GPU_PINS_FILE" --profile "${PIANO_GPU_FW_PROFILE:?Set PIANO_GPU_FW_PROFILE with PIANO_GPU_PINS_FILE}")
  fi
else
  fw_args+=(--runtime)
  if [ -n "${PIANO_GPU_PINS_FILE:-}" ]; then
    fw_args+=(--pins-file "$PIANO_GPU_PINS_FILE" --profile "${PIANO_GPU_FW_PROFILE:?Set PIANO_GPU_FW_PROFILE with PIANO_GPU_PINS_FILE}")
  fi
fi
python3 "$D/tooling/k27/stage-piano-gpu-firmware.py" "${fw_args[@]}"
# PIANO_A830_HOST_TESTS: 1 always, 0 never, auto (default) when the driver sources, the kits or the test runner changed since the last
# pass (out/native-kexts/PianoA830/host-tests/stamp): the image build links PianoA830 every time.
HT=${PIANO_A830_HOST_TESTS:-auto}
STAMP=$( { while IFS= read -r f; do piano_sha256_lines "$f"; done < <(find "$A" "$K" "$B/tests" -type f | sort)
           piano_sha256_lines "$D/tooling/k27/run-a830-host-tests.py" "$D/scripts/ci/self-tests.py" "$B/piano-gpu-firmware.json"; } \
         | piano_sha256_stdin | cut -c1-16)
if [ "$HT" = 1 ] || { [ "$HT" = auto ] && [ "$(cat "$O/host-tests/stamp" 2>/dev/null)" != "$STAMP" ]; }; then
  if [ "$(uname -s)" = Linux ] && [ -z "${ASAN_OPTIONS:-}" ]; then
    export ASAN_OPTIONS=detect_leaks=0
  fi
  ht_fw=()
  if [ -n "${PIANO_GPU_NO_FIRMWARE:-}" ] || [ ! -f "$O/firmware/gen80000_gmu.bin" ]; then
    ht_fw+=(--no-firmware)
  fi
  python3 "$D/tooling/k27/run-a830-host-tests.py" "${ht_fw[@]}" --out "$O/host-tests" \
    || { echo "Error: Adreno830 host tests failed ($O/host-tests/*.log)" >&2; exit 1; }
  echo "$STAMP" > "$O/host-tests/stamp"
fi
# The SDK whose Kernel.framework headers carry IOKit/graphics (below). Resolution order:
# MACOS_SDK, then PIANO_MACOS_SDK and the common local SDK locations (a clean Linux clone or
# a cross setup drops an SDK somewhere — probe before any toolchain call), then xcrun, and
# only on Darwin where it exists. Without any of these the failure says how to fix it instead
# of dying on an empty expansion.
if [ -z "${MACOS_SDK:-}" ]; then
  for cand in "${PIANO_MACOS_SDK:-}" /opt/macos-sdk "$HOME/.local/share/macos-sdk" /usr/local/macos-sdk; do
    if [ -n "$cand" ] && [ -d "$cand/System/Library/Frameworks/Kernel.framework/Headers/IOKit" ]; then
      MACOS_SDK=$cand
      break
    fi
  done
fi
if [ -z "${MACOS_SDK:-}" ] && [ "$(uname -s)" = Darwin ] && command -v xcrun >/dev/null 2>&1; then
  MACOS_SDK=$(xcrun --sdk macosx --show-sdk-path)
fi
if [ -z "${MACOS_SDK:-}" ]; then
  {
    echo "Error: MACOS_SDK is unset and no local macOS SDK was found."
    echo "  PianoA830 needs an SDK whose Kernel.framework headers carry IOKit/graphics/IOAccelerator.h."
    echo "  Provide one with:  MACOS_SDK=/path/to/MacOSX.sdk tooling/k27/build-native-piano-a830.sh"
    echo "  (or PIANO_MACOS_SDK, or a copy under /opt/macos-sdk, ~/.local/share/macos-sdk or"
    echo "  /usr/local/macos-sdk). On macOS the Xcode/CLT SDK is found automatically via xcrun."
  } >&2
  exit 1
fi
SDK=$MACOS_SDK
GFX=$D/out/k27/inc-gfx   # IOKit/graphics alone, so no other Kernel.framework header comes before xnu's own
mkdir -p "$GFX/IOKit"
ln -sfn "$SDK/System/Library/Frameworks/Kernel.framework/Headers/IOKit/graphics" "$GFX/IOKit/graphics"
[ -f "$GFX/IOKit/graphics/IOAccelerator.h" ] || { echo "no IOKit/graphics/IOAccelerator.h in $SDK" >&2; exit 1; }
# The kernel sources: Adreno830's archive lists (scripts/build-adreno830.py INHERITED, GEN8, PLATFORM and the two kits), without the
# iPadOS staged accelerator (NativeAdrenoAccelerator.cpp), plus the board and the kext glue.
INHERITED="NativeAdrenoPublish NativeAdrenoUserClient NativeAdrenoSubmit NativeAdrenoRing NativeAdrenoVm NativeAdrenoMemory NativeAdrenoCpu
  NativeAdrenoSmmuMemory NativeAdrenoSmmuContext NativeAdrenoGmuContext NativeAdrenoGpuContext NativeAdrenoGmuMemory NativeAdrenoTimer
  NativeAdrenoPwrup NativeAdrenoFirmware NativeAdrenoFirmwareDefaults NativeAdrenoSha256 NativeAdrenoKernelTime"
GEN8="Adreno830Status Adreno830Start A830Smmu A830GmuFirmware A830Gmu A830Votes A830Hfi A830Cp A830Zap A830Irq A830Fence A830SelfTest
  A830PowerState A830Recovery A830Dcvs"
SRC=()
for s in $INHERITED $GEN8; do SRC+=("$A/$s.cpp"); done
SRC+=("$A"/platform/sm8750/Sm8750{GpuPower,Rpmh,Scm,SocInfo,AossQmp,Llcc,Tsens}.c "$K/AdrenoPM4/AdrenoPM4.c" "$K"/ArmSmmu4K/ArmSmmu4K*.c)
SRC+=("$B/PianoA830.cpp" "$B/PianoA830Board.cpp" "$B/PianoA830Survey.cpp" "$D/tooling/k27/NativeKextGlue.cpp")
SRC+=("$D/drivers/common/PianoFirmware.cpp" "$D/drivers/common/PianoFirmwareCore.c" "$D/drivers/common/PianoFirmwareZlib.c" "$D/drivers/PianoPower/FatVolume.c")
[ -f "$O/gen/PianoA830Firmware.c" ] && SRC+=("$O/gen/PianoA830Firmware.c")
rm -rf "$O/obj"
python3 "$D/tooling/k27/build-native-kext.py" PianoA830 "${SRC[@]}" -I "$A" -I "$A/platform/sm8750" -I "$K/ArmSmmu4K" -I "$K/AdrenoPM4" \
  -I "$B" -I "$O/gen" -I "$GFX" -I "$D/drivers/include" -I "$D/drivers/common" -I "$D/drivers/PianoPower" \
  -D ADRENO830_MACOS --obj "${K27_OBJ:-k27-native-obj}" --out "$O/obj"
rm -f "$O"/*.o
python3 "$D/tooling/k27/coalesce-weak.py" "$O/obj/objects.json" "$O"
python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "${K27_KERNEL:-$K27/out/k27/kernel-k27-${K27_TREE_TOP:-0066}-native.macho}" \
  --library-prefix _native_ufs_part_
sed "s#@OUT@#$D/out#" "$D/tooling/k27/kext/PianoA830.json" > "$D/out/k27/kext/PianoA830.json"
echo "$D/out/k27/kext/PianoA830.json"
