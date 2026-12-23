#!/usr/bin/env bash
# W4 USB Host + HDMI/DP — Debian READ-ONLY golden baseline + patch conflict check.
# Run ON Debian (piano@piano-debian) only after COORDINATION-BOARD HARDWARE_STATE == DEBIAN_ONLINE.
# Writes ONLY under ~/piano-macos-build/usb-host-hdmi/. Never modifies $SRC, never builds,
# never touches fastboot/COM, never writes sysfs/debugfs. git usage is limited to apply --check / status / log.
set -u
W4=~/piano-macos-build/usb-host-hdmi
SRC=${SRC:-~/piano-macos-build/Snapdragon8Elite-Hackintosh}
TS=$(date +%Y%m%d-%H%M%S)
OUT=$W4/baseline/$TS
mkdir -p "$OUT"
run() { local f=$1; shift; { echo "### $*"; timeout 10 "$@" 2>&1; echo "### rc=$?"; } >>"$OUT/$f"; }
catf() { local f=$1; shift; for p in "$@"; do [ -r "$p" ] && { echo "== $p"; timeout 3 cat "$p" 2>&1; }; done >>"$OUT/$f"; }

# ---- A. System / DT identity ----
run sys.txt uname -a
catf sys.txt /proc/device-tree/model /proc/device-tree/compatible /proc/cmdline

# ---- B. DWC3 / xHCI runtime ----
run dwc3.txt bash -c 'ls -la /sys/bus/platform/drivers/dwc3* /sys/bus/platform/drivers/xhci-hcd 2>/dev/null'
for d in /sys/bus/platform/devices/*usb* /sys/bus/platform/devices/*dwc3*; do
  [ -e "$d" ] || continue
  catf dwc3.txt "$d"/uevent "$d"/mode "$d"/role "$d"/power/runtime_status
  catf dwc3.txt "$d"/of_node/compatible "$d"/of_node/reg "$d"/of_node/interrupts "$d"/of_node/iommus
  catf dwc3.txt "$d"/of_node/dr_mode "$d"/of_node/maximum-speed
done
for r in /sys/class/usb_role/*; do catf dwc3.txt "$r"/role; done
run dwc3.txt lsusb -t
run dwc3.txt bash -c 'dmesg | grep -iE "dwc3|xhci|usb[0-9]|eud|repeater|eusb2" | tail -200'

# ---- C. Type-C / UCSI / PD ----
for p in /sys/class/typec/*; do
  catf typec.txt "$p"/data_role "$p"/power_role "$p"/orientation "$p"/port_type "$p"/usb_typec_revision "$p"/preferred_role
  for a in "$p"/*-partner/* "$p"/port*.*; do catf typec.txt "$a"/svid "$a"/mode "$a"/vdo "$a"/active; done
done
run typec.txt bash -c 'ls -la /sys/class/typec /sys/class/typec_mux /sys/class/typec_switch /sys/class/usb_power_delivery 2>/dev/null'
run typec.txt bash -c 'dmesg | grep -iE "ucsi|pmic_glink|typec|altmode|displayport|dio4485|fsa4480|sc8541" | tail -200'

# ---- D. QMP combo PHY / DP / DRM ----
for d in /sys/bus/platform/devices/*phy*; do
  catf qmp.txt "$d"/of_node/compatible "$d"/of_node/reg "$d"/power/runtime_status
done
run qmp.txt bash -c 'dmesg | grep -iE "qmp|combo|dp_phy|usb43dp|phy-qcom" | tail -200'
for c in /sys/class/drm/card*-*; do catf drm.txt "$c"/status "$c"/enabled "$c"/modes; done
run drm.txt bash -c 'dmesg | grep -iE "msm_dp|dp_display|drm|mdss|dpu" | tail -200'
run drm.txt bash -c 'cat /proc/asound/cards 2>/dev/null'

# ---- E. Clocks / regulators / IRQs (read-only) ----
run irq.txt bash -c 'grep -iE "dwc3|xhci|usb|dp|ucsi|glink" /proc/interrupts'
run clk.txt bash -c 'grep -iE "usb|dp_|qmp|aux" /sys/kernel/debug/clk/clk_summary 2>/dev/null | head -150 || echo no-debugfs'
run reg.txt bash -c 'cat /sys/kernel/debug/regulator/regulator_summary 2>/dev/null | grep -iE "usb|dp|l[0-9]+b" | head -100 || echo no-debugfs'

# ---- F. Patch 01..06 READ-ONLY conflict check vs live $SRC ----
P=$W4/patches
{
  echo "SRC=$SRC"; git -C "$SRC" log -1 --format='%H %cd %s'
  echo "--- patch sha256"; sha256sum "$P"/0[1-6]-*.patch
  BEFORE=$(git -C "$SRC" status --short | sha256sum)
  echo "--- status-before $BEFORE"
  echo "--- stacked check"; cat "$P"/0[1-6]-*.patch | git -C "$SRC" apply --check -v - 2>&1 | tail -40; echo "stacked_rc=${PIPESTATUS[1]}"
  for p in "$P"/0[1-6]-*.patch; do
    git -C "$SRC" apply --check "$p" >/dev/null 2>&1; echo "single $(basename "$p") rc=$?"
  done
  echo "--- 3way-preview (no write)"; cat "$P"/0[1-6]-*.patch | git -C "$SRC" apply --check --3way - 2>&1 | tail -20
  AFTER=$(git -C "$SRC" status --short | sha256sum)
  echo "--- status-after  $AFTER"; [ "$BEFORE" = "$AFTER" ] && echo SRC_UNCHANGED || echo SRC_CHANGED_ALERT
  echo "--- touched files dirty in SRC since 5ba8df86"
  cat "$P"/0[1-6]-*.patch | grep -E '^\+\+\+ b/' | sed 's#^+++ b/##' | sort -u > "$OUT/touched.lst"
  git -C "$SRC" diff --name-only 5ba8df86 -- $(cat "$OUT/touched.lst") 2>&1
  git -C "$SRC" status --short -- $(cat "$OUT/touched.lst") 2>&1
} >"$OUT/patch_check.txt" 2>&1

(cd "$OUT" && sha256sum *.txt > SHA256SUMS)
grep -E 'stacked_rc|single|SRC_' "$OUT/patch_check.txt"
echo "W4_BASELINE_DIR=$OUT"
