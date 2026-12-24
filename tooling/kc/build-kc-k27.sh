#!/bin/bash
# Build a k27 kernel collection from a linked k27 kernel, without touching anything else.
# The KC half of the k27 tree's iterate-k27-piano.sh --no-boot, without its side effects (it overwrote out/k27/kc-k27.bin,
# rsynced to the signing host and copied kernel-k27.nm into the tablet's rig/).
#
#   build-kc-k27.sh KERNEL OUTPUT.bin [DESCRIPTOR.json ...]
#
# Environment:
#   PIANO_K27_TREE  the k27 tree (environment or ~/.config/piano/env, tooling/k27/k27-tree.sh): its KC builder, KC base and
#              layout are read, nothing is written there
#   NATIVE     whitespace-separated native kext JSONs when no descriptors are given on the command line
#   KC_BASE    the Apple 27.0.1 (26A434) vma2 kernelcache the KC is built from (default $PIANO_K27_TREE/out/kc/kc27.bin)
#   KC_BUILDER the tree's builder (default k27/kc-build27-piano.py; the 27.3 line: k27/kc-build273-piano.py of its tree,
#              tooling/k273/prepare-k27-tree.sh)
#   LLVM_NM /  the llvm-nm for the .nm dump (default: PATH, newest LLVM first, then llvm-nm-23..18;
#   LLVM_BIN    Homebrew's llvm only as a last resort on Darwin)
#   KC_NATIVE_PLACEMENT  best-fit (the default here): the native kexts' segments largest first into the smallest gaps that hold
#              them, with patches/k27-kc/0001 applied to the tree's builder (without it: first fit in link order, and a note);
#              first-fit: as the unpatched builder. KC_NATIVE_CONST_TO_TEXT=1 (patches/k27-kc/0002): relocation-free constant
#              data of a native kext in its __TEXT instead of __DATA_CONST. docs/kc-space.md.
# Output: OUTPUT.bin, OUTPUT.natives.json, OUTPUT.log, OUTPUT.nm (llvm-nm -n of KERNEL), OUTPUT.sha256; the headroom left per
# segment kind (tooling/k27/kc-space.py --brief) on stdout.
# No password, no ssh: copying the KC anywhere is the caller's business.
set -euo pipefail
PIANO_REPO=$(cd "$(dirname "$0")/../.." && pwd)   # before any cd
# shellcheck source=tooling/lib/portable.sh
. "$PIANO_REPO/tooling/lib/portable.sh"
[ "$#" -ge 2 ] || { echo "usage: $0 KERNEL OUTPUT.bin [DESCRIPTOR.json ...]" >&2; exit 2; }
KERNEL=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
OUT=$(mkdir -p "$(dirname "$2")" && cd "$(dirname "$2")" && pwd)/$(basename "$2")
shift 2
if [ "$#" -eq 0 ]; then
  native=${NATIVE:-}
  read -r -a descriptors <<< "${native//$'\n'/ }"
  set -- ${descriptors[@]+"${descriptors[@]}"}
fi
[ "$#" -gt 0 ] || { echo "native kext descriptors are required (configs/k27-native-kexts.txt)" >&2; exit 2; }
# shellcheck source=/dev/null
. "$PIANO_REPO/tooling/k27/k27-tree.sh"
T=$PIANO_K27_TREE
KC_BASE=${KC_BASE:-$T/out/kc/kc27.bin}
# llvm-nm (the .nm dump below): LLVM_NM (a command or a path) wins; then LLVM_BIN (a directory
# holding it); then the PATH names, newest LLVM first — a clean Debian/Ubuntu clone ships
# llvm-nm-NN, not llvm-nm; Homebrew's llvm only as a last resort on Darwin. Without any of
# these the error says how to fix it instead of dying on "command not found".
resolve_llvm_nm() {
  local c
  if [ -n "${LLVM_NM:-}" ]; then
    if command -v "$LLVM_NM" >/dev/null 2>&1; then command -v "$LLVM_NM"; return 0; fi
    if [ -x "$LLVM_NM" ]; then printf '%s\n' "$LLVM_NM"; return 0; fi
  fi
  if [ -n "${LLVM_BIN:-}" ] && [ -x "$LLVM_BIN/llvm-nm" ]; then printf '%s\n' "$LLVM_BIN/llvm-nm"; return 0; fi
  for c in llvm-nm llvm-nm-23 llvm-nm-22 llvm-nm-21 llvm-nm-20 llvm-nm-19 llvm-nm-18; do
    if command -v "$c" >/dev/null 2>&1; then command -v "$c"; return 0; fi
  done
  if [ "$(uname -s)" = Darwin ]; then
    for c in /opt/homebrew/opt/llvm/bin/llvm-nm /usr/local/opt/llvm/bin/llvm-nm; do
      if [ -x "$c" ]; then printf '%s\n' "$c"; return 0; fi
    done
  fi
  return 1
}
NM=$(resolve_llvm_nm) || {
  {
    echo "Error: llvm-nm not found (the KC symbol dump needs it)."
    echo "  Set LLVM_NM (a command or path) or LLVM_BIN (a directory), or install LLVM:"
    echo "  Debian/Ubuntu: apt-get install llvm   macOS: brew install llvm."
  } >&2
  exit 1
}
cd "$T"
# The kernel was linked at the segment addresses of k27/segaddrs.sh; the KC layout must agree (else relink after --write).
layout=$(python3 k27/kc27-layout.py "$KC_BASE" "$KERNEL") || exit 1
if [[ $layout == *CONFLICT* ]]; then
  echo "layout CONFLICT: run k27/kc27-layout.py $KC_BASE $KERNEL --write k27/segaddrs.sh and link again" >&2; exit 1
fi
DI="com.apple.driver.DiskImages com.apple.driver.DiskImages.FileBackingStore com.apple.driver.DiskImages.KernelBacked com.apple.driver.DiskImages.RAMBackingStore com.apple.driver.DiskImages.ReadWriteDiskImage com.apple.driver.DiskImages.UDIFDiskImage"
# The native kext rule: only this repository's kexts in a native collection (tooling/k27/check-native-kexts.py, which first
# proves on synthetic descriptors that it still refuses the VM-era kexts; docs/bringup-debugging.md §5).
python3 "$PIANO_REPO/tooling/k27/check-native-kexts.py" --self-test >&2 || exit 2
python3 "$PIANO_REPO/tooling/k27/check-native-kexts.py" "$PIANO_REPO" "$@" >&2 || exit 2
export KC_NATIVE_PLACEMENT=${KC_NATIVE_PLACEMENT:-best-fit}
# The macOS 27.3 USB consumer interface has no fileset executable but carries an
# INT64_MAX placeholder. Normalize its metadata in this task's output directory;
# the pinned input and kernel tree stay untouched. The linker then retains the
# actual codeless library, including the native descriptor's personality gates.
KC_LINK_INPUT="$OUT.input.bin"
python3 "$PIANO_REPO/tooling/k27/normalize-bluetooth-codeless.py" "$KC_BASE" "$KC_LINK_INPUT"
# shellcheck disable=SC2046,SC2086
python3 "${KC_BUILDER:-k27/kc-build27-piano.py}" "$KC_LINK_INPUT" "$KERNEL" "$OUT" --keep $(cat configs/kc-keep.txt) $DI --native "$@" > "${OUT%.bin}.log" 2>&1 \
  || { tail -20 "${OUT%.bin}.log"; exit 1; }
grep -E "problem|wrote" "${OUT%.bin}.log" | cut -c1-120
grep -q "^native placement ($KC_NATIVE_PLACEMENT)" "${OUT%.bin}.log" \
  || echo "note: the k27 tree's KC builder lacks patches/k27-kc/0001: native kexts placed first fit in link order (patches/k27-kc/README.md)"
# The builder can leave the com.apple.kernel entry's cpusubtype off the fileset root's; align it in place before
# anything measures or hashes the KC (tools/check-kc-gates.py gate 4 enforces the same equality).
python3 "$PIANO_REPO/tooling/kc/align-kc-cpusubtype.py" "$OUT"
python3 "$PIANO_REPO/tooling/k27/kc-space.py" "$OUT" --brief || true
python3 "$PIANO_REPO/tooling/k27/check-native-kexts.py" "$PIANO_REPO" --kc-log "${OUT%.bin}.log" || { rm -f "$OUT"; exit 2; }
# KC_COMPACT_LINKEDIT=1 (the 27.3 line: tooling/k273/build-k273-image.sh): only the kept entries' symbols in __LINKEDIT
# (tooling/k273/compact-kc-linkedit.py; 27.3's mac17j base carries the symbols of 370 kexts, 21 MB more than ours keeps).
if [ "${KC_COMPACT_LINKEDIT:-0}" = 1 ]; then
  if ! python3 "$PIANO_REPO/tooling/k273/compact-kc-linkedit.py" "$OUT" "$OUT.compact" || ! mv "$OUT.compact" "$OUT"; then
    rm -f "$OUT" "$OUT.compact"
    exit 1
  fi
fi
"$NM" -n "$KERNEL" > "${OUT%.bin}.nm"
piano_sha256_lines "$KERNEL" "$OUT" | tee "${OUT%.bin}.sha256"
