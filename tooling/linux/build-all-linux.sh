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
SKIP_NPU=0
STEPS=()
while [ $# -gt 0 ]; do
  case "$1" in
    --dry-run) DRY_RUN=1; shift ;;
    --check) CHECK_ONLY=1; shift ;;
    --skip-npu) SKIP_NPU=1; shift ;;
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
# PIANO_MEM_MODE=adopted|standard: the reference hardware runs the 22 GiB HOB-FDT adopted window
# (build-native-image.sh passes --memory-adoption); standard keeps the legacy XNU window.
PIANO_MEM_MODE=${PIANO_MEM_MODE:-adopted}
PIANO_DATA_PERSIST=${PIANO_DATA_PERSIST:-0}
PIANO_CDSP_NPU=${PIANO_CDSP_NPU:-1}
SUDO=${SUDO:-sudo}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}

read -r -a SUDO_CMD <<< "$SUDO"

case "$PIANO_RAM_GB" in
  24) RAM_WINDOW=0x53fe00000 ;;
  16) RAM_WINDOW=0x33fe00000 ;;
  12) RAM_WINDOW=0x200000000 ;;
  *) echo "Error: PIANO_RAM_GB must be 24, 16, or 12 (got $PIANO_RAM_GB)" >&2; exit 2 ;;
esac
# adopted (the reference hardware's 22 GiB HOB-FDT window) overrides the standard baseline above;
# 12G keeps 0x200000000 in both modes (build-native-image.sh passes --memory-adoption for adopted).
if [ "$PIANO_MEM_MODE" = adopted ]; then
  case "$PIANO_RAM_GB" in
    24) RAM_WINDOW=0x57fe00000 ;;
    16) RAM_WINDOW=0x37fe00000 ;;
  esac
fi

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
    run "${SUDO_CMD[@]}" env "PIANO_K27_TREE=$RESEARCH/k27-tree" bash tooling/k273/make-systemos-linux.sh \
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
  run env "UNIXNU_RESEARCH=$RESEARCH" python3 scripts/fetch-pins.py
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

# piano_fw_env: populate FW_ENV with standard /lib/firmware fallbacks without exporting into
# unrelated steps (e.g. step_metal). Ubuntu 26.04 hosts carry tablet firmware under /lib/firmware.
piano_fw_env() {
  FW_ENV=()
  if [ -z "${PIANO_GPU_FW:-}" ] && [ ! -f "$D/../xiaomipad-8pro-mainline/firmware/qcom/gen80000_gmu.bin" ] \
     && { [ -f /lib/firmware/qcom/gen80000_gmu.bin ] || [ -f /lib/firmware/gen80000_gmu.bin ]; }; then
    FW_ENV+=("PIANO_GPU_FW=/lib/firmware")
  fi
  if [ -z "${PIANO_KEYBOARD_FW:-}" ] && [ -f /lib/firmware/nanosic/piano/MCU_Upgrade.bin ]; then
    FW_ENV+=("PIANO_KEYBOARD_FW=/lib/firmware/nanosic/piano/MCU_Upgrade.bin")
  fi
  if [ -z "${PIANO_TOUCH_FW_DIR:-}" ] && [ -f /lib/firmware/novatek/piano/novatek_nt36532_piano_fw_boe.bin ]; then
    FW_ENV+=("PIANO_TOUCH_FW_DIR=/lib/firmware/novatek/piano")
  fi
  if [ -z "${PIANO_VIDEO_FW:-}" ] && [ -f /lib/firmware/qcom/sm8750/vpu35_4v.mbn ]; then
    FW_ENV+=("PIANO_VIDEO_FW=/lib/firmware/qcom/sm8750/vpu35_4v.mbn")
  fi
  if [ -z "${PIANO_AUDIO_PRESET:-}" ] && [ -f /lib/firmware/foursemi/piano/fs19xx.fsm ]; then
    FW_ENV+=("PIANO_AUDIO_PRESET=/lib/firmware/foursemi/piano/fs19xx.fsm")
  fi
}

step_kexts() {
  say "kexts (native drivers)"
  if [ ! -f "$D/out/inputs/piano-boot.dtb" ]; then
    local v110=${PIANO_V110:-${HOME:-}/Downloads/XiaomiPad8Pro-Ubuntu/v1.1.0}
    if [ -f "$v110/release/boot/boot-ram-maintenance.img" ]; then
      run python3 tooling/repro/boot-dtb.py "$v110/release/boot/boot-ram-maintenance.img" "$D/out/inputs/piano-boot.dtb"
    else
      echo "warning: out/inputs/piano-boot.dtb missing; no maintenance image at $v110/release/boot/boot-ram-maintenance.img (set PIANO_V110 to your v1.1.0 release)" >&2
    fi
  fi
  if [ ! -f "$D/data/camera/MANIFEST" ]; then
    echo "warning: data/camera/MANIFEST missing (the PianoCamera kext build needs it); regenerate after extracting the tablet's sensor tables:" >&2
    echo "  python3 tooling/camera/sensor-tables.py extract <tables-dir> data/camera" >&2
    echo "  python3 tooling/camera/sensor-tables.py manifest data/camera > data/camera/MANIFEST" >&2
  fi
  piano_touch_calibration
  piano_fw_env
  # On Linux, cc/c++ resolve to GCC (15+ on Ubuntu 26.04), whose -Wextra/-Werror rules diverge from
  # the Clang toolchain the host tests target (cf. build-native-gop-display.sh & scripts/ci/self-tests.py).
  local kexts_cc_env=()
  if [ -z "${CC:-}" ] && command -v clang >/dev/null 2>&1; then kexts_cc_env+=("CC=clang"); fi
  if [ -z "${CXX:-}" ] && command -v clang++ >/dev/null 2>&1; then kexts_cc_env+=("CXX=clang++"); fi
  run env ${FW_ENV[@]+"${FW_ENV[@]}"} ${kexts_cc_env[@]+"${kexts_cc_env[@]}"} \
    "K273_KC=$I/kc/kc273-mac17j.bin" "K27_DIR=$RESEARCH/k27-tree" \
    "WORK=$D/out/ci" "OUT=$D/out/ci/out" "MACOS_SDK=$MACOS_SDK" \
    bash tooling/ci/build-kexts.sh
}

step_metal() {
  say "metal (NativeAdrenoMetalV2.bundle + 4K Mach-O signing)"
  run env "ALLOW_HIGH_JOBS=1" "JOBS=$JOBS" "AUTO_FETCH_MESA=1" "MACOS_SDK=$MACOS_SDK" \
    bash metal-v2/build-bundle-f1-a830-debian.sh
}

piano_dsp_runtime() {
  local out_dir="$D/out/cdsp-npu/dsp"
  local dsp_dir="${PIANO_DSP_DIR:-}"
  if [ "$dsp_dir" = none ] || [ "$dsp_dir" = 0 ]; then
    echo "note: PIANO_DSP_DIR disabled; skipping dsp runtime extraction"
    return 0
  fi
  if [ -n "$dsp_dir" ]; then
    if [ ! -d "$dsp_dir" ]; then
      echo "warning: PIANO_DSP_DIR missing: $dsp_dir (skipping dsp runtime copy)" >&2
      return 0
    fi
    if [ "$DRY_RUN" = 1 ]; then
      echo "would copy dsp runtime from $dsp_dir to $out_dir"
    else
      mkdir -p "$out_dir"
      local f
      for f in fastrpc_shell_unsigned_3 libc++.so.1 libc++abi.so.1 fastrpc_shell_3; do
        [ -f "$dsp_dir/$f" ] && cp -f "$dsp_dir/$f" "$out_dir/$f" && chmod 0644 "$out_dir/$f"
      done
    fi
    return 0
  fi
  local dsp_img="${PIANO_DSP_IMG:-}"
  if [ -z "$dsp_img" ]; then
    if [ -e /dev/disk/by-partlabel/dsp_a ]; then
      dsp_img=/dev/disk/by-partlabel/dsp_a
    elif [ -e /dev/disk/by-partlabel/dsp_b ]; then
      dsp_img=/dev/disk/by-partlabel/dsp_b
    fi
  fi
  if [ -n "$dsp_img" ] && [ -e "$dsp_img" ]; then
    if [ "$DRY_RUN" = 1 ]; then
      echo "would run: python3 tooling/cdsp-npu/extract_dsp_ext4.py $dsp_img $out_dir"
    else
      mkdir -p "$out_dir"
      "${SUDO_CMD[@]}" python3 tooling/cdsp-npu/extract_dsp_ext4.py "$dsp_img" "$out_dir" \
        || echo "warning: extract_dsp_ext4.py failed on $dsp_img; continuing without DSP runtime" >&2
    fi
  else
    echo "note: no dsp_a/dsp_b image or PIANO_DSP_DIR found; skipping DSP runtime extraction"
  fi
}

step_cdsp_npu() {
  say "cdsp-npu (Hexagon V79 skeleton + userland daemons)"
  if [ "$SKIP_NPU" = 1 ] || [ "$PIANO_CDSP_NPU" = 0 ]; then
    echo "note: CDSP/NPU build skipped (--skip-npu or PIANO_CDSP_NPU=0)"
    return 0
  fi
  local llvm_bin="${LLVM_BIN:-$TOOLCHAIN/llvm/bin}"
  if [ "$DRY_RUN" = 1 ]; then
    local dry_env=("MACOS_SDK=$MACOS_SDK" "LLVM_BIN=$llvm_bin")
    [ -n "${HEXAGON_BIN:-}" ] && dry_env+=("HEXAGON_BIN=$HEXAGON_BIN")
    echo "would run: env ${dry_env[*]} bash tooling/cdsp-npu/build.sh $D/out/cdsp-npu"
    piano_dsp_runtime
    return 0
  fi
  local hex_bin="${HEXAGON_BIN:-}"
  if [ -z "$hex_bin" ]; then
    local cand sys_clang_dir=""
    sys_clang_dir=$(command -v clang >/dev/null 2>&1 && dirname "$(command -v clang)" || true)
    for cand in "$llvm_bin" "$sys_clang_dir"; do
      [ -n "$cand" ] && [ -x "$cand/clang" ] || continue
      if "$cand/clang" --target=hexagon -mv73 -x c -c /dev/null -o /dev/null 2>/dev/null; then
        hex_bin="$cand"
        break
      fi
    done
  fi
  if [ -z "$hex_bin" ] || [ ! -x "$hex_bin/clang" ] || [ ! -d "$MACOS_SDK" ]; then
    echo "note: Hexagon clang (${hex_bin:-auto}/clang) or MacOSX SDK ($MACOS_SDK) absent; skipping CDSP/NPU build"
    return 0
  fi
  run env "MACOS_SDK=$MACOS_SDK" "LLVM_BIN=$llvm_bin" "HEXAGON_BIN=$hex_bin" \
    bash tooling/cdsp-npu/build.sh "$D/out/cdsp-npu"
  piano_dsp_runtime
}

step_parity() {
  say "parity (full-parity userland: PianoStatus.app + Bluetooth Path 1 + Dynamic Island)"
  local args=()
  local parity_env=("K273_INPUTS=$I" "MACOS_SDK=$MACOS_SDK")
  if [ "$SKIP_NPU" = 0 ] && [ "$PIANO_CDSP_NPU" != 0 ] && [ -f "$D/out/cdsp-npu/piano-npud" ]; then
    parity_env+=("PIANO_CDSP_NPU_DIR=$D/out/cdsp-npu")
  fi
  [ "$DRY_RUN" = 1 ] && args+=(--dry-run)
  run env "${parity_env[@]}" \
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
  image_env+=("PIANO_MEM_MODE=$PIANO_MEM_MODE")
  if [ "$PIANO_MEM_MODE" = adopted ]; then
    image_env+=("PIANO_EXTRA_ARGS=piano-mem-mode=adopted ${PIANO_EXTRA_ARGS:-}")
  fi
  if [ -n "${PIANO_SINGLE_VOLUME_UUID:-}" ]; then
    image_env+=("PIANO_SINGLE_VOLUME_UUID=$PIANO_SINGLE_VOLUME_UUID")
  fi
  if [ -f "$D/private/bluetooth-address" ]; then
    image_env+=("PIANO_BT_ADDRESS_FILE=$D/private/bluetooth-address")
  fi
  # Optional auto-brightness sensor pack (never blocks the build).
  # PIANO_SENSOR_PACK=none|0 explicitly disables auto-detection for cross-unit builds.
  local sensor_pack="${PIANO_SENSOR_PACK:-}"
  if [ "$sensor_pack" = none ] || [ "$sensor_pack" = 0 ]; then
    :
  elif [ -n "$sensor_pack" ]; then
    if [ ! -f "$sensor_pack" ]; then
      echo "build-all-linux.sh: PIANO_SENSOR_PACK missing: $sensor_pack" >&2
      exit 1
    fi
    image_env+=("PIANO_SENSOR_PACK=$sensor_pack")
  elif [ -f "$D/out/sensors/piano-sensors.pack" ]; then
    image_env+=("PIANO_SENSOR_PACK=$D/out/sensors/piano-sensors.pack")
  elif [ -f "$D/private/piano-sensors.pack" ]; then
    image_env+=("PIANO_SENSOR_PACK=$D/private/piano-sensors.pack")
  elif [ -f "/usr/share/piano/sensors/vendor/sns_reg_config" ] \
       && [ -f "/usr/share/piano/sensors/odm/config/json.lst" ] \
       && { { [ -r "/usr/share/piano/sensors/registry-private" ] && [ -x "/usr/share/piano/sensors/registry-private" ]; } \
            || [ -r "/etc/piano/sensor-registry.tar" ]; }; then
    local pack_out="$D/out/sensors/piano-sensors.pack"
    local pack_cmd=(python3 "$D/drivers/PianoSensors/tools/make-sensor-pack.py" --ubuntu-dir /usr/share/piano/sensors --out "$pack_out")
    if [ -r "/etc/piano/sensor-registry.tar" ] \
       && ! { [ -r "/usr/share/piano/sensors/registry-private" ] && [ -x "/usr/share/piano/sensors/registry-private" ]; }; then
      pack_cmd+=(--registry-tar /etc/piano/sensor-registry.tar)
    fi
    if [ "$DRY_RUN" = 1 ]; then
      run "${pack_cmd[@]}"
      image_env+=("PIANO_SENSOR_PACK=$pack_out")
    elif run "${pack_cmd[@]}"; then
      image_env+=("PIANO_SENSOR_PACK=$pack_out")
    else
      echo "note: no sensor pack found; auto-brightness degrades to manual 600 nits"
    fi
  else
    echo "note: no sensor pack found; auto-brightness degrades to manual 600 nits"
  fi
  # Preserve an explicit PIANO_SEED; otherwise, for persistent boots prefer the pinned base seed so upgrades
  # never trip NativeRamBlock state=7 by silently substituting a rebuilt parity scratch-data.img.
  local chosen_seed="${PIANO_SEED:-}"
  if [ -z "$chosen_seed" ] && [ "$PIANO_DATA_PERSIST" = 2 ] && [ -f "$D/tooling/persist/base-seed.py" ]; then
    local pinned_seed
    pinned_seed=$(python3 "$D/tooling/persist/base-seed.py" path 2>/dev/null || true)
    if [ -n "$pinned_seed" ] && [ -f "$pinned_seed" ]; then
      chosen_seed="$pinned_seed"
    fi
  fi
  if [ -z "$chosen_seed" ] && [ -f "$PARITY_OUT/scratch-data.img" ] && [ -f "$PARITY_OUT/kernel.macho.trustcache" ]; then
    chosen_seed="$PARITY_OUT/scratch-data.img"
  fi
  if [ -n "$chosen_seed" ]; then
    image_env+=("PIANO_SEED=$chosen_seed")
    # When the primary seed is a pinned base (base.json without userland.json), pass the staged full-parity seed
    # for the companion volatile out/ram-dump image so boot_args.check_userland() stays strictly enforced.
    if [ "$chosen_seed" != "$PARITY_OUT/scratch-data.img" ] \
       && [ ! -f "$(dirname "$chosen_seed")/userland.json" ] \
       && [ -f "$PARITY_OUT/scratch-data.img" ] \
       && [ -f "$PARITY_OUT/userland.json" ]; then
      image_env+=("PIANO_DUMP_SEED=$PARITY_OUT/scratch-data.img")
    fi
  fi
  if [ -f "$PARITY_OUT/kernel.macho.trustcache" ]; then
    image_env+=("PIANO_TRUST=$PARITY_OUT/kernel.macho.trustcache")
  fi
  # Fail-closed guard: never pack a mismatched seed into a persistent tablet image.
  if [ "$PIANO_DATA_PERSIST" = 2 ] && [ -n "${PIANO_INSTALLED_SEED:-}" ]; then
    local check_seed="$chosen_seed"
    [ -z "$check_seed" ] && [ -f "$I/root/scratch-data.img" ] && check_seed="$I/root/scratch-data.img"
    if [ -z "$check_seed" ] || [ ! -f "$check_seed" ]; then
      echo "build-all-linux.sh: PIANO_DATA_PERSIST=2 with PIANO_INSTALLED_SEED set, but no seed image found to verify" >&2
      exit 1
    fi
    python3 - "$D/tooling/persist" "$check_seed" "$PIANO_INSTALLED_SEED" <<'PY' || exit 1
import sys
sys.path.insert(0, sys.argv[1])
import common
seed_path, installed = sys.argv[2], sys.argv[3].strip()
info = common.seed_info(seed_path)
actual = info["identity_sha256"]
if len(installed) < 8 or not common.same_seed(actual, installed):
    sys.stderr.write(
        f"build-all-linux.sh: seed identity mismatch: {seed_path} has {actual}, "
        f"but PIANO_INSTALLED_SEED expects {installed}\n"
    )
    sys.exit(1)
PY
  fi
  if [ "$SKIP_NPU" = 0 ] && [ "$PIANO_CDSP_NPU" != 0 ] && [ -f "$D/out/cdsp-npu/piano-npud" ]; then
    image_env+=("PIANO_CDSP_NPU_DIR=$D/out/cdsp-npu")
  fi
  # Fall back to the CI-built k273 tree when the default out/k273 tree is absent.
  if [ -z "${K273_TREE:-}" ]; then
    local tree_name=k27-tree
    if [ "${PIANO_K27_GPU_TIER_WC:-1}" = 1 ]; then tree_name=k27-tree-gpu-tier-wc; fi
    if [ ! -f "$D/out/k273/$tree_name/k27/kc-build273-piano.py" ] \
       && [ -f "$D/out/ci/k273-tree/k27/kc-build273-piano.py" ]; then
      image_env+=("K273_TREE=$D/out/ci/k273-tree")
    fi
  fi
  image_env+=("MACOS_SDK=$MACOS_SDK")
  if [ -z "${PIANO_K27_TREE:-}" ] && [ -d "$RESEARCH/k27-tree" ]; then
    image_env+=("PIANO_K27_TREE=$RESEARCH/k27-tree")
  fi
  if [ -z "${CC:-}" ] && command -v clang >/dev/null 2>&1; then
    image_env+=("CC=clang")
  fi
  if [ -z "${CXX:-}" ] && command -v clang++ >/dev/null 2>&1; then
    image_env+=("CXX=clang++")
  fi
  piano_fw_env
  if [ "${#FW_ENV[@]}" -gt 0 ]; then
    image_env+=("${FW_ENV[@]}")
  fi
  # Ensure UniXNU patches are applied idempotently before packing the image.
  if [ -d "$RESEARCH/UniXNU/.git" ]; then
    local missing_unixnu_patch=0 patch
    for patch in "$D"/firmware/patches/unixnu/*.patch; do
      [ -f "$patch" ] || continue
      if ! git -C "$RESEARCH/UniXNU" apply --reverse --check "$patch" >/dev/null 2>&1; then
        missing_unixnu_patch=1
        break
      fi
    done
    if [ "$missing_unixnu_patch" = 1 ]; then
      run env "UNIXNU_RESEARCH=$RESEARCH" python3 scripts/fetch-pins.py --only UniXNU
    fi
  fi
  # PIANO_DATA_PERSIST=2: auto-probe live overlay dir and read-only target partition last LBA.
  if [ "$PIANO_DATA_PERSIST" = 2 ]; then
    if [ -z "${PIANO_BOOTARGS_LIVE_DIR:-}" ]; then
      local cand
      for cand in "$PARITY_OUT/live" "$D/out/userland/full-parity-live" "$D/out/userland/live"; do
        if [ -f "$cand/live.json" ] && [ -f "$cand/userland-update.tar" ]; then
          image_env+=("PIANO_BOOTARGS_LIVE_DIR=$cand")
          break
        fi
      done
    fi
    if [ "$K273_ROOT_PART" != windows ] && [ -z "${PIANO_MACOS_PART_LAST:-}" ] \
       && [ -e "/dev/disk/by-partlabel/$K273_ROOT_PART" ]; then
      local part_dev part_name disk_path start size lbs last_lba
      part_dev=$(readlink -f "/dev/disk/by-partlabel/$K273_ROOT_PART" 2>/dev/null || true)
      if [ -n "$part_dev" ]; then
        part_name=$(basename "$part_dev")
        disk_path=$(dirname "$(readlink -f "/sys/class/block/$part_name" 2>/dev/null || true)")
        if [ -r "/sys/class/block/$part_name/start" ] \
           && [ -r "/sys/class/block/$part_name/size" ] \
           && [ -r "$disk_path/queue/logical_block_size" ]; then
          start=$(cat "/sys/class/block/$part_name/start")
          size=$(cat "/sys/class/block/$part_name/size")
          lbs=$(cat "$disk_path/queue/logical_block_size")
          if [ "$lbs" -gt 0 ] 2>/dev/null; then
            last_lba=$(( (start + size) * 512 / lbs - 1 ))
            image_env+=("PIANO_MACOS_PART_LAST=$last_lba")
          fi
        fi
      fi
    fi
  fi
  run env "${image_env[@]}" bash tooling/k273/build-k273-image.sh
}

step_gates() {
  say "gates (6/6 binary hard gates before fastboot boot)"
  local ram_img="$D/out/ram/boot-piano-macos-ram-A-bundled.img"
  local cdhash_file="$D/metal-v2/build-bundle/NativeAdrenoMetalV2.cdhash"
  local fw_dir="$D/out/firmware"
  [ -d "$D/out/native-kexts/PianoA830/firmware" ] && fw_dir="$D/out/native-kexts/PianoA830/firmware"
  local gate_cmd=(
    python3 tools/check-kc-gates.py
    --ram-img "$ram_img"
    --firmware-dir "$fw_dir"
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
  STEPS=(host sdk inputs kernel systemos seed root fd kexts metal cdsp-npu parity image gates)
fi

for s in "${STEPS[@]}"; do
  case "$s" in
    host|sdk|inputs|systemos|seed|root|kernel|fd|kexts|metal|parity|image|gates)
      "step_$s" ;;
    cdsp-npu|cdsp_npu)
      step_cdsp_npu ;;
    *)
      echo "build-all-linux.sh: unknown step: $s" >&2
      exit 2 ;;
  esac
done

if [ "$DRY_RUN" = 1 ]; then
  echo "dry run: nothing was fetched, built or written"
fi
