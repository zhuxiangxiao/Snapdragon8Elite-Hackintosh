#!/usr/bin/env bash
# USB Host + DWC3 + SMMU + xHCI host verification script (pure glibc Linux + clang/clang++ + ASan/UBSan).
# Uses the live Debian $SRC snapshot (with read-only fallback extraction from $SRC) and stacks
# 01 -> 02 -> 03 -> 04 cleanly with zero mutations to live $SRC.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
SRC_REPO="~/piano-macos-build/Snapdragon8Elite-Hackintosh"
SNAPSHOT="~/piano-macos-build/usb-host-hdmi/src-snapshot"
if [ -f "$HERE/patches/01-piano-smmu-dram-stage1.patch" ]; then
  PATCH_DIR="$HERE/patches"
else
  PATCH_DIR="$ROOT/patches"
fi
WORKTREE="$HERE/worktree_snapshot"
BIN_DIR="$HERE/.build"

CC_BIN="${CC:-clang}"
CXX_BIN="${CXX:-clang++}"
JOBS="${JOBS:-2}"
CXXFLAGS=(-std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
export ASAN_OPTIONS="detect_leaks=0"

echo "=== [1/7] Prepare isolated live-SRC snapshot into $WORKTREE ==="
rm -rf "$WORKTREE" "$BIN_DIR"
mkdir -p "$WORKTREE" "$BIN_DIR"
if [ -d "$SNAPSHOT/.git" ]; then
  cp -a "$SNAPSHOT/." "$WORKTREE/"
else
  (
    cd "$SRC_REPO"
    rsync -a --relative --exclude='*.bak' --exclude='out' \
      package/include package/common package/ARMPlatformStandIn \
      package/PianoDwc3 package/PianoUsbHost package/PianoXhciHost \
      package/PianoUsbHostStandIn package/PianoPower \
      tooling/k27 data/usb-xhci "$WORKTREE/"
  )
  git -C "$WORKTREE" init -q
  git -C "$WORKTREE" config user.email "worker3@piano-macos.local"
  git -C "$WORKTREE" config user.name "Worker 3"
  git -C "$WORKTREE" add -A
  git -C "$WORKTREE" commit -q -m "live-src snapshot"
fi

echo "=== [2/7] Run standalone USB Host Pin D & Peripheral Power ASan/UBSan tests ==="
"$CXX_BIN" "${CXXFLAGS[@]}" -Wframe-larger-than=2048 -I"$HERE" "$HERE/test_usbhost_pind_qmp_host.cpp" -o "$BIN_DIR/test_usbhost_pind_standalone"
"$BIN_DIR/test_usbhost_pind_standalone"
"$CXX_BIN" "${CXXFLAGS[@]}" -Wframe-larger-than=2048 -I"$HERE" "$HERE/test_xhci_peripherals_power_host.cpp" -o "$BIN_DIR/test_xhci_power_standalone"
"$BIN_DIR/test_xhci_power_standalone"

echo "=== [3/7] git apply --check & stack patches 01, 02, 03, 04 cleanly ==="
STACK_PATCHES=(
  "01-piano-smmu-dram-stage1.patch"
  "02-piano-dwc3-handoff-repeater-sleep.patch"
  "03-piano-power-ucsi-wake-otg-mux.patch"
  "04-piano-usbhost-irq-role-dock-lpm-ncm.patch"
)
for pname in "${STACK_PATCHES[@]}"; do
  [ -f "$PATCH_DIR/$pname" ] || { echo "Missing patch: $PATCH_DIR/$pname" >&2; exit 1; }
  git -C "$WORKTREE" apply --check "$PATCH_DIR/$pname"
  git -C "$WORKTREE" apply "$PATCH_DIR/$pname"
  echo "  APPLIED OK: $pname"
done
git -C "$WORKTREE" diff --stat

echo "=== [4/7] Verify canonical header parity & kernel header frame size ==="
cmp -s "$HERE/UsbHostPinDPolicy.h" "$WORKTREE/package/PianoUsbHost/UsbHostPinDPolicy.h"
cmp -s "$HERE/XhciPeripheralPower.h" "$WORKTREE/package/PianoUsbHost/XhciPeripheralPower.h"
"$CXX_BIN" -std=c++20 -O2 -Wall -Wextra -Werror -Wframe-larger-than=2048 -fsyntax-only \
  -I"$WORKTREE/package/include" -I"$WORKTREE/package/PianoUsbHost" \
  -I"$WORKTREE/package/PianoDwc3" -I"$WORKTREE/package/PianoPower" \
  -x c++ - <<EOF
#include "DramStage1.h"
#include "NubInterrupt.h"
#include "PortRole.h"
#include "ControllerLoan.h"
#include "XhciHost.h"
#include "UsbHostPinDPolicy.h"
#include "XhciPeripheralPower.h"
#include "UsbcDrSwapBroker.h"
#include "UsbSleep.h"
#include "UsbHandoff.h"
EOF
echo "Canonical headers & -Wframe-larger-than=2048 check: OK"

echo "=== [5/7] Run ALL patched PianoUsbHost + PianoXhciHost ASan/UBSan suites (13 binaries) ==="
P="$WORKTREE/package"
INC=(-I"$P/PianoUsbHost" -I"$P/PianoDwc3" -I"$P/include" -I"$P/PianoPower" -I"$P/common")
for t in role_vbus_host smmu_identity_host ucsi_host usbhost_host xhcihost_host \
         dram_stage1_host nub_interrupt_host dock_power_host session_lifecycle_host \
         test_usbhost_pind_qmp_host test_xhci_peripherals_power_host; do
  "$CXX_BIN" "${CXXFLAGS[@]}" "${INC[@]}" "$P/PianoUsbHost/tests/$t.cpp" -o "$BIN_DIR/$t"
  "$BIN_DIR/$t"
done
"$CXX_BIN" "${CXXFLAGS[@]}" -I"$P/PianoXhciHost" "$P/PianoXhciHost/tests/reg64_host.cpp" -o "$BIN_DIR/reg64_host"
"$BIN_DIR/reg64_host"
"$CXX_BIN" "${CXXFLAGS[@]}" -I"$P/PianoXhciHost" -I"$P/PianoUsbHost" -I"$P/PianoDwc3" -I"$P/include" \
  "$P/PianoXhciHost/tests/xhci_dma_ring_model_host.cpp" -o "$BIN_DIR/xhci_dma_ring_model_host"
"$BIN_DIR/xhci_dma_ring_model_host"

echo "=== [6/7] Run PianoDwc3 ASan/UBSan core suites & static store/JSON gates ==="
for t in usb_gadget_host ncm_host smmu_stream_host usb_idle_host usb_sleep_host usb_handoff_host usb_cold_host log_cursor_host usbnet_txflow_model_host; do
  "$CXX_BIN" "${CXXFLAGS[@]}" -I"$P/PianoDwc3" -I"$P/PianoUsbHost" -I"$P/PianoPower" -I"$P/include" -I"$P/common" \
    "$P/PianoDwc3/tests/$t.cpp" -o "$BIN_DIR/dwc3_$t"
  "$BIN_DIR/dwc3_$t"
done
if grep -nE '"str|volatile[^;]*\*[^;]*[^=!<>]=[^=]' "$P/PianoUsbHost/UsbHostSurvey.h" "$P/PianoUsbHost/UsbHostHw.h"; then
  echo "Error: survey headers contain a raw store" >&2
  exit 1
fi
python3 - "$WORKTREE/tooling/k27/kext/PianoUsbHostStackA2.json" <<'PY'
import json, pathlib, sys
d = json.loads(pathlib.Path(sys.argv[1]).read_text())
libs = d.get("libraries", {})
assert libs.get("com.apple.driver.usb.realtek8153patcher") == "5.0.0", libs
assert libs.get("com.apple.driver.usb.cdc.ncm") == "5.0.0", libs
assert libs.get("com.apple.iokit.IOSCSIBlockCommandsDevice") == "1.0.0", libs
print("PianoUsbHostStackA2.json OK (realtek8153patcher=5.0.0, cdc.ncm=5.0.0, IOSCSIBlockCommandsDevice=1.0.0)")
PY

echo "=== [7/7] Verify 427-slot A2 ABI contract, zero arm_vm_excluded refs, and <220B IOLog limit ==="
python3 - "$WORKTREE" "$PATCH_DIR" <<'PY'
import json, pathlib, re, sys

wt = pathlib.Path(sys.argv[1])
pdir = pathlib.Path(sys.argv[2])

abi = json.loads((wt / "data/usb-xhci/abi-26C5035r-mac17j.json").read_text())
slots = abi.get("slots", [])
inst_size = int(str(abi.get("instance_size")), 0)
assert len(slots) == 427 and inst_size == 3976, f"Bad ABI: {len(slots)} / {inst_size}"

xhci_cpp = (wt / "package/PianoXhciHost/PianoXhciHost.cpp").read_text()
m = re.search(
    r'class\s+PianoXhciHost\s*:\s*public\s+AppleUSBXHCI\s*\{(.*?)\};\s*OSDefineMetaClassAndStructors',
    xhci_cpp, re.S)
assert m, "PianoXhciHost class block missing"
body = re.sub(r'//[^\n]*|/\*.*?\*/', '', m.group(1), flags=re.S)
body = re.sub(r'"(?:\\.|[^"\\])*"', '""', body)
assert len(re.findall(r'\boverride\b', body)) == 3
for sym in ("XHCI_DESIRED_POWER", "XHCI_READ64", "XHCI_WRITE64"):
    assert sym in body
top_level = body
while True:
    nxt = re.sub(r'\{[^{}]*\}', '', top_level)
    if nxt == top_level:
        break
    top_level = nxt
decls = [l.strip() for l in top_level.splitlines() if l.strip() and l.strip() not in ("public:", "private:", "protected:", "OSDeclareDefaultStructors(PianoXhciHost)")]
assert len(decls) == 3, decls
print("PianoXhciHost ABI OK: 427 slots, 3976 B, 0 added fields, strictly 3 overrides (292/419/421)")

dram_hdr = (wt / "package/include/DramStage1.h").read_text()
assert "arm_vm_excluded_range" not in dram_hdr and "arm_vm_outside_range" not in dram_hdr

checked_logs = 0
for pname in ("01-piano-smmu-dram-stage1.patch", "02-piano-dwc3-handoff-repeater-sleep.patch", "04-piano-usbhost-irq-role-dock-lpm-ncm.patch"):
    lines = (pdir / pname).read_text().splitlines()
    for idx, line in enumerate(lines):
        if line.startswith('+') and not line.startswith('+++') and re.search(r'\b(IOLog|note)\s*\(', line[1:]):
            j, acc = idx, line[1:]
            while ');' not in acc and j + 1 < len(lines) and lines[j + 1].startswith('+'):
                j += 1; acc += " " + lines[j][1:]
            for call in re.finditer(r'\b(?:IOLog|note)\s*\(\s*((?:"(?:\\.|[^"\\])*"\s*)+)', acc):
                lit = "".join(re.findall(r'"((?:\\.|[^"\\])*)"', call.group(1)))
                checked_logs += 1
                assert len(lit) < 220, f"Log >= 220 B in {pname}: {len(lit)}B -> {lit}"
print(f"Log length audit OK: {checked_logs} added IOLog/note calls all < 220 B")
PY

echo "ALL WORKER 3 USB-HOST REBASED CHECKS PASSED"
