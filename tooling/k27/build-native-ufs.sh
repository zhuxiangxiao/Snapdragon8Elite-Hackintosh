#!/bin/bash
# Build package/NativeUfs (ShengUfs b11de87 + the SM8750/piano deltas) as a k27 native kext (objects for tooling/k27/kext/NativeUfs.json).
#   tooling/k27/build-native-ufs.sh        environment: PIANO_K27_TREE (the k27 tree, read only), UNIXNU_RESEARCH, K27_OBJ,
#                K27_KERNEL (the kernel the KC will link, default the 0059 one: the CPU QoS define set when it exports
#                piano_cpuidle_latency_hold)
# Objects: out/native-kexts/NativeUfs.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
# shellcheck source=tooling/lib/portable.sh
. "$D/tooling/lib/portable.sh"
. "$D/tooling/k27/k27-tree.sh"; K=$PIANO_K27_TREE
R=${UNIXNU_RESEARCH:-$D/unixnu-research}
INC=$(mktemp -d); trap 'rm -rf "$INC"' EXIT
ln -s "$R/UniXNU-sm8750-common/kits/Sm8750Platform" "$INC/Sm8750Platform"
# The kernel the KC will link (default the 0059 one). When it exports piano_cpuidle_latency_hold (k27 0061), the build adds
# -D NATIVE_UFS_CPU_QOS=1: the KC linker takes no weak imports, so that code path only rides a kernel exporting the symbol.
KERNEL=${K27_KERNEL:-$K/out/k27/kernel-k27-0059-native.macho}
QOS=0
NM=$(piano_find_llvm_nm || true)
# grep -c reads to the end (grep -q would stop early and fail the pipe under pipefail).
if [ -n "$NM" ] && [ -f "$KERNEL" ] && [ "$("$NM" "$KERNEL" 2>/dev/null | grep -c ' _piano_cpuidle_latency_hold$' || true)" -gt 0 ]; then QOS=1; fi
if [ "$QOS" = 1 ]; then echo "NativeUfs: building with NATIVE_UFS_CPU_QOS=1 ($(basename "$KERNEL") exports piano_cpuidle_latency_hold)" >&2
else echo "NativeUfs: building without NATIVE_UFS_CPU_QOS ($(basename "$KERNEL") has no piano_cpuidle_latency_hold; K27_KERNEL=... a 0061+ kernel)" >&2; fi
# The development build (NATIVE_UFS_UNVERIFIED_ROOT) needs neither VerifiedRoot nor NativeVirtioBlock's VerifiedBlockPolicy.h.
UFS_FLAGS=(-I "$D/drivers/NativeUfs" -I "$INC" -I "$K/out/x12377/storage-abi/include" -I "$K/out/x12377/xnu-m/osfmk" -I "$D/drivers/include")
if [ "$QOS" = 1 ]; then UFS_FLAGS+=(-D NATIVE_UFS_CPU_QOS=1); fi
python3 "$D/tooling/k27/build-native-kext.py" NativeUfs "$D/drivers/NativeUfs/NativeUfs.cpp" "$D/tooling/k27/NativeKextGlue.cpp" \
  "${UFS_FLAGS[@]}" \
  -D U:TARGET_OS_OSX -D TARGET_OS_OSX=1 -D NATIVE_UFS_SM8750=1 -D 'UFS_ROOT_PARTITION="linux_rootfs"' -D NATIVE_UFS_UNVERIFIED_ROOT=1 \
  --obj "${K27_OBJ:-k27-native-obj}"
