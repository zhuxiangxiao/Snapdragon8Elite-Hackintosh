#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The 27.3 line's k27 tree: an APFS clone of PIANO_K27_TREE (never changed itself) with patches/k27-kc + patches/k273-kc applied, the segment
# addresses of 27.3's mac17j collection (k27/kc27-layout.py --write) and the native kernel relinked at them.
#
#   prepare-k27-tree.sh [KERNEL_TAG]     -> out/k273/k27-tree-gpu-tier-wc (default; k27 0077 GPU tier
#   WC on, matching the 204 live builds) or out/k273/k27-tree (PIANO_K27_GPU_TIER_WC=0 opts out);
#   its out/k27/kernel-k273-<TAG>-native.macho (TAG default 0066 when "$PIANO_K27_TREE/out/k27/kernel-k27-0066-native.macho" exists, else 0065)
#
# The kernel is the k27 tree's source (xnu-12377 + 0001-0052 + patches/k27 0053-...) with patches/k273 on top (the 27.3 line's
# kernel series: patches/k273/README.md), linked at the 27.3 collection's addresses; the kernel file is named after the k27 tag and
# the k273 series' last patch (kernel-k273-0065-s0001-native.macho). The clone's first build recompiles everything once (its objects'
# recipes name the other tree's paths), a few minutes. patches/k27 patches past the configured tree's series (K27_TREE_TOP, 0066)
# are applied to the clone too, after patches/k273, and then name the kernel (0067: kernel-k273-0067-s0001-native.macho).
# k27 0077 (GPU tier WC) is on by default — matching the 204 live builds; PIANO_K27_GPU_TIER_WC=0
# opts out (skips 0077, plain k27-tree clone).
set -euo pipefail
# Deterministic commit identity for the clone's patch commits (a fresh clone may have no git config).
GIT_COMMIT_ID=(-c user.name="piano-build" -c user.email="build@localhost")
D=$(cd "$(dirname "$0")/../.." && pwd); cd "$D"
. "$D/tooling/k27/k27-tree.sh"
SRC=$PIANO_K27_TREE
WC=${PIANO_K27_GPU_TIER_WC:-1}
TREE_NAME=k27-tree
if [ "$WC" = 1 ]; then TREE_NAME=k27-tree-gpu-tier-wc; fi
T=${K273_TREE:-$D/out/k273/$TREE_NAME}
KC=${K273_INPUTS:-$D/out/inputs/k273}/kc/kc273-mac17j.bin
if [ $# -ge 1 ]; then
  TAG=$1
elif [ -f "$SRC/out/k27/kernel-k27-0066-native.macho" ]; then
  TAG=0066
else
  TAG=0065
fi
[ -f "$KC" ] || { echo "no $KC: tooling/k273/decompress-kernelcache.py" >&2; exit 1; }
WC_HEADER=out/k27/xnu/osfmk/arm/pmap/pmap_piano_gpu_wc.h
if [ "$WC" != 1 ] && { [ -f "$T/$WC_HEADER" ] || { [ ! -d "$T" ] && [ -f "$SRC/$WC_HEADER" ]; }; }; then
  echo "k27 0077 is already present in the selected tree but PIANO_K27_GPU_TIER_WC=0 opted out; use a tree without 0077 or drop the override (0077 is on by default)." >&2
  exit 1
fi
FRESH_CLONE=0
PATCHES_APPLIED=0
if [ ! -d "$T" ]; then
  FRESH_CLONE=1
  mkdir -p "$(dirname "$T")"
  if [ "$(uname -s)" = Linux ]; then
    # GNU cp: --reflink=auto keeps it cheap on btrfs/xfs/apfs-with-reflinks and copies elsewhere.
    cp -a --reflink=auto -- "$SRC" "$T"
  else
    # BSD cp -c is an APFS clone: it fails off-APFS, cross-device or on older macOS — fall back
    # to a plain recursive copy (clearing any partial output first) rather than dying.
    cp -c -R "$SRC" "$T" 2>/dev/null || { rm -rf "$T"; cp -a "$SRC" "$T"; }
  fi
fi
# The tree's links to its sibling checkouts (sources/UniXNU -> ../../UniXNU: DarwinBoot's packed_ramdisk, ...) are relative: in
# the clone they would point next to the clone. Point them where the original's resolve.
for l in "$T"/sources/*; do
  if [ -L "$l" ] && [ "$(readlink "$l")" != "$(cd "$SRC/sources" && cd "$(readlink "$l")" 2> /dev/null && pwd -P)" ]; then
    target=$(cd "$SRC/sources" && cd "$(readlink "$l")" && pwd -P)
    rm "$l"; ln -s "$target" "$l"
  fi
done
# patches/k27-kc on the clone's KC builder (scripts/kc-build.py best-fit placement, kc_native.py
# const-to-text), before patches/k273-kc so the 27.3 collection base lands on the right builder;
# idempotent (--check / --reverse --check) like the k273-kc loop below.
for p in "$D"/k27/patches/k27-kc/*.patch; do
  if git -C "$T" apply --check "$p" 2> /dev/null; then git -C "$T" apply "$p"; echo "applied $(basename "$p")"
  elif git -C "$T" apply --reverse --check "$p" 2> /dev/null; then echo "$(basename "$p"): applied already"
  else echo "$(basename "$p") does not apply to $T" >&2; exit 1; fi
done
for p in "$D"/k27/patches/k273-kc/*.patch; do
  if git -C "$T" apply --check "$p" 2> /dev/null; then git -C "$T" apply "$p"; echo "applied $(basename "$p")"
  elif git -C "$T" apply --reverse --check "$p" 2> /dev/null; then echo "$(basename "$p"): applied already"
  else echo "$(basename "$p") does not apply to $T" >&2; exit 1; fi
done
# Idempotently apply one patch to the clone's xnu source and commit it there as
# "<prefix> <n>" so a rerun sees it applied; a source that already carries it (committed or
# not) is left exactly as it is. (grep without -q reads the whole log: -q's early exit gave
# git log a SIGPIPE, which pipefail took for "not committed".)
apply_k27_patch() {
  local p=$1 prefix=$2 n
  n=$(basename "$p" .patch)
  if git -C "$T/out/k27/xnu" log --format=%s | grep -xF "$prefix $n" > /dev/null; then
    echo "$n: applied already"
  elif git -C "$T/out/k27/xnu" apply --reverse --check "$p" 2> /dev/null; then
    echo "$n: in the source already (not committed)"
  else
    git -C "$T/out/k27/xnu" apply "$p" || { echo "$n does not apply to $T/out/k27/xnu" >&2; exit 1; }
    PATCHES_APPLIED=1; git -C "$T/out/k27/xnu" add -A && git -C "$T/out/k27/xnu" "${GIT_COMMIT_ID[@]}" commit -q -m "$prefix $n" && echo "applied $n"
  fi
}
# Phase 1 - patches/k27 newer than the configured tree's top (K27_TREE_TOP, default 0066: its
# series ends there) up to 0076, each committed in the clone as "k27 NAME": brings a clean 0066
# tree up to 0076 (0074's kern_exec.c among them) BEFORE patches/k273, so 0028's context (which
# 0074 creates) is already present. KTAG tracks the newest k27 patch across phases 1 and 3.
KTAG=$TAG
for p in "$D"/k27/patches/k27/0*.patch; do
  [ -e "$p" ] || continue
  n=$(basename "$p" .patch); num=${n%%-*}
  [ "$((10#$num))" -gt "$((10#${K27_TREE_TOP:-0066}))" ] || continue
  [ "$((10#$num))" -le 0076 ] || continue
  apply_k27_patch "$p" k27
  KTAG=$num
done
# Phase 2 - patches/k273 (0001..0028) on the clone's xnu source, each committed so a rerun sees
# it applied; 0028 now lands cleanly on 0074's kern_exec.c.
SERIES=
for p in "$D"/k27/patches/k273/*.patch; do
  [ -e "$p" ] || continue
  n=$(basename "$p" .patch)
  apply_k27_patch "$p" k273
  SERIES=-s${n%%-*}
done
# Phase 3 - patches/k27 past 0076 (0077..0082), each committed in the clone as "k27 NAME": 0077
# (GPU tier WC) honors PIANO_K27_GPU_TIER_WC, and 0078 now lands cleanly on top of 0028.
for p in "$D"/k27/patches/k27/0*.patch; do
  [ -e "$p" ] || continue
  n=$(basename "$p" .patch); num=${n%%-*}
  [ "$((10#$num))" -gt "$((10#${K27_TREE_TOP:-0066}))" ] || continue
  [ "$((10#$num))" -gt 0076 ] || continue
  if [ "$num" = 0077 ] && [ "$WC" != 1 ]; then continue; fi
  apply_k27_patch "$p" k27
  KTAG=$num
done
cd "$T"
# Ensure libArmDTPlatform.a linked into the 27.3 kernel carries k27/patches/platform/*.patch
# (ArmDTPlatform::excludeList() returning "('options')", required by k273/0030 & check-kc-gates Gate 4).
DT_LIB="$T/out/x12377/un/build/platform-12377-arm64e/ArmDTPlatform/libArmDTPlatform.a"
if [ ! -f "$DT_LIB" ] || ! python3 -c 'import pathlib,sys; sys.exit(0 if b"(\x27options\x27)" in pathlib.Path(sys.argv[1]).read_bytes() else 1)' "$DT_LIB" 2>/dev/null; then
  DT_SRC=""
  for cand_root in "${UNIXNU_RESEARCH:-}" "$D/unixnu-research" "$D/out/ci/src" "$T/sources" "$SRC/sources"; do
    [ -n "$cand_root" ] && [ -d "$cand_root/ArmDTPlatform" ] || continue
    found=$(find "$cand_root/ArmDTPlatform" -name ArmDTPlatform.cpp 2>/dev/null | head -1 || true)
    if [ -n "$found" ] && [ -f "$found" ]; then DT_SRC=$found; break; fi
  done
  RECIPE_TREE=""
  for rtree in "$T" "$SRC"; do
    if [ -f "$rtree/out/x12377/build/xnu/k27-native-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json" ]; then
      RECIPE_TREE=$rtree; break
    fi
  done
  [ -n "$DT_SRC" ] && [ -n "$RECIPE_TREE" ] || {
    echo "Error: $DT_LIB lacks ('options') exclusion (k27/patches/platform) and ArmDTPlatform.cpp or compile recipe was not found (set UNIXNU_RESEARCH)" >&2
    exit 1
  }
  DT_TMP=$(mktemp -d "${TMPDIR:-/tmp}/armdt-k273.XXXXXX")
  mkdir -p "$DT_TMP/src"
  cp -a "$(dirname "$DT_SRC")"/. "$DT_TMP/src/"
  rm -rf "$DT_TMP/src/.git"
  git -C "$DT_TMP/src" init -q
  for pfile in "$D"/k27/patches/platform/*.patch; do
    [ -f "$pfile" ] || continue
    if git -C "$DT_TMP/src" apply --check "$pfile" 2>/dev/null; then
      git -C "$DT_TMP/src" apply "$pfile"
    elif ! git -C "$DT_TMP/src" apply --reverse --check "$pfile" 2>/dev/null; then
      rm -rf "$DT_TMP"
      echo "Error: failed to apply $(basename "$pfile") to ArmDTPlatform" >&2
      exit 1
    fi
  done
  python3 - "$DT_TMP/src/ArmDTPlatform.cpp" <<'PYEOF' || { rm -rf "$DT_TMP"; echo "Error: patched ArmDTPlatform.cpp missing ('options') in excludeList()" >&2; exit 1; }
import re, sys
text = open(sys.argv[1], encoding="utf-8").read()
m = re.search(r"ArmDTPlatform::excludeList\s*\(\s*void\s*\)\s*\{([^}]*)\}", text, re.S)
if not m or "\"('options')\"" not in m.group(1) or '"()"' in m.group(1):
    sys.exit(1)
PYEOF
  PIANO_K27_TREE="$RECIPE_TREE" python3 "$D/tooling/k27/build-native-kext.py" ArmDTPlatform "$DT_TMP/src/ArmDTPlatform.cpp" \
    --out "$DT_TMP/out" -I "$DT_TMP/src"
  mkdir -p "$(dirname "$DT_LIB")"
  if command -v xcrun >/dev/null 2>&1; then
    xcrun libtool -static -o "$DT_LIB" "$DT_TMP/out"/*.o
  else
    libtool -static -o "$DT_LIB" "$DT_TMP/out"/*.o
  fi
  rm -rf "$DT_TMP"
  python3 -c 'import pathlib,sys; sys.exit(0 if b"(\x27options\x27)" in pathlib.Path(sys.argv[1]).read_bytes() else 1)' "$DT_LIB" || {
    echo "Error: rebuilt $DT_LIB still missing ('options')" >&2
    exit 1
  }
  echo "rebuilt libArmDTPlatform.a with k27/patches/platform (('options') exclusion active)"
fi
python3 k27/kc27-layout.py "$KC" "out/k27/kernel-k27-$TAG-native.macho" --natives "$D/tooling/k27/kext" --write k27/segaddrs.sh
OBJ=out/x12377/build/xnu/k27-native-obj/DEVELOPMENT_ARM64_BCM2837
rm -rf "$OBJ"/mach.development.bcm2837 "$OBJ"/mach.development.bcm2837.ctf "$OBJ"/mach.development.bcm2837.unstripped \
  "$OBJ"/mach.development.bcm2837.unstripped.noctf "$OBJ"/mach.development.bcm2837.dSYM
if [ "$FRESH_CLONE" = 1 ] || [ "$PATCHES_APPLIED" = 1 ]; then
  # A fresh tree or newly applied patches can leave stale mig-generated headers behind (e.g.
  # arcade_register_server.h from k273/0007 CONFIG_ARCADE=1); force the build to regenerate them.
  rm -rf "$T/out/x12377/build/xnu/k27-native-obj"
fi
mkdir -p "$D/out/k273"
K27_VARIANT=native ./build-k27-piano.sh > "$D/out/k273/kernel-relink.log" 2>&1 || { tail -20 "$D/out/k273/kernel-relink.log"; exit 1; }
cp "$OBJ/mach.development.bcm2837.unstripped.noctf" "out/k27/kernel-k273-$KTAG$SERIES-native.macho"
python3 k27/kc27-layout.py "$KC" "out/k27/kernel-k273-$KTAG$SERIES-native.macho" --natives "$D/tooling/k27/kext" | tail -1
echo "$T/out/k27/kernel-k273-$KTAG$SERIES-native.macho"
