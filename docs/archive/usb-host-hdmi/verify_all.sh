#!/usr/bin/env bash
# Unified end-to-end Debian verification gate across patches 01..06 rebased onto
# live Debian $SRC + onepluspad-2pro-macos (erhai v0.7.1).
# 100% read-only on ~/piano-macos-build/Snapdragon8Elite-Hackintosh.
set -euo pipefail

ROOT="~/piano-macos-build/usb-host-hdmi"
SRC_REPO="~/piano-macos-build/Snapdragon8Elite-Hackintosh"
PATCH_DIR="$ROOT/patches"
BIN="$ROOT/.verify-bin"
WORK="$ROOT/.verify-work"

export CC="${CC:-clang}"
export CXX="${CXX:-clang++}"
export JOBS="${JOBS:-2}"
export ASAN_OPTIONS="detect_leaks=0"

cleanup() {
  rm -rf "$WORK" "$BIN" \
    "$ROOT/usb-host/worktree_snapshot" "$ROOT/usb-host/.build" \
    "$ROOT/dp-hdmi/worktree_snapshot" "$ROOT/dp-hdmi/.build"
}
trap cleanup EXIT

PATCHES=(
  "01-piano-smmu-dram-stage1.patch"
  "02-piano-dwc3-handoff-repeater-sleep.patch"
  "03-piano-power-ucsi-wake-otg-mux.patch"
  "04-piano-usbhost-irq-role-dock-lpm-ncm.patch"
  "05-piano-dp-hdmi-audio-dpu-cursor.patch"
  "06-piano-usbc-ctl-tool.patch"
)

echo "=== [1/7] Direct Read-Only Live SRC git apply --check (01..06 Stacked) ==="
SRC_STATUS_BEFORE="$(git -C "$SRC_REPO" status --short | sha256sum | awk '{print $1}')"
for p in "${PATCHES[@]}"; do
  [ -f "$PATCH_DIR/$p" ] || { echo "MISSING PATCH: $PATCH_DIR/$p" >&2; exit 1; }
  if grep -n $'\r' "$PATCH_DIR/$p" >/dev/null; then
    echo "ERROR: CRLF found in $p" >&2; exit 1
  fi
done
cat "$PATCH_DIR"/0[1-6]-*.patch | git -C "$SRC_REPO" apply --check -
SRC_STATUS_AFTER="$(git -C "$SRC_REPO" status --short | sha256sum | awk '{print $1}')"
[ "$SRC_STATUS_BEFORE" = "$SRC_STATUS_AFTER" ] || { echo "ERROR: Live SRC mutated!" >&2; exit 1; }
echo "  DIRECT_LIVE_SRC_01_TO_06_APPLY_CHECK=PASS (SRC status digest=$SRC_STATUS_AFTER)"

echo "=== [2/7] Ephemeral Live-SRC Stack Apply (01 -> 02 -> 03 -> 04 -> 05 -> 06) + diff --check ==="
rm -rf "$WORK" "$BIN"
mkdir -p "$WORK" "$BIN/pp"
(
  cd "$SRC_REPO"
  rsync -a --relative --exclude='*.bak' --exclude='out' --exclude='keystore_test*' \
    package/include package/common package/ARMPlatformStandIn \
    package/PianoDwc3 package/PianoUsbHost package/PianoXhciHost package/PianoUsbHostStandIn \
    package/PianoPower package/PianoDp package/PianoDpu package/NativeGopDisplay \
    tooling/k27 tooling/bootimg tooling/native configs data/usb-xhci board.toml "$WORK/"
)
git -C "$WORK" init -q
git -C "$WORK" config user.email "verify@piano-macos.local"
git -C "$WORK" config user.name "Verify Gate"
git -C "$WORK" add -A
git -C "$WORK" commit -q -m "live-src"
for p in "${PATCHES[@]}"; do
  git -C "$WORK" apply --check "$PATCH_DIR/$p"
  git -C "$WORK" apply "$PATCH_DIR/$p"
  echo "  APPLIED OK: $p"
done
git -C "$WORK" diff --check
git -C "$WORK" diff --stat | tail -n 5

# Ensure src-snapshot exists transiently for sub-scripts if already cleaned
CREATED_SNAP=0
if [ ! -d "$ROOT/src-snapshot/.git" ]; then
  CREATED_SNAP=1
  cp -a "$WORK" "$ROOT/src-snapshot"
  git -C "$ROOT/src-snapshot" reset --hard -q HEAD
fi

echo "=== [3/7] Worker 2: Arbiter, Power OTG/Wake/Mux (03) & piano-usbc-ctl (06) ==="
bash "$ROOT/arbiter/build_and_test.sh"

"$CC" -std=c11 -Wall -Wextra -Werror -I"$WORK/package/PianoPower" -I"$WORK/package/include" -c "$WORK/package/PianoPower/ChargePolicy.c" -o "$BIN/pp/ChargePolicy.o"
"$CC" -std=c11 -Wall -Wextra -Werror -I"$WORK/package/PianoPower" -I"$WORK/package/include" -c "$WORK/package/PianoPower/PianoMca.c" -o "$BIN/pp/PianoMca.o"
"$CC" -std=c11 -Wall -Wextra -Werror -I"$WORK/package/PianoPower" -c "$WORK/package/PianoPower/ChargePumpSession.c" -o "$BIN/pp/ChargePumpSession.o"
"$CC" -std=c11 -Wall -Wextra -Werror -c "$WORK/package/PianoPower/QcomQrtr.c" -o "$BIN/pp/QcomQrtr.o"
for t in contract_host contract_init_host battery_host cp_driver_host; do
  "$CXX" -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$WORK/package/PianoPower" -I"$WORK/package/include" \
    "$WORK/package/PianoPower/tests/$t.cpp" -o "$BIN/pp/$t"
  "$BIN/pp/$t" >/dev/null
  echo "  PianoPower $t: PASS"
done
"$CXX" -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I"$WORK/package/PianoPower" -I"$WORK/package/include" \
  "$WORK/package/PianoPower/tests/policy_host.cpp" "$BIN/pp/ChargePolicy.o" -o "$BIN/pp/policy_host"
"$BIN/pp/policy_host" >/dev/null
echo "  PianoPower policy_host: PASS"
"$CXX" -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I"$WORK/package/PianoPower" -I"$WORK/package/include" \
  "$WORK/package/PianoPower/tests/power_host.cpp" "$BIN/pp/PianoMca.o" "$BIN/pp/ChargePolicy.o" "$BIN/pp/QcomQrtr.o" -o "$BIN/pp/power_host"
"$BIN/pp/power_host" >/dev/null
echo "  PianoPower power_host: PASS"
"$CXX" -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I"$WORK/package/PianoPower" -I"$WORK/package/include" \
  "$WORK/package/PianoPower/tests/cp_session_host.cpp" "$BIN/pp/ChargePumpSession.o" "$BIN/pp/ChargePolicy.o" -o "$BIN/pp/cp_session_host"
"$BIN/pp/cp_session_host" >/dev/null
echo "  PianoPower cp_session_host: PASS"

echo "=== [4/7] Worker 3: USB Host, SMMU Stage-1, DWC3 & xHCI Suites ==="
bash "$ROOT/usb-host/run_tests.sh"
"$CXX" -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I"$WORK/package/PianoDwc3" -I"$WORK/package/PianoUsbHost" -I"$WORK/package/PianoPower" -I"$WORK/package/include" -I"$WORK/package/common" \
  "$WORK/package/PianoDwc3/tests/dwc3_composite_churn_stress_host.cpp" -o "$BIN/dwc3_churn"
"$BIN/dwc3_churn"
python3 "$WORK/package/PianoDwc3/tests/test_piano_usbnet_tx.py"

echo "=== [5/7] Worker 4: DP / HDMI, Audio SDP & Live v13.19 PianoDpu Cursor Yield ==="
bash "$ROOT/dp-hdmi/run_tests.sh"

echo "=== [6/7] Stacked 01..06 Cross-Kext Darwin arm64e Compiles, Imports, ABI & Hygiene Gates ==="
export PIANO_K27_TREE="$SRC_REPO/out/k273/k27-tree"
export K27_KERNEL="$PIANO_K27_TREE/out/k27/kernel-k273-0079-s0001-v13.17-native.macho"
mkdir -p "$BIN/kexts/PianoPower/gen"
printf '#pragma once\n#define PIANO_POWER_MIPPS_FILE 0\n' > "$BIN/kexts/PianoPower/gen/PianoPowerMippsFile.h"

# 6a. Build ARMPlatformStandIn, PianoPower, PianoUsbHost, PianoDwc3, PianoDp against combined 01..06 $WORK
python3 "$WORK/tooling/k27/build-native-kext.py" ARMPlatformStandIn \
  "$WORK/package/ARMPlatformStandIn/ARMPlatformStandIn.cpp" \
  "$WORK/package/ARMPlatformStandIn/UsbCableKeys.cpp" \
  "$WORK/package/PianoUsbHostStandIn/PianoUsbHostStandIn.cpp" \
  "$WORK/package/ARMPlatformStandIn/DiagnosticDataStandIn.cpp" \
  "$WORK/package/ARMPlatformStandIn/SepManagerStandIn.cpp" \
  "$WORK/package/ARMPlatformStandIn/KeyStoreStandIn.cpp" \
  "$WORK/package/ARMPlatformStandIn/Sm8750SmmuLock.cpp" \
  "$WORK/tooling/k27/NativeKextGlue.cpp" --out "$BIN/kexts/ARMPlatformStandIn" --obj "k27-native-obj"

python3 "$WORK/tooling/k27/build-native-kext.py" PianoPower \
  "$WORK/package/PianoPower/PianoPower.cpp" "$WORK/package/PianoPower/PianoAdsp.cpp" "$WORK/package/PianoPower/PianoBattery.cpp" \
  "$WORK/tooling/k27/NativeKextGlue.cpp" "$WORK/package/PianoPower/PianoMca.c" "$WORK/package/PianoPower/ChargePolicy.c" \
  "$WORK/package/PianoPower/ChargePumpSession.c" "$WORK/package/PianoPower/PianoQrtr.c" "$WORK/package/PianoPower/PianoAdspFirmware.c" \
  "$WORK/package/PianoPower/QcomSmem.c" "$WORK/package/PianoPower/QcomSmp2p.c" "$WORK/package/PianoPower/QcomGlink.c" \
  "$WORK/package/PianoPower/QcomQmp.c" "$WORK/package/PianoPower/QcomRpmh.c" "$WORK/package/PianoPower/QcomMdt.c" \
  "$WORK/package/PianoPower/QcomQrtr.c" "$WORK/package/PianoPower/QrtrPorts.c" "$WORK/package/PianoPower/PortEvents.c" \
  "$WORK/package/PianoPower/FatVolume.c" "$WORK/package/PianoPower/Sm8750Scm.c" "$WORK/package/PianoPower/UsbcRelay.c" \
  "$WORK/package/PianoPower/PianoUsbcRelay.cpp" "$WORK/package/PianoPower/ChargeMipps.c" \
  -I "$WORK/package/PianoPower" -I "$BIN/kexts/PianoPower/gen" --out "$BIN/kexts/PianoPower" --obj "k27-native-obj"

python3 "$WORK/tooling/k27/build-native-kext.py" PianoUsbHost \
  "$WORK/package/PianoUsbHost/PianoUsbHost.cpp" "$WORK/tooling/k27/NativeKextGlue.cpp" \
  -I "$WORK/package/PianoUsbHost" -I "$WORK/package/PianoDwc3" -I "$WORK/package/PianoPower" -I "$WORK/package/include" \
  --out "$BIN/kexts/PianoUsbHost" --obj "k27-native-obj"

ln -sfn "$SRC_REPO/package/PianoKeyboard" "$WORK/package/PianoKeyboard"
ln -sfn "$SRC_REPO/package/PianoBacklight" "$WORK/package/PianoBacklight"
ln -sfn "$SRC_REPO/package/PianoBluetooth" "$WORK/package/PianoBluetooth"
python3 "$WORK/tooling/k27/build-native-kext.py" PianoDwc3 \
  "$WORK/package/PianoDwc3/PianoDwc3.cpp" "$WORK/package/PianoDwc3/PianoUsbNet.cpp" "$WORK/tooling/k27/NativeKextGlue.cpp" \
  -I "$WORK/package/PianoDwc3" -I "$WORK/package/PianoKeyboard" -I "$WORK/package/PianoBacklight" \
  -I "$WORK/package/PianoBluetooth" -I "$WORK/package/PianoPower" -I "$WORK/package/include" \
  -I "$PIANO_K27_TREE/out/x12377/inc-hid" -I "$PIANO_K27_TREE/out/x12377/inc-net-piano" \
  -I "$PIANO_K27_TREE/out/x12377/inc-gfx" -I "$PIANO_K27_TREE/out/x12377/storage-abi/include" \
  -D U:TARGET_OS_OSX -D TARGET_OS_OSX=1 --out "$BIN/kexts/PianoDwc3" --obj "k27-native-obj"

python3 "$WORK/tooling/k27/build-native-kext.py" PianoDp \
  "$WORK/package/PianoDp/PianoDp.cpp" "$WORK/tooling/k27/NativeKextGlue.cpp" \
  -I "$WORK/package/PianoDp" -I "$WORK/package/PianoDpu" -I "$WORK/package/PianoUsbHost" \
  -I "$WORK/package/PianoDwc3" -I "$WORK/package/include" --out "$BIN/kexts/PianoDp" --obj "k27-native-obj"

# 6b. Cross-kext import checks against live kernel Mach-O (zero unresolved imports)
python3 "$WORK/tooling/k27/check-kext-imports.py" "$BIN/kexts/PianoPower/objects.json" "$K27_KERNEL" \
  --library-prefix _native_ufs_part_ --library-prefix _sm8750_rpmh_drv2_owner --library-prefix _sm8750_scm_owner \
  --library-prefix _piano_spmi_words --library-prefix _piano_a830_llcc_audit_wait --library-prefix _piano_a830_llcc_island4_run
python3 "$WORK/tooling/k27/check-kext-imports.py" "$BIN/kexts/PianoUsbHost/objects.json" "$K27_KERNEL" \
  --library-prefix _piano_usbc_ --library-prefix _piano_port_ --library-prefix _piano_spmi_words \
  --library-prefix _sm8750_apps_smmu_owner
python3 "$WORK/tooling/k27/check-kext-imports.py" "$BIN/kexts/PianoDwc3/objects.json" "$K27_KERNEL" \
  --library-prefix __ZN11IOHIDDevice --library-prefix __ZNK11IOHIDDevice --library-prefix __ZTV11IOHIDDevice \
  --library-prefix __ZN20IOEthernetController --library-prefix __ZNK20IOEthernetController --library-prefix __ZTV20IOEthernetController \
  --library-prefix __ZN19IONetworkController --library-prefix __ZNK19IONetworkController --library-prefix __ZN15IONetworkMedium \
  --library-prefix __ZN18IONetworkInterface --library-prefix __ZN19IOEthernetInterface --library-prefix __ZN18IOBasicOutputQueue \
  --library-prefix _sm8750_gcc_vote_owner --library-prefix _sm8750_rpmh_drv2_owner --library-prefix _sm8750_apps_smmu_owner \
  --library-prefix _piano_spmi_words
python3 "$WORK/tooling/k27/check-kext-imports.py" "$BIN/kexts/PianoDp/objects.json" "$K27_KERNEL" \
  --library-prefix _piano_port_ --library-prefix _piano_adsp_ --library-prefix _piano_dio4485_

# 6c. Verify _sm8750_apps_smmu_owner exported + ZERO _arm_vm_excluded_range / _arm_vm_outside_range undefined refs
llvm-nm -g "$BIN/kexts/ARMPlatformStandIn/Sm8750SmmuLock.o" | grep -q "_sm8750_apps_smmu_owner"
! llvm-nm -u "$BIN/kexts/PianoDwc3/PianoDwc3.o" "$BIN/kexts/PianoUsbHost/PianoUsbHost.o" | grep -E "arm_vm_excluded_range|arm_vm_outside_range"

# 6d. Verify 0 stale baseline references across active patches, REBASE-MANIFEST, and scripts
! grep -rnE "db""63836|00-upstream-backport-""manifest" \
  "$PATCH_DIR"/0[1-6]-*.patch \
  "$ROOT/usb-host/run_tests.sh" "$ROOT/dp-hdmi/run_tests.sh" "$ROOT/arbiter/build_and_test.sh" "$ROOT/verify_all.sh"

# 6e. Verify < 220 B IOLog/note across ALL 6 patches 01..06
python3 - "$PATCH_DIR" <<'PY'
import pathlib, re, sys
pdir = pathlib.Path(sys.argv[1])
checked = 0
for p in sorted(pdir.glob("0[1-6]-*.patch")):
    lines = p.read_text().splitlines()
    for idx, line in enumerate(lines):
        if line.startswith('+') and not line.startswith('+++') and re.search(r'\b(IOLog|note)\s*\(', line[1:]):
            j, acc = idx, line[1:]
            while ');' not in acc and j + 1 < len(lines) and lines[j + 1].startswith('+'):
                j += 1; acc += ' ' + lines[j][1:]
            for call in re.finditer(r'\b(?:IOLog|note)\s*\(\s*((?:"(?:\\.|[^"\\])*"\s*)+)', acc):
                lit = ''.join(re.findall(r'"((?:\\.|[^"\\])*)"', call.group(1)))
                checked += 1
                assert len(lit) < 220, f"Log >= 220 B in {p.name}: {len(lit)}B -> {lit}"
print(f"Combined IOLog/note gate OK: {checked} added calls across 01..06 all < 220 B")
PY

if [ "$CREATED_SNAP" -eq 1 ]; then
  rm -rf "$ROOT/src-snapshot"
fi

echo "=== [7/7] 4K arm64e piano-usbc-ctl & Final Live-SRC Read-Only Integrity Check ==="
SIGN4K="~/piano-macos-build/bin/sign_macho_4k.py"
CTL="$ROOT/arbiter/piano-usbc-ctl"
python3 "$SIGN4K" --verify "$CTL"
CDHASH="$(python3 "$SIGN4K" --verify --cdhash "$CTL" | tail -n 1)"
SHA256="$(sha256sum "$CTL" | awk '{print $1}')"
echo "piano-usbc-ctl verified: SHA256=$SHA256 CDHASH=$CDHASH"

SRC_STATUS_END="$(git -C "$SRC_REPO" status --short | sha256sum | awk '{print $1}')"
[ "$SRC_STATUS_BEFORE" = "$SRC_STATUS_END" ] || { echo "ERROR: Live SRC mutated!" >&2; exit 1; }
echo "Live SRC read-only untouched parity confirmed ($SRC_STATUS_END)"
echo "ALL_UNIFIED_VERIFICATION_GATES_PASSED"
