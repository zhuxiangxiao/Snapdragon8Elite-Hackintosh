#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Full-parity userland staging on pure Linux, in ONE command: PianoStatus.app + Bluetooth Path 1 + Dynamic Island + camera,
# staged into the Data seed together with the GPU bundle — what tooling/linux/build-all-linux.sh's `parity` step runs
# (and what the manual flow of docs/zh-CN/build-and-install.md does by hand).
#
#   tooling/linux/stage-full-parity-linux.sh [--dry-run] [--skip-bt] [--skip-di] [--skip-status] [--skip-camera]
#                                            [--systemos-mount DIR] [--seed PATH] [--trust PATH] [--out DIR]
#
# Steps: build PianoStatus.app -> extract the original bluetoothd + MenuBarAgent + sysextd from the OS DMG (read-only
# APFS mount via losetup, or a pre-mounted --systemos-mount DIR) into a scratch directory strictly outside every Git checkout ->
# build-runtime.py (Bluetooth Path 1) -> build-di-runtime.py (Dynamic Island, reusing the BT runtime's mount helper)
# -> build-linux-camera.py --with-tools --sysextd (camera apps + the re-pinned sysextd overlay, zero Apple developer certs)
# -> stage.py with PIANO_BT_RUNTIME / PIANO_DI_RUNTIME / PIANO_CAMERA_LINUX_RUNTIME / PIANO_STATUS_APP, --gpu-bundle, --seed, --trust, --out.
# All four parts are ON by default; the --skip-* flags exist for debugging.
#
# Environment:
#   K273_INPUTS        IPSW & root working directory (default: out/inputs/k273)
#   MACOS_SDK          path to MacOSX*.sdk (default: auto-detect under $UNIXNU_TOOLCHAIN/sdks)
#   PIANO_OS_DMG       the macOS OS DMG to extract from (default: $K273_INPUTS/26C5035r/141-22233-021.dmg, else the first *.dmg under $K273_INPUTS/26C5035r/)
#   PIANO_SEED         the Data seed to stage into (default: $K273_INPUTS/root/scratch-data.img)
#   PIANO_TRUST        the trust cache to extend (default: $K273_INPUTS/root/kernel.macho.trustcache)
#   PIANO_OUT          the staging output directory (default: out/userland/full-parity)
#   SUDO               sudo command prefix for the APFS mount (default: sudo)
set -euo pipefail

D=$(cd "$(dirname "$0")/../.." && pwd)
cd "$D"

DRY_RUN=0
SKIP_BT=0
SKIP_DI=0
SKIP_STATUS=0
SKIP_CAMERA=0
SYSTEMOS_MOUNT=
SEED=
TRUST=
OUT=
while [ $# -gt 0 ]; do
  case "$1" in
    --dry-run) DRY_RUN=1; shift ;;
    --skip-bt) SKIP_BT=1; shift ;;
    --skip-di) SKIP_DI=1; shift ;;
    --skip-status) SKIP_STATUS=1; shift ;;
    --skip-camera) SKIP_CAMERA=1; shift ;;
    --systemos-mount) SYSTEMOS_MOUNT=${2:?--systemos-mount needs a directory}; shift 2 ;;
    --seed) SEED=${2:?--seed needs a path}; shift 2 ;;
    --trust) TRUST=${2:?--trust needs a path}; shift 2 ;;
    --out) OUT=${2:?--out needs a directory}; shift 2 ;;
    -h|--help) sed -n '2,24p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "stage-full-parity-linux.sh: unknown argument: $1" >&2; exit 2 ;;
  esac
done

I=${K273_INPUTS:-$D/out/inputs/k273}
R=$I/root
PIANO_OS_DMG=${PIANO_OS_DMG:-}
if [ -z "$PIANO_OS_DMG" ]; then
  if [ -f "$I/26C5035r/141-22233-021.dmg" ]; then
    PIANO_OS_DMG="$I/26C5035r/141-22233-021.dmg"
  elif [ -d "$I/26C5035r" ]; then
    PIANO_OS_DMG=$(find "$I/26C5035r" -maxdepth 1 -name '*.dmg' 2> /dev/null | sort | sed -n '1p')
  fi
fi
SEED=${SEED:-${PIANO_SEED:-$R/scratch-data.img}}
TRUST=${TRUST:-${PIANO_TRUST:-$R/kernel.macho.trustcache}}
OUT=${OUT:-${PIANO_OUT:-$D/out/userland/full-parity}}
TOOLCHAIN=${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}
if [ -z "${MACOS_SDK:-}" ]; then
  if [ -d "$TOOLCHAIN/sdks/MacOSX.sdk" ]; then
    MACOS_SDK="$TOOLCHAIN/sdks/MacOSX.sdk"
  elif [ -d "$TOOLCHAIN/sdks/MacOSX26.1.sdk" ]; then
    MACOS_SDK="$TOOLCHAIN/sdks/MacOSX26.1.sdk"
  else
    MACOS_SDK="$TOOLCHAIN/sdks/MacOSX.sdk"
  fi
fi
GPU_BUNDLE=${PIANO_METAL_V2_BUNDLE:-$D/metal-v2/build-bundle/NativeAdrenoMetalV2.bundle}
STATUS_APP=$D/out/piano-status/PianoStatus.app
SUDO=${SUDO:-sudo}
read -r -a SUDO_CMD <<< "$SUDO"

say() { printf '== [full-parity] %s\n' "$*"; }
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

# The scratch directory: strictly outside every Git checkout (the Apple originals never outlive this run), removed on exit.
TMP=$(mktemp -d /tmp/piano-parity-XXXXXX)
p=$TMP
while [ "$p" != / ]; do
  [ -e "$p/.git" ] && { echo "error: $TMP is inside a Git checkout" >&2; exit 1; }
  p=$(dirname "$p")
done
MNT=
OS_LOOP=
cleanup() {
  [ -n "$MNT" ] && "${SUDO_CMD[@]}" umount "$MNT" 2> /dev/null || true
  [ -n "$OS_LOOP" ] && "${SUDO_CMD[@]}" losetup -d "$OS_LOOP" 2> /dev/null || true
  rm -rf "$TMP"
}
trap cleanup EXIT

extract_originals() {
  local src_root=$1
  local bt_src="$src_root/usr/sbin/bluetoothd"
  local di_src="$src_root/System/Library/CoreServices/MenuBarAgent.app/Contents/MacOS/MenuBarAgent"
  local camera_src="$src_root/System/Library/Frameworks/SystemExtensions.framework/Versions/A/Helpers/sysextd"
  [ -f "$bt_src" ] || { echo "error: no $bt_src in the SystemOS image" >&2; return 1; }
  [ -f "$di_src" ] || { echo "error: no $di_src in the SystemOS image" >&2; return 1; }
  [ -f "$camera_src" ] || { echo "error: no $camera_src in the SystemOS image" >&2; return 1; }
  cp "$bt_src" "$TMP/bluetoothd"
  cp "$di_src" "$TMP/MenuBarAgent"
  cp "$camera_src" "$TMP/sysextd"
}

if [ "$SKIP_STATUS" = 1 ]; then
  say "status (skipped: --skip-status)"
else
  say "status (PianoStatus.app via build-piano-status.sh)"
  run env "MACOS_SDK=$MACOS_SDK" bash tooling/native/piano-status/build-piano-status.sh
fi

# The Apple originals are only needed when at least one runtime is built; mount + extract just before use.
NEED_ORIGINALS=0
if [ "$SKIP_BT" = 0 ] || [ "$SKIP_DI" = 0 ] || [ "$SKIP_CAMERA" = 0 ]; then
  NEED_ORIGINALS=1
fi
if [ "${NEED_ORIGINALS:-0}" = 1 ]; then
  if [ -n "$SYSTEMOS_MOUNT" ]; then
    say "systemos (pre-mounted: $SYSTEMOS_MOUNT)"
    if [ "$DRY_RUN" != 1 ]; then
      [ -d "$SYSTEMOS_MOUNT" ] || { echo "error: --systemos-mount $SYSTEMOS_MOUNT: not a directory" >&2; exit 1; }
      extract_originals "$SYSTEMOS_MOUNT"
    else
      echo "would extract bluetoothd + MenuBarAgent + sysextd from $SYSTEMOS_MOUNT"
    fi
  elif [ "$DRY_RUN" = 1 ]; then
    echo "would mount $PIANO_OS_DMG read-only (apfs, losetup) and extract bluetoothd + MenuBarAgent + sysextd"
  else
    [ -n "$PIANO_OS_DMG" ] && [ -f "$PIANO_OS_DMG" ] ||
      { echo "error: no OS DMG found under $I/26C5035r/ (set PIANO_OS_DMG)" >&2; exit 1; }
    say "os-dmg (read-only apfs mount of $PIANO_OS_DMG)"
    OS_LOOP=$("${SUDO_CMD[@]}" losetup -f --show -r -P "$PIANO_OS_DMG")
    "${SUDO_CMD[@]}" udevadm settle 2> /dev/null || true
    OS_DEV=
    for part in "${OS_LOOP}"p* "$OS_LOOP"; do
      [ -b "$part" ] || continue
      if "${SUDO_CMD[@]}" python3 - "$part" <<'PY'
import sys
with open(sys.argv[1], 'rb') as fh:
    fh.seek(32)
    sys.exit(0 if fh.read(4) == b'NXSB' else 1)
PY
      then
        OS_DEV=$part
        break
      fi
    done
    [ -n "$OS_DEV" ] || { echo "error: no APFS container (NXSB) partition in $PIANO_OS_DMG" >&2; exit 1; }
    MNT=$TMP/mnt
    mkdir -p "$MNT"
    "${SUDO_CMD[@]}" mount -t apfs -o ro "$OS_DEV" "$MNT"
    extract_originals "$MNT"
    "${SUDO_CMD[@]}" umount "$MNT"
    MNT=
    "${SUDO_CMD[@]}" losetup -d "$OS_LOOP"
    OS_LOOP=
  fi
fi

BT_RUNTIME=
if [ "$SKIP_BT" = 1 ]; then
  say "bluetooth (skipped: --skip-bt)"
else
  say "bluetooth (Path 1 runtime via build-runtime.py)"
  run python3 tooling/native/piano-bluetooth/build-runtime.py \
    --bluetoothd "$TMP/bluetoothd" --output "$TMP/bt" --sdk "$MACOS_SDK"
  BT_RUNTIME="$TMP/bt/runtime"
fi

DI_RUNTIME=
if [ "$SKIP_DI" = 1 ]; then
  say "dynamic-island (skipped: --skip-di)"
else
  say "dynamic-island (runtime via build-di-runtime.py)"
  di_args=(--menubar-agent "$TMP/MenuBarAgent" --output "$TMP/di" --sdk "$MACOS_SDK")
  if [ "$SKIP_BT" = 0 ]; then
    if [ "$DRY_RUN" != 1 ]; then
      [ -f "$BT_RUNTIME/helpers/piano-di-mount" ] || { echo "error: the BT runtime has no helpers/piano-di-mount" >&2; exit 1; }
    fi
    di_args+=(--di-mount "$BT_RUNTIME/helpers/piano-di-mount")
  fi
  run python3 tooling/native/dynamic-island/build-di-runtime.py "${di_args[@]}"
  DI_RUNTIME="$TMP/di/runtime"
fi

CAMERA_RUNTIME=
if [ "$SKIP_CAMERA" = 1 ]; then
  say "camera (skipped: --skip-camera)"
else
  say "camera (PianoCamera packages + sysextd overlay via build-linux-camera.py)"
  run python3 tooling/camera/extension/build-linux-camera.py "$TMP/camera" \
    --with-tools --sysextd "$TMP/sysextd" --sdk "$MACOS_SDK"
  CAMERA_RUNTIME="$TMP/camera"
fi

# Persist the built runtimes beside the staging output (outside Git; stage.py re-validates them by report provenance
# when a later re-stage names them through PIANO_BT_RUNTIME / PIANO_DI_RUNTIME / PIANO_CAMERA_LINUX_RUNTIME).
if [ "$DRY_RUN" != 1 ]; then
  mkdir -p "$OUT"
  if [ -n "$BT_RUNTIME" ]; then rm -rf "$OUT/bt-runtime"; cp -R "$BT_RUNTIME" "$OUT/bt-runtime"; fi
  if [ -n "$DI_RUNTIME" ]; then rm -rf "$OUT/di-runtime"; cp -R "$DI_RUNTIME" "$OUT/di-runtime"; fi
  if [ -n "$CAMERA_RUNTIME" ]; then rm -rf "$OUT/camera-runtime"; cp -R "$CAMERA_RUNTIME" "$OUT/camera-runtime"; fi
fi

say "stage (stage.py: full-parity runtime + the GPU bundle into $OUT)"
stage_env=()
[ -n "$BT_RUNTIME" ] && stage_env+=("PIANO_BT_RUNTIME=$BT_RUNTIME")
[ -n "$DI_RUNTIME" ] && stage_env+=("PIANO_DI_RUNTIME=$DI_RUNTIME")
[ "$SKIP_CAMERA" = 0 ] && stage_env+=("PIANO_CAMERA_LINUX_RUNTIME=$CAMERA_RUNTIME")
[ "$SKIP_STATUS" = 0 ] && stage_env+=("PIANO_STATUS_APP=$STATUS_APP")
if [ "${PIANO_CDSP_NPU:-1}" != 0 ]; then
  if [ -n "${PIANO_CDSP_NPU_DIR:-}" ]; then
    stage_env+=("PIANO_CDSP_NPU_DIR=$PIANO_CDSP_NPU_DIR")
  elif [ -f "$D/out/cdsp-npu/piano-npud" ]; then
    stage_env+=("PIANO_CDSP_NPU_DIR=$D/out/cdsp-npu")
  fi
fi
[ -n "${MACOS_SDK:-}" ] && stage_env+=("MACOS_SDK=$MACOS_SDK")
if [ "$DRY_RUN" = 1 ]; then
  echo "would run: env ${stage_env[*]-} python3 tooling/userland/stage.py --gpu-bundle $GPU_BUNDLE --seed $SEED --trust $TRUST --out $OUT"
else
  [ -f "$SEED" ] || { echo "error: no $SEED: tooling/userland/make-k273-data-seed-linux.sh" >&2; exit 1; }
  [ -f "$TRUST" ] || { echo "error: no $TRUST: tooling/k273/make-root-image.sh" >&2; exit 1; }
  [ -d "$GPU_BUNDLE" ] || { echo "error: no $GPU_BUNDLE: the metal step builds it" >&2; exit 1; }
  if [ "$SKIP_STATUS" = 0 ]; then
    [ -d "$STATUS_APP" ] || { echo "error: no $STATUS_APP: the status step builds it" >&2; exit 1; }
  fi
  run env ${stage_env[@]+"${stage_env[@]}"} python3 tooling/userland/stage.py \
    --gpu-bundle "$GPU_BUNDLE" --seed "$SEED" --trust "$TRUST" --out "$OUT"
fi

say "done: $OUT (the seed + trust cache; the image step takes them through PIANO_SEED/PIANO_TRUST)"