#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Live-hardware full regression probe (~10 s) for the macOS 27.3 tablet: the 12
# critical hardware/system invariants as a structured PASS/FAIL table. Run it on
# the tablet itself, or pipe it through ssh/usb-shell (`bash -s < tools/live-regression-probe.sh`).
# Exit 0 only when every check passes; any FAIL exits non-zero. Pure bash, no compilation.
set -u

fails=0
results=()

add_result() { results+=("$1|$2|$3"); }

# bounded <seconds> <command...>: run with a wall-clock kill bound (macOS has no coreutils timeout).
bounded() {
  local secs=$1; shift
  "$@" & local pid=$!
  ( sleep "$secs" && kill "$pid" 2>/dev/null ) >/dev/null 2>&1 & local watcher=$!
  wait "$pid" 2>/dev/null
  local rc=$?
  kill "$watcher" 2>/dev/null
  wait "$watcher" 2>/dev/null
  return $rc
}

# ---- 1. Available RAM (adopted window >= 22 GiB, else >= 20 GiB) ----
mem_mode=$(sysctl -n kern.bootargs 2>/dev/null | grep -o 'piano-mem-mode=[a-z0-9]*' | head -1 | cut -d= -f2)
[ -n "$mem_mode" ] || mem_mode=$(ioreg -r -p IODeviceTree -n chosen -l -d 1 2>/dev/null | grep -o 'piano-mem-mode=[a-z0-9]*' | head -1 | cut -d= -f2)
mem=$(sysctl -n hw.memsize 2>/dev/null || echo 0)
if [ "$mem_mode" = "adopted" ]; then need=23622320128; else need=21474836480; fi
if [ "$mem" -ge "$need" ] 2>/dev/null; then
  add_result PASS "01 RAM" "hw.memsize=$mem >= $need (mem-mode=${mem_mode:-default})"
else
  add_result FAIL "01 RAM" "hw.memsize=$mem < $need (mem-mode=${mem_mode:-default})"
fi

# ---- 2. USB Host A2 (our PianoXhciHost controller registered) ----
if ioreg -rc PianoXhciHost 2>/dev/null | grep -q "class PianoXhciHost"; then
  add_result PASS "02 USB Host A2" "PianoXhciHost registered (A2 controller live)"
else
  usb_host=$(ioreg -rc PianoUsbHost 2>/dev/null || true)
  usb_tree=$(ioreg -l -d 1 2>/dev/null || true)
  if { printf '%s' "$usb_host" | grep -q "PianoUsbUcsiSharedA2c" || printf '%s' "$usb_host" | grep -q "piano-usbhost-handoff"; } \
     && printf '%s' "$usb_tree" | grep -q '"PianoXhciHost"='; then
    add_result PASS "02 USB Host A2" "device role armed (PianoUsbHost handoff + PianoXhciHost service)"
  else
    add_result FAIL "02 USB Host A2" "PianoXhciHost not registered and device role not armed"
  fi
fi

# ---- 3. lifs active (diskutil list returns within 5 s) ----
if bounded 5 /usr/sbin/diskutil list >/dev/null 2>&1; then
  add_result PASS "03 lifs active" "diskutil list returned within 5 s"
else
  add_result FAIL "03 lifs active" "diskutil list timed out or failed (>5 s)"
fi

# ---- 4. SoftwareAES FairPlay diag (aes_reg=1) ----
diag=$(sysctl machdep.piano_fairplay_diag 2>/dev/null || true)
if printf '%s' "$diag" | grep -q "aes_reg=1"; then
  add_result PASS "04 SoftwareAES FairPlay" "$diag"
else
  add_result FAIL "04 SoftwareAES FairPlay" "machdep.piano_fairplay_diag missing or aes_reg!=1: ${diag:-<none>}"
fi

# ---- 5. Audio & Siri (published Internal Microphone + Internal Speakers) ----
audio=$(bounded 8 /usr/sbin/system_profiler SPAudioDataType 2>/dev/null || true)
if printf '%s' "$audio" | grep -q "Internal Microphone" && printf '%s' "$audio" | grep -q "Internal Speakers"; then
  add_result PASS "05 Audio & Siri" "Internal Microphone + Internal Speakers published"
else
  add_result FAIL "05 Audio & Siri" "SPAudioDataType lacks Internal Microphone or Internal Speakers"
fi

# ---- 6. Wi-Fi primary interface (en0) ----
if networksetup -listallhardwareports 2>/dev/null | grep -B2 "Device: en0" | grep -q "Wi-Fi"; then
  add_result PASS "06 Wi-Fi primary" "en0 is the Wi-Fi hardware port"
else
  add_result FAIL "06 Wi-Fi primary" "en0 is not a Wi-Fi port"
fi

# ---- 7. Bluetooth (piano_bt_lerdy = 1) ----
lerdy=$(sysctl -n machdep.piano_bt_lerdy 2>/dev/null || echo "")
if [ "$lerdy" = "1" ]; then
  add_result PASS "07 Bluetooth" "machdep.piano_bt_lerdy=1"
else
  add_result FAIL "07 Bluetooth" "machdep.piano_bt_lerdy=${lerdy:-<none>} != 1"
fi

# ---- 8. Display 120 Hz zero-copy (piano-dpu-refresh-hz = 120) ----
dpu=$(ioreg -rc PianoDpu 2>/dev/null || true)
if printf '%s' "$dpu" | grep -q '"piano-dpu-refresh-hz" = 120'; then
  add_result PASS "08 Display 120 Hz" "piano-dpu-refresh-hz=120 on PianoDpu"
else
  add_result FAIL "08 Display 120 Hz" "PianoDpu lacks piano-dpu-refresh-hz=120"
fi

# ---- 9. Metal V2 (restricted bundle flag + GPU tier ready) ----
bundle_attr=$(ls -ldO /Library/GPUBundles/NativeAdrenoMetalV2.bundle 2>/dev/null || true)
tier=$(sysctl machdep.piano_gpu_tier 2>/dev/null || true)
gpu_ws=$(sysctl -n machdep.piano_gpu_v2_ws 2>/dev/null || true)
gpu_busy=$(sysctl machdep.piano_gpu_busy 2>/dev/null || true)
if printf '%s' "$bundle_attr" | grep -q "restricted" && { printf '%s' "$tier" | grep -q "state=ready" ||
   { [ "$mem_mode" = adopted ] && printf '%s' "$tier" | grep -q "state=absent" && [ "$gpu_ws" = 1 ] && printf '%s' "$gpu_busy" | grep -Eq 'submits [1-9][0-9]*'; }; }; then
  add_result PASS "09 Metal V2" "bundle restricted + GPU ready (tier/ws/submits)"
else
  add_result FAIL "09 Metal V2" "bundle flag or GPU tier not ready: ${bundle_attr:-<none>} / ${tier:-<none>}"
fi

# ---- 10. PianoTouch registered (piano-touch-stage = 7) ----
touch=$(ioreg -rc PianoTouch 2>/dev/null || true)
if printf '%s' "$touch" | grep -q '"piano-touch-stage" = 7'; then
  add_result PASS "10 PianoTouch" "piano-touch-stage=7"
else
  add_result FAIL "10 PianoTouch" "PianoTouch lacks piano-touch-stage=7"
fi

# ---- 11. PianoCamera registered ----
if ioreg -rc PianoCamera 2>/dev/null | grep -q "class PianoCamera"; then
  add_result PASS "11 PianoCamera" "PianoCamera registered"
else
  add_result FAIL "11 PianoCamera" "PianoCamera not in the registry"
fi

# ---- 12. Persistent Data + APFS volume groups ----
boot_args_all="$(sysctl -n kern.bootargs 2>/dev/null || true) $(ioreg -r -p IODeviceTree -n chosen -l -d 1 2>/dev/null || true)"
ram_block=$(ioreg -rc NativeRamBlock -l 2>/dev/null || true)
vg_out=$(bounded 5 /usr/sbin/diskutil apfs listVolumeGroups 2>/dev/null)
vg_rc=$?
if printf '%s' "$boot_args_all" | grep -Eq '(^|[[:space:]"])data-persist=2([[:space:]"]|$)' \
   && printf '%s' "$ram_block" | grep -Eq '"Errors \(Read\)"[[:space:]]*=[[:space:]]*0([^0-9]|$)' \
   && printf '%s' "$ram_block" | grep -Eq '"Errors \(Write\)"[[:space:]]*=[[:space:]]*0([^0-9]|$)' \
   && df /System/Volumes/Data >/dev/null 2>&1 \
   && [ "$vg_rc" -eq 0 ] \
   && printf '%s' "$vg_out" | grep -q "Volume Group" \
   && ! printf '%s' "$vg_out" | grep -q "No APFS Volume Groups"; then
  add_result PASS "12 Persistent Data + APFS" "data-persist=2 + NativeRamBlock read/write errors=0 + Data mounted + listVolumeGroups ok"
else
  add_result FAIL "12 Persistent Data + APFS" "data-persist=2, NativeRamBlock errors, Data mount, or listVolumeGroups failed"
fi

# ---- structured table ----
echo "== live-regression-probe: 12 hardware/system invariants =="
for row in "${results[@]}"; do
  status=${row%%|*}
  rest=${row#*|}
  name=${rest%%|*}
  detail=${rest#*|}
  printf '%-4s  %-28s  %s\n' "$status" "$name" "$detail"
  [ "$status" = FAIL ] && fails=$((fails + 1))
done
echo "== summary: $(( ${#results[@]} - fails )) PASS / $fails FAIL =="
[ "$fails" -eq 0 ]
