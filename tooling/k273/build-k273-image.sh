#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The 27.3 line's kernel collection, ADT and RAM images (docs/k273-line.md): tooling/k27/build-native-image.sh with the 27.3 line's
# inputs instead of the 27.0.1 line's. Same native kexts (configs/k27-native-kexts.txt, check-native-kexts.py), same k27 kernel
# (xnu-12377 + 0001-0065) relinked at the 27.3 collection's addresses, Apple's kexts from 27.3's kernelcache.release.mac17j, the
# Mac17,11 identity (configs/k273-adt.toml).
#
#   tooling/k273/build-k273-image.sh            -> out/k27/kc-k27-native.bin, out/adt/piano-k27.adt, out/ram, out/ram-dump
#
# Environment (defaults in this checkout's out/):
#   K273_TREE    the 27.3 line's k27 tree (tooling/k273/prepare-k27-tree.sh: a clone of PIANO_K27_TREE with patches/k273-kc and the
#                27.3 segment addresses, its kernel relinked): out/k273/k27-tree-gpu-tier-wc (default, PIANO_K27_GPU_TIER_WC=1)
#                or out/k273/k27-tree (when PIANO_K27_GPU_TIER_WC=0)
#   K273_KERNEL  the relinked kernel (default the newest $K273_TREE/out/k27/kernel-k273-*-native.macho)
#   K273_INPUTS  the IPSW-derived inputs (tooling/k273/ipsw-members.py, decompress-kernelcache.py, make-*.sh): out/inputs/k273
#   K273_ROOT    k273 (default): the 27.3 root image on linux_data (native-ufs-root-part=linux_data), its seed and trust cache from
#                $K273_INPUTS/root; k27: the installed 27.0.1 root on linux_rootfs with its seed and trust cache (out/inputs), to
#                test the 27.3 collection and identity without the 27.3 root
#   K273_ROOT_PART  with K273_ROOT=k273: the partition NativeUfs takes that root from, macos (default), linux_data,
#                or linux_rootfs (the whole-disk layout, persistent-boot.md §13.8)
# The rest is build-native-image.sh's (PIANO_GPU, PIANO_EXTRA_ARGS, PIANO_RESET_AFTER, ...). The Data disk is volatile
# (PIANO_DATA_PERSIST=0) unless set: no 27.3 image opens the owner's store.
# This writes the same out/ paths as the 27.0.1 line's builds: run it in its own checkout (worktree), or copy the results away
# (out/ram-NAME) before the next build of the other line.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd); cd "$D"
WC=${PIANO_K27_GPU_TIER_WC:-1}
TREE_NAME=k27-tree
if [ "$WC" = 1 ]; then TREE_NAME=k27-tree-gpu-tier-wc; fi
T=${K273_TREE:-$D/out/k273/$TREE_NAME}
I=${K273_INPUTS:-$D/out/inputs/k273}
[ -f "$T/k27/kc-build273-piano.py" ] || { echo "no 27.3 k27 tree at $T: tooling/k273/prepare-k27-tree.sh" >&2; exit 1; }
[ -f "$I/kc/kc273-mac17j.bin" ] || { echo "no $I/kc/kc273-mac17j.bin: tooling/k273/decompress-kernelcache.py" >&2; exit 1; }
# Turnip's Mesa tree sits next to the configured k27 tree (tooling/metal/build-turnip-a830.sh's default), not next to the clone.
export TURNIP_K27_TREE=${TURNIP_K27_TREE:-$(. "$D/tooling/k27/k27-tree.sh"; echo "$PIANO_K27_TREE")}
export TURNIP_TREE=${TURNIP_TREE:-$(dirname "$TURNIP_K27_TREE")/UniXNU-turnip}
export PIANO_K27_TREE=$T
export K27_KERNEL=${K273_KERNEL:-$(ls -t "$T"/out/k27/kernel-k273-*-native.macho | head -1)}
export KC_BASE=$I/kc/kc273-mac17j.bin
export PIANO_KEXT_PROFILE=${PIANO_KEXT_PROFILE:-usbhost-a2}
export KC_BUILDER=k27/kc-build273-piano.py
export KC_COMPACT_LINKEDIT=${KC_COMPACT_LINKEDIT:-1}
export PIANO_ADT_IDENTITY=configs/k273-adt.toml
export PIANO_VMM_PRESENT=${PIANO_VMM_PRESENT:-0}
export PIANO_DATA_PERSIST=${PIANO_DATA_PERSIST:-0}
case ${K273_ROOT:-k273} in
  k273)
    R=$I/root
    for f in root.json scratch-data.img kernel.macho.trustcache; do
      [ -f "$R/$f" ] || { echo "no $R/$f: tooling/k273/make-root-image.sh (the root image, its seed and trust cache)" >&2; exit 1; }
    done
    export PIANO_ROOT_VOLUME_UUID=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["os_volume_uuid"])' "$R/root.json")
    export PIANO_SYSTEMOS_UUID=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["systemos_volume_uuid"])' "$R/root.json")
    export PIANO_BASE_SEED=$R/scratch-data.img PIANO_BASE_TRUST=$R/kernel.macho.trustcache
    case ${K273_ROOT_PART:=macos} in macos|linux_data|linux_rootfs) ;; *) echo "K273_ROOT_PART must be macos, linux_data, or linux_rootfs" >&2; exit 2 ;; esac
    export PIANO_EXTRA_ARGS="native-ufs-root-part=$K273_ROOT_PART ${PIANO_EXTRA_ARGS:-}"
    ;;
  k27)
    # The installed 27.0.1 root's volumes (configs/k27-adt.toml).
    : "${PIANO_ROOT_VOLUME_UUID:?Set the OS volume UUID for K273_ROOT=k27}"
    : "${PIANO_SYSTEMOS_UUID:?Set the SystemOS UUID for K273_ROOT=k27}"
    export PIANO_ROOT_VOLUME_UUID PIANO_SYSTEMOS_UUID
    ;;
  *) echo "K273_ROOT must be k273 or k27" >&2; exit 2 ;;
esac
# ADR-001 single-volume PianoSystem (S) + Data (D) Volume Group: one UUID carries both roles, so the
# unified RAM boot points OS+SystemOS at it (scratch-data.img / trustcache base unchanged).
if [ -n "${PIANO_SINGLE_VOLUME_UUID:-}" ]; then
  export PIANO_ROOT_VOLUME_UUID=$PIANO_SINGLE_VOLUME_UUID
  export PIANO_SYSTEMOS_UUID=00000000-0000-0000-0000-000000000000
fi
echo "27.3 line: tree $T, kernel $(basename "$K27_KERNEL"), root ${K273_ROOT:-k273} (OS $PIANO_ROOT_VOLUME_UUID, SystemOS $PIANO_SYSTEMOS_UUID)" >&2
mkdir -p out/k27
exec bash tooling/k27/build-native-image.sh
