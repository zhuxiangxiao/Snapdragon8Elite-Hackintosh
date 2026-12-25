#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build drivers/PianoCdsp (SM8750 Hexagon V79 CDSP + FastRPC + APPS SMMU + ANE bridge) as a k27 native kext.
#   environment: PIANO_K27_TREE, K27_OBJ (default k27-native-obj), K27_KERNEL
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-tree.sh"; K=$PIANO_K27_TREE
P=$D/drivers/PianoCdsp
PP=$D/drivers/PianoPower
O=$D/out/native-kexts/PianoCdsp
mkdir -p "$O"

python3 "$D/tooling/k27/check-kext-sysctls.py" "$D"

python3 "$D/tooling/k27/build-native-kext.py" PianoCdsp \
  "$P/PianoCdspService.cpp" \
  "$D/tooling/k27/NativeKextGlue.cpp" \
  "$P/PianoCdspCore.c" \
  "$P/PianoFastRpcCore.c" \
  "$P/PianoCdspFirmware.c" \
  "$PP/FatVolume.c" \
  "$PP/QcomMdt.c" \
  "$PP/QcomSmem.c" \
  "$PP/QcomSmp2p.c" \
  "$PP/QcomGlink.c" \
  "$PP/QcomQmp.c" \
  "$PP/QcomRpmh.c" \
  "$PP/Sm8750Scm.c" \
  -I "$P" -I "$PP" -D U:TARGET_OS_OSX -D TARGET_OS_OSX=1 \
  --obj "${K27_OBJ:-k27-native-obj}"

KERNEL=${K27_KERNEL:-$K/out/k27/kernel-k27-${K27_TREE_TOP:-0066}-native.macho}
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" \
  --library-prefix _native_ufs_part_ \
  --library-prefix _sm8750_rpmh_drv2_owner \
  --library-prefix _sm8750_scm_owner \
  --library-prefix _sm8750_apps_smmu_owner \
  --library-prefix __ZNK9IOSurface \
  --library-prefix __ZN20IOSurfaceSharedEvent \
  --library-prefix __ZNK20IOSurfaceSharedEvent | cut -c1-160 >&2
