#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Pure-Linux zero-Mac end-to-end build orchestrator for Xiaomi Pad 8 Pro (macOS 27.3 26C5035r, 120 Hz).
#
# Replaces the legacy macOS-only tooling/repro/fetch-and-build.sh with a 100% glibc-Linux pipeline:
#   host       Verify Linux host packages, apfs-dkms, mkapfs, ipsw, lzfse, /opt/unixnu-linux
#   sdk        Verify or extract MacOSX*.sdk (default: zero-Apple-ID --fetch-apple-cdn from Apple's public CDN; CLT_PKG=... for an offline local package)
#   inputs     Fetch pinned 27.3 IPSW members, decrypt AEA via `ipsw fw aea`, decompress KC via `lzfse`
#   systemos   Build SystemOS APFS window via make-systemos-linux.sh (10240 MiB default)
#   seed       Build independent Data seed via make-k273-data-seed-linux.sh
#   root       Assemble root.img + standalone trustcache + dynamic GPT plan via make-root-image.sh
#   kernel     Bootstrap k27 native XNU kernel on Linux (bootstrap-k27-linux.sh) + 27.3 relink
#   fd         Build UEFI FD (tooling/firmware/build-fd.sh)
#   kexts      Build all native kexts (tooling/ci/build-kexts.sh)
#   metal      Build & 4K-sign NativeAdrenoMetalV2.bundle (metal-v2/build-bundle-f1-a830-debian.sh)
#   parity     Full-parity userland: PianoStatus.app + Bluetooth Path 1 + Dynamic Island staged (stage-full-parity-linux.sh)
#   image      Stage userland+Metal V2, link KC, inject 3-code ADT, pack 120 Hz RAM image
#   gates      Run all 6 binary hard gates (tools/check-kc-gates.py)
#
# Usage:
#   tooling/linux/build-all-linux.sh [--dry-run] [--check] [STEP...]
#
# Environment:
#   K273_INPUTS        IPSW & rootfs working directory (default: out/inputs/k273)
#   K273_ROOT_PART     Target GPT partition label (default: macos; also supports linux_data)
#   GPT_DEVICE         Block device for dynamic GPT geometry (optional, e.g. /dev/sda)
#   CLT_PKG            Optional offline Apple Command Line Tools .pkg for the `sdk` step (default: zero-Apple-ID --fetch-apple-cdn CDN fetch)
#   MACOS_SDK          Path to MacOSX*.sdk (default: auto-detect $TOOLCHAIN/sdks/MacOSX.sdk, else MacOSX26.1.sdk when present)
#   REMOVE_AEA         1 (default) removes .aea archives once decrypted plain DMG matches pin
#   PIANO_RAM_GB       Target tablet RAM tier: 24 (default), 16, or 12
#   PIANO_DATA_PERSIST 0 (default, volatile safe first boot) or 2 (persistent)
#   PIANO_TOUCH_CALIBRATION  this unit's touch calibration JSON (the kexts step auto-detects it; BOE/CSOT screens need it)
#   SUDO               sudo command prefix for APFS mount steps (default: sudo)
set -euo pipefail

D=$(cd "$(dirname "$0")/../.." && pwd)
cd "$D"

DRY_RUN=0
CHECK_ONLY=0
STEPS=()
while [ $# -gt 0 ]; do
  case "$1" in
    --dry-run) DRY_RUN=1; shift ;;
    --check) CHECK_ONLY=1; shift ;;
    -h|--help)
      sed -n '2,31p' "$0" | sed 's/^# \{0,1\}//'
      exit 0 ;;
    *) STEPS+=("$1"); shift ;;
  esac
done

I=${K273_INPUTS:-$D/out/inputs/k273}
M=$I/26C5035r
R=$I/root
TOOLCHAIN=${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}
RESEARCH=${UNIXNU_RESEARCH:-$D/unixnu-research}
if [ -z "${MACOS_SDK:-}" ]; then
  if [ -d "$TOOLCHAIN/sdks/MacOSX.sdk" ]; then
    MACOS_SDK="$TOOLCHAIN/sdks/MacOSX.sdk"
  elif [ -d "$TOOLCHAIN/sdks/MacOSX26.1.sdk" ]; then
    MACOS_SDK="$TOOLCHAIN/sdks/MacOSX26.1.sdk"
  else
    MACOS_SDK="$TOOLCHAIN/sdks/MacOSX.sdk"
  fi
fi
K273_ROOT_PART=${K273_ROOT_PART:-macos}
PARITY_OUT=${PARITY_OUT:-$D/out/userland/full-parity}
REMOVE_AEA=${REMOVE_AEA:-1}
PIANO_RAM_GB=${PIANO_RAM_GB:-24}
PIANO_DATA_PERSIST=${PIANO_DATA_PERSIST:-0}
SUDO=${SUDO:-sudo}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}

read -r -a SUDO_CMD <<< "$SUDO"

case "$PIANO_RAM_GB" in
  24) RAM_WINDOW=0x540000000 ;;
  16) RAM_WINDOW=0x340000000 ;;
  12) RAM_WINDOW=0x200000000 ;;
  *) echo "Error: PIANO_RAM_GB must be 24, 16, or 12 (got $PIANO_RAM_GB)" >&2; exit 2 ;;
esac

say() { printf '== [build-all-linux] %s\n' "$*"; }

run() {
  local line
  printf -v line '%q ' "$@"
  if [ "$DRY_RUN" = 1 ]; then
    echo "would run: ${line% }"
  else
    echo "run: ${line% }"
    "$@"
  fi
}

step_host() {
  say "host (pure-Linux dependency & toolchain check)"
  run bash tooling/linux/install-host-deps.sh --check
  run bash tools/doctor.sh --mode build
}

step_sdk() {
  say "sdk (MacOSX SDK at $MACOS_SDK)"
  if [ -d "$MACOS_SDK" ]; then
    echo "ok: MacOSX SDK present at $MACOS_SDK"
    return 0
  fi
  if [ -n "${CLT_PKG:-}" ]; then
    run python3 -I tooling/linux/extract-macos-sdk.py "$CLT_PKG" --out "$(dirname "$MACOS_SDK")"
  else
    run python3 -I tooling/linux/extract-macos-sdk.py --fetch-apple-cdn --out "$(dirname "$MACOS_SDK")"
  fi
}

step_inputs() {
  say "inputs (pinned 27.3 IPSW members + Linux ipsw AEA decrypt + lzfse KC)"
  local flags=(--inputs "$I")
  [ "$REMOVE_AEA" = 1 ] && flags+=(--remove-aea)
  if [ "$DRY_RUN" = 1 ]; then
    python3 -I tooling/repro/fetch-ipsw.py --dry-run "${flags[@]}"
  elif [ "$CHECK_ONLY" = 1 ]; then
    python3 -I tooling/repro/fetch-ipsw.py --check --inputs "$I"
  else
    run python3 -I tooling/repro/fetch-ipsw.py "${flags[@]}"
  fi
}

step_systemos() {
  say "systemos (pure-Linux APFS SystemOS window -> $R/systemos.img)"
  if [ "$DRY_RUN" = 0 ]; then
    mkdir -p "$R"
  fi
  if [ ! -f "$R/systemos.img" ]; then
    run "${SUDO_CMD[@]}" bash tooling/k273/make-systemos-linux.sh \
      "$M/141-22233-021.dmg" \
      "$M/141-22145-021.dmg" \
      "$M/141-22106-021.dmg" \
      "$R/systemos.img" \
      "${SYSTEMOS_SIZE_MIB:-10240}"
  else
    echo "ok: $R/systemos.img already present"
  fi
  run "${SUDO_CMD[@]}" python3 -I tooling/repro/volume-manifest.py \
    --image "$R/systemos.img" \
    --json "$R/systemos.manifest.json" \
    --compare tooling/repro/pins.json
}

step_seed() {
  say "seed (pure-Linux APFS Data seed -> $R/scratch-data.img)"
  if [ ! -f "$R/scratch-data.img" ]; then
    run "${SUDO_CMD[@]}" bash tooling/userland/make-k273-data-seed-linux.sh \
      "$M/141-22233-021.dmg" \
      "$R/scratch-data.img" \
      12288
  else
    echo "ok: $R/scratch-data.img already present"
  fi
}

step_root() {
  say "root (SHNGROOT root.img + standalone trustcache + GPT check)"
  local env_args=(env "K273_INPUTS=$I" "K273_ROOT_PART=$K273_ROOT_PART" "K273_SEED=$R/scratch-data.img")
  [ -n "${GPT_DEVICE:-}" ] && env_args+=("GPT_DEVICE=$GPT_DEVICE")
  run "${env_args[@]}" bash tooling/k273/make-root-image.sh "$R"
  local vargs=(python3 -I tooling/repro/verify-root.py "$R")
  [ -f "$R/systemos.manifest.json" ] && vargs+=(--manifest-json "$R/systemos.manifest.json")
  run "${vargs[@]}"
}

step_kernel() {
  say "kernel (Linux zero-Xcode k27 native XNU + 27.3 relink)"
  run env "OUT=$D/out/k27-linux" "WORK=$D/out/linux-k27-work" "JOBS=$JOBS" "MACOS_SDK=$MACOS_SDK" \
    bash tooling/linux/bootstrap-k27-linux.sh
  run env "K273_INPUTS=$I" "PIANO_K27_TREE=$RESEARCH/k27-tree" \
    bash tooling/k273/prepare-k27-tree.sh
}

step_fd() {
  say "fd (UEFI FD with 21 GiB RAM window ceiling)"
  run env "JOBS=$JOBS" bash tooling/firmware/build-fd.sh
}

# piano_touch_calibration: PIANO_TOUCH_CALIBRATION from the environment, ~/.config/piano/env, /usr/share/piano-thp/
# calibration.json or out/firmware/unit-*-calibration.json; warns with the extraction command when none is found, so
# BOE/CSOT touch screens stay calibrated in the built image.
piano_touch_calibration() {
  local found cand
  if [ -n "${PIANO_TOUCH_CALIBRATION:-}" ]; then
    found=$PIANO_TOUCH_CALIBRATION
  elif [ -f "${HOME:-}/.config/piano/env" ]; then
    found=$(sed -n 's/^[[:space:]]*PIANO_TOUCH_CALIBRATION=//p' "${HOME:-}/.config/piano/env" | tail -n1)
    found=${found%\"}; found=${found#\"}; found=${found%\'}; found=${found#\'}
  fi
  if [ -z "$found" ] && [ -f /usr/share/piano-thp/calibration.json ]; then
    found=/usr/share/piano-thp/calibration.json
  fi
  if [ -z "$found" ]; then
    for cand in "$D"/out/firmware/unit-*-calibration.json; do
      [ -f "$cand" ] && { found=$cand; break; }
    done
  fi
  if [ -n "$found" ]; then
    if [ -f "$found" ]; then
      echo "ok: touch calibration $found"
      export PIANO_TOUCH_CALIBRATION=$found
    else
      echo "warning: PIANO_TOUCH_CALIBRATION points at a missing file: $found" >&2
    fi
  else
    cat >&2 <<'CALIB'
warning: no touch calibration file found (BOE/CSOT panels need this unit's own):
  extract it from the tablet, then export PIANO_TOUCH_CALIBRATION=<file>, e.g.
    adb root && adb pull /vendor/etc/calibration.json "$HOME/.config/piano/calibration.json"
  or place it at /usr/share/piano-thp/calibration.json or out/firmware/unit-<panel>-calibration.json
CALIB
  fi
}

step_kexts() {
  say "kexts (native drivers)"
  piano_touch_calibration
  run env "K273_KC=$I/kc/kc273-mac17j.bin" "K27_DIR=$RESEARCH/k27-tree" \
    "WORK=$D/out/ci" "OUT=$D/out/ci/out" "MACOS_SDK=$MACOS_SDK" \
    bash tooling/ci/build-kexts.sh
}

step_metal() {
  say "metal (NativeAdrenoMetalV2.bundle + 4K Mach-O signing)"
  run env "ALLOW_HIGH_JOBS=1" "JOBS=$JOBS" "AUTO_FETCH_MESA=1" "MACOS_SDK=$MACOS_SDK" \
    bash metal-v2/build-bundle-f1-a830-debian.sh
}

step_parity() {
  say "parity (full-parity userland: PianoStatus.app + Bluetooth Path 1 + Dynamic Island)"
  local args=()
  [ "$DRY_RUN" = 1 ] && args+=(--dry-run)
  run env "K273_INPUTS=$I" "MACOS_SDK=$MACOS_SDK" \
    bash tooling/linux/stage-full-parity-linux.sh ${args[@]+"${args[@]}"}
}

step_image() {
  say "image (120 Hz RAM image, RAM=${PIANO_RAM_GB}G window=${RAM_WINDOW}, persist=${PIANO_DATA_PERSIST})"
  local image_env=(
    "K273_INPUTS=$I"
    "K273_ROOT_PART=$K273_ROOT_PART"
    "PIANO_RAM_WINDOW=$RAM_WINDOW"
    "PIANO_DATA_PERSIST=$PIANO_DATA_PERSIST"
    "PIANO_FW_ADDON=1"
    "PIANO_PROFILE=${PIANO_PROFILE:-configs/profiles/piano-120hz-v2.toml}"
    "PIANO_METAL_V2_BUNDLE=$D/metal-v2/build-bundle/NativeAdrenoMetalV2.bundle"
  )
  [ "$PIANO_RAM_GB" = 24 ] && image_env+=("PIANO_EXTRA_RAM=1")
  if [ -f "$D/private/bluetooth-address" ]; then
    image_env+=("PIANO_BT_ADDRESS_FILE=$D/private/bluetooth-address")
  fi
  # The parity step's staged seed/trust (when present) is what the image takes (build-native-image.sh's documented
  # PIANO_SEED/PIANO_TRUST override): it carries the full-parity userland (BT Path 1 + Dynamic Island + PianoStatus).
  if [ -f "$PARITY_OUT/scratch-data.img" ] && [ -f "$PARITY_OUT/kernel.macho.trustcache" ]; then
    image_env+=("PIANO_SEED=$PARITY_OUT/scratch-data.img" "PIANO_TRUST=$PARITY_OUT/kernel.macho.trustcache")
  fi
  run env "${image_env[@]}" bash tooling/k273/build-k273-image.sh
}

step_gates() {
  say "gates (6/6 binary hard gates before fastboot boot)"
  local ram_img="$D/out/ram/boot-piano-macos-ram-A-bundled.img"
  local cdhash_file="$D/metal-v2/build-bundle/NativeAdrenoMetalV2.cdhash"
  local gate_cmd=(
    python3 tools/check-kc-gates.py
    --ram-img "$ram_img"
    --firmware-dir "$D/out/firmware"
    --kc-log "$D/out/k27/build-kc.log"
    --check-git-clean "$D"
  )
  if [ -f "$cdhash_file" ]; then
    gate_cmd+=(--expect-bundle-cdhash "$(cat "$cdhash_file")")
  fi
  run "${gate_cmd[@]}"
}

if [ "$CHECK_ONLY" = 1 ]; then
  step_host
  step_inputs
  exit 0
fi

if [ "${#STEPS[@]}" -eq 0 ]; then
  # kernel runs before systemos/seed/root so k27-tree (overlay/systemos-shims, apfs-volumes.py) is always present on clean hosts
  STEPS=(host sdk inputs kernel systemos seed root fd kexts metal parity image gates)
fi

for s in "${STEPS[@]}"; do
  case "$s" in
    host|sdk|inputs|systemos|seed|root|kernel|fd|kexts|metal|parity|image|gates)
      "step_$s" ;;
    *)
      echo "build-all-linux.sh: unknown step: $s" >&2
      exit 2 ;;
  esac
done

if [ "$DRY_RUN" = 1 ]; then
  echo "dry run: nothing was fetched, built or written"
fi
