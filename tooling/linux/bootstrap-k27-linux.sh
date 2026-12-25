#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Zero-Xcode, zero-KDK Linux bootstrap for the k27 native XNU kernel, kext compile recipes
# (out/x12377/build/xnu/k27-native-obj), and driver header directories.
#
# Backported from the verified Debian aarch64 build host pipeline and UniXNU's
# scripts/linux/{setup-toolchain.py,prepare-xnu.py} + scripts/build-firehose.sh.
#
# Usage:
#   tooling/linux/bootstrap-k27-linux.sh [--dry-run] [--check] [STAGE...]
#
# Stages (default: toolchain tree xnu ldc fakeroot headers platform kernel; optional: verify):
#   toolchain   Verify UNIXNU_TOOLCHAIN (patched clang, cctools ld64, mig, iig, xcrun shim)
#   tree        Fetch k27-tree (with patches/k27-tree 0001..0003) and pinned UniXNU/ArmDTPlatform/ArmCpu
#   xnu         Fetch xnu-12377.121.6, apply patches/xnu-12377 + k27/patches/k27 0055..K27_TREE_TOP,
#               and apply Linux XNU buildability rewrites (mawk, arm64_isa_compatibility, kextsymboltool)
#   ldc         Wire out/x12377/ldc/ld -> cctools ld64 and out/x12377/xnu-m -> out/k27/xnu
#   fakeroot    Install Apple OSS headers (AvailabilityVersions, libplatform, libdispatch), run XNU
#               installhdrs, and compile libcc_kext.a + libfirehose_kernel.a purely on Linux (no Xcode)
#   headers     Wire out/x12377/{inc-gfx,inc-hid,storage-abi,inc-net-piano} header links for kexts
#               (SDK links require MACOS_SDK; kernel-only builds skip missing SDK links cleanly)
#   platform    Bootstrap pass-1 XNU recipes + compile libArmDTPlatform.a and libArmCpu.a
#   kernel      Build pass-2 K27_VARIANT=native kernel -> $OUT/kernel-k27-native.macho
#   verify      Check that pinned Apple OSS commits still exist upstream (monthly dependency check)
#
# Environment:
#   UNIXNU_TOOLCHAIN  Linux cross-toolchain prefix (default: /opt/unixnu-linux)
#   UNIXNU_RESEARCH   Pinned upstream checkouts dir (default: <repo>/unixnu-research)
#   K27_DIR           Destination k27-tree dir (default: $UNIXNU_RESEARCH/k27-tree)
#   WORK              Scratch build dir (default: <repo>/out/linux-k27)
#   OUT               Output artifact dir (default: $WORK/out)
#   K27_TREE_TOP      Last patch number in k27/patches/k27 to apply (default: 0066)
#   MACOS_SDK         Optional MacOSX SDK path (needed for inc-gfx/inc-hid/storage-abi kext headers)
#   JOBS              Parallel jobs (default: nproc)
set -euo pipefail

D=$(cd "$(dirname "$0")/../.." && pwd)
# shellcheck source=tooling/lib/portable.sh
. "$D/tooling/lib/portable.sh"

DRY_RUN=0
CHECK_ONLY=0
STAGES=()
while [ $# -gt 0 ]; do
  case "$1" in
    --dry-run) DRY_RUN=1; shift ;;
    --check) CHECK_ONLY=1; shift ;;
    -h|--help)
      sed -n '2,35p' "$0" | sed 's/^# \{0,1\}//'
      exit 0 ;;
    *) STAGES+=("$1"); shift ;;
  esac
done

TOOLCHAIN=${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}
RESEARCH=${UNIXNU_RESEARCH:-$D/unixnu-research}
WORK=${WORK:-$D/out/linux-k27}
OUT=${OUT:-$WORK/out}
M=${K27_DIR:-$RESEARCH/k27-tree}
X=$M/out/x12377
TOP=${K27_TREE_TOP:-0066}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}

# Pinned Apple OSS & LLVM sources (matching UniXNU scripts/linux/prepare-xnu.py)
XNU_URL=https://github.com/apple-oss-distributions/xnu.git
XNU_COMMIT=ac9718fb1af618d5ce8678d0dc6e8a58f252216f            # xnu-12377.121.6
XNU_DRIVERKIT_COMMIT=2c2f96dc2b9a4408a43d3150ae9c105355ca3daa  # xnu-10063.121.3^{} (omitted iokit/DriverKit/*.h)
XNU_TRUSTCACHE_COMMIT=aca3beaa3dfbd42498b42c5e5ce20a938e6554e5 # xnu-8796.101.5^{}  (omitted EXTERNAL_HEADERS/TrustCache/*.h)
DISPATCH_URL=https://github.com/apple-oss-distributions/libdispatch.git
DISPATCH_COMMIT=701f4d1a24ae9c6863901bbbb22624b7d1b87321       # libdispatch-1542.100.32
PLATFORM_URL=https://github.com/apple-oss-distributions/libplatform.git
PLATFORM_COMMIT=b7ed7cf5cf7dd12b98672435db2225a860f199d8       # libplatform-375.120.2
AVAIL_URL=https://github.com/apple-oss-distributions/AvailabilityVersions.git
AVAIL_COMMIT=149b1777f3e8c2133042d8e188f72e3adf6a7110          # AvailabilityVersions-157.2
LLVM_URL=https://github.com/llvm/llvm-project.git
LLVM_COMMIT=58c46bae21181fb4240cf964461bea738d96d50e
LIBC_URL=https://github.com/apple-oss-distributions/Libc.git
LIBC_COMMIT=899a3b2d52d95d75e05fb286a5e64975ec3de757           # Libc-1592.100.35
IONET_URL=https://github.com/apple-oss-distributions/IONetworkingFamily.git
IONET_COMMIT=bb910e2b458939f6b1f53c0fa6907f258b431ea4          # IONetworkingFamily-188

say() { printf '== [linux-k27] %s\n' "$*"; }

pin() {
  python3 - "$D/scripts" "$D/configs/unixnu.lock" "$1" "$2" <<'PY'
import sys
sys.path.insert(0, sys.argv[1])
from repo_manifest import load_manifest
print(load_manifest(sys.argv[2])['pin'][sys.argv[3]][sys.argv[4]])
PY
}

fetch_shallow() {
  local url=$1 commit=$2 dest=$3
  if [ "$(git -C "$dest" rev-parse HEAD 2>/dev/null || true)" = "$commit" ]; then
    return 0
  fi
  rm -rf "$dest"
  git init -q "$dest"
  git -C "$dest" remote add origin "$url"
  git -C "$dest" fetch -q --depth 1 origin "$commit" || git -C "$dest" fetch -q origin
  git -C "$dest" checkout -q --detach "$commit"
  [ "$(git -C "$dest" rev-parse HEAD)" = "$commit" ] || { echo "Error: $dest HEAD mismatch (want $commit)" >&2; return 1; }
}

fetch_sparse() {
  local url=$1 commit=$2 dest=$3
  shift 3
  if [ "$(git -C "$dest" rev-parse HEAD 2>/dev/null || true)" = "$commit" ]; then
    return 0
  fi
  rm -rf "$dest"
  git init -q "$dest"
  git -C "$dest" sparse-checkout set --no-cone "$@"
  git -C "$dest" remote add origin "$url"
  git -C "$dest" fetch -q --depth 1 --filter=blob:none origin "$commit" || git -C "$dest" fetch -q --filter=blob:none origin
  git -C "$dest" checkout -q --detach "$commit"
  [ "$(git -C "$dest" rev-parse HEAD)" = "$commit" ] || { echo "Error: $dest HEAD mismatch (want $commit)" >&2; return 1; }
}

export_linux_toolchain_env() {
  export UNIXNU_TOOLCHAIN="$TOOLCHAIN"
  export CLT_PREFIX="$TOOLCHAIN/CommandLineTools/usr"
  export XCTOOLCHAIN_PREFIX="$TOOLCHAIN/XcodeDefault.xctoolchain/usr"
  export PATH="$CLT_PREFIX/bin:$XCTOOLCHAIN_PREFIX/bin:$TOOLCHAIN/bin:$PATH"
  export XNU_TOOLCHAIN_BIN="$CLT_PREFIX/bin $XCTOOLCHAIN_PREFIX/bin $TOOLCHAIN/llvm/bin $TOOLCHAIN/bin"
  export CROSS_CLANG="${CROSS_CLANG:-$TOOLCHAIN/llvm/bin/clang}"
  export UNIXNU_SDKROOT="$X/fakeroot"
  export UNIXNU_SDK_VERSION="26.0"
  export UNIXNU_PLATFORM_PATH="$X/fakeroot/Platforms/iPhoneOS.platform"
  case " ${CCC_OVERRIDE_OPTIONS:-} " in
    *" +-Wno-unused-but-set-global "*) ;;
    *) export CCC_OVERRIDE_OPTIONS="${CCC_OVERRIDE_OPTIONS:+$CCC_OVERRIDE_OPTIONS }+-Wno-unknown-warning-option +-Wno-unused-but-set-global" ;;
  esac
}

stage_toolchain() {
  say "toolchain check ($TOOLCHAIN)"
  local missing=()
  local req_bins=(
    "$TOOLCHAIN/llvm/bin/clang"
    "$TOOLCHAIN/CommandLineTools/usr/bin/ld"
    "$TOOLCHAIN/CommandLineTools/usr/bin/libtool"
    "$TOOLCHAIN/CommandLineTools/usr/bin/lipo"
    "$TOOLCHAIN/CommandLineTools/usr/bin/mig"
    "$TOOLCHAIN/CommandLineTools/usr/bin/xnu-host-cc"
  )
  local b
  for b in "${req_bins[@]}"; do
    [ -x "$b" ] || missing+=("$b")
  done
  command -v xcrun >/dev/null 2>&1 || missing+=("xcrun (in PATH)")
  command -v unifdef >/dev/null 2>&1 || missing+=("unifdef")
  command -v make >/dev/null 2>&1 || missing+=("make")
  command -v bison >/dev/null 2>&1 || missing+=("bison")
  command -v flex >/dev/null 2>&1 || missing+=("flex")

  if [ "${#missing[@]}" -gt 0 ]; then
    if [ "$DRY_RUN" = 1 ]; then
      echo "  [dry-run] missing toolchain components: ${missing[*]}"
      return 0
    fi
    {
      echo "Error: Linux XNU cross-toolchain is incomplete at UNIXNU_TOOLCHAIN=$TOOLCHAIN:"
      for b in "${missing[@]}"; do echo "  - missing: $b"; done
      echo ""
      echo "Install it once on Linux using the pinned UniXNU installer (or use container/Containerfile):"
      echo "  python3 scripts/fetch-pins.py --only UniXNU"
      echo "  sudo python3 \"$RESEARCH/UniXNU/scripts/linux/setup-toolchain.py\" \"$TOOLCHAIN\" -j \"$JOBS\""
    } >&2
    return 1
  fi
  if [ "$DRY_RUN" != 1 ]; then
    if ! printf '#if __has_builtin(__builtin_xnu_type_summary)\nok\n#endif\n' \
         | "$TOOLCHAIN/llvm/bin/clang" -target arm64e-apple-ios26.0 -E - 2>/dev/null | grep -qx ok; then
      echo "Error: $TOOLCHAIN/llvm/bin/clang lacks __builtin_xnu_type_summary (needs UniXNU setup-toolchain.py)" >&2
      return 1
    fi
  fi
  echo "  OK: $TOOLCHAIN (XNU clang + cctools ld64 + mig + xcrun)"
}

stage_tree() {
  say "tree ($M)"
  if [ "$DRY_RUN" = 1 ]; then
    echo "  [dry-run] would fetch k27-tree -> $M and UniXNU,ArmDTPlatform,ArmCpu -> $RESEARCH"
    return 0
  fi
  mkdir -p "$WORK" "$OUT" "$RESEARCH"
  UNIXNU_RESEARCH="$RESEARCH" python3 "$D/scripts/fetch-pins.py" --only UniXNU,ArmDTPlatform,ArmCpu
  bash "$D/tooling/k27/fetch-k27-tree.sh" "$M" "$D/configs/unixnu.lock"
}

stage_xnu() {
  say "xnu (xnu-12377.121.6 + patches/xnu-12377 + k27/patches/k27 0055..$TOP + Linux rewrites)"
  local T=$M/out/k27/xnu
  if [ "$DRY_RUN" = 1 ]; then
    echo "  [dry-run] would prepare $T (top=$TOP) and apply Linux source rewrites"
    return 0
  fi
  mkdir -p "$M/out/k27"
  if [ ! -f "$T/.piano-series" ] || [ "$(cat "$T/.piano-series")" != "$TOP" ]; then
    fetch_shallow "$XNU_URL" "$XNU_COMMIT" "$T"
    local am=(git -C "$T" -c user.name=k27-tree -c user.email=k27-tree@fetch.invalid am -q --whitespace=nowarn --committer-date-is-author-date)
    "${am[@]}" "$M"/patches/xnu-12377/00*.patch
    local p n
    for p in "$D"/k27/patches/k27/0*.patch; do
      [ -e "$p" ] || continue
      n=$(basename "$p"); n=${n%%-*}
      [ "$((10#$n))" -gt 54 ] && [ "$((10#$n))" -le "$((10#$TOP))" ] || continue
      "${am[@]}" "$p"
    done
    echo "$TOP" > "$T/.piano-series"
  fi
  # Restore omitted public headers from earlier Apple OSS XNU tags (matching UniXNU scripts/prepare-xnu-source.py):
  #   - iokit/DriverKit/*.h and iokit/DriverKit/crypto/*.h from xnu-10063.121.3
  #   - EXTERNAL_HEADERS/TrustCache/*.h (incl. TrustCache/API.h) from xnu-8796.101.5
  if [ ! -f "$T/EXTERNAL_HEADERS/TrustCache/API.h" ]; then
    local dk_src=$WORK/src/xnu-driverkit-headers
    local tc_src=$WORK/src/xnu-trustcache-headers
    mkdir -p "$WORK/src"
    fetch_sparse "$XNU_URL" "$XNU_DRIVERKIT_COMMIT" "$dk_src" iokit/DriverKit
    fetch_sparse "$XNU_URL" "$XNU_TRUSTCACHE_COMMIT" "$tc_src" EXTERNAL_HEADERS/TrustCache
    python3 - "$dk_src/iokit/DriverKit" "$T/iokit/DriverKit" "$tc_src/EXTERNAL_HEADERS/TrustCache" "$T/EXTERNAL_HEADERS/TrustCache" <<'PY'
from pathlib import Path
import shutil, sys

pairs = [
    (Path(sys.argv[1]), Path(sys.argv[2])),
    (Path(sys.argv[3]), Path(sys.argv[4])),
]
restored = 0
for src_root, dst_root in pairs:
    if not src_root.is_dir():
        raise SystemExit(f"Missing sparse header source: {src_root}")
    for src in sorted(src_root.rglob("*.h")):
        rel = src.relative_to(src_root)
        dst = dst_root / rel
        if not dst.exists():
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)
            restored += 1
if not (Path(sys.argv[4]) / "API.h").is_file():
    raise SystemExit("Failed to restore EXTERNAL_HEADERS/TrustCache/API.h")
print(f"  restored {restored} omitted public XNU headers (DriverKit + TrustCache)")
PY
  fi
  # When building without a macOS KDK, restore the compile-only CoreEntitlements V2 stand-in headers
  # deleted by k27-tree patch 0003 (0003 switched to KDK headers; the stand-in lives in $T's own pre-0003 commit).
  if [ ! -d "${KDKROOT:-$M/out/k27/kdk-notb}" ] && [ ! -f "$T/EXTERNAL_HEADERS/CoreEntitlements/V2/API.h" ]; then
    local ce_del
    ce_del=$(git -C "$T" log --format=%H --diff-filter=D -n 1 -- EXTERNAL_HEADERS/CoreEntitlements/V2/API.h || true)
    if [ -n "$ce_del" ]; then
      git -C "$T" checkout "${ce_del}^" -- EXTERNAL_HEADERS/CoreEntitlements/V2/API.h EXTERNAL_HEADERS/CoreEntitlements/V2/Kernel.h
      echo "  restored zero-KDK CoreEntitlements/V2 headers from ${ce_del:0:12}^"
    else
      echo "Error: CoreEntitlements/V2/API.h missing and no pre-0003 commit found in $T" >&2
      return 1
    fi
  fi
  # Apply the 3 Linux XNU source compatibility rewrites (matching UniXNU scripts/linux/prepare-xnu.py):
  #   1. mawk rejects `\(sy_call_t *\)` in bsd/kern/makesyscalls.sh
  #   2. arm64_isa_compatibility.h expects __apple_build_version__ for standard v0.4s syntax
  #   3. SETUP/kextsymboltool seekFile() treats Linux lseek(/dev/null) == 0 as disk full
  python3 - "$T" "$X/build/xnu" <<'PY'
from pathlib import Path
import sys

xnu = Path(sys.argv[1])
build_dir = Path(sys.argv[2])

makesyscalls = xnu / 'bsd/kern/makesyscalls.sh'
text = makesyscalls.read_text()
if '\\(sy_call_t *\\)' in text:
    makesyscalls.write_text(text.replace('\\(sy_call_t *\\)', '(sy_call_t *)'))
if build_dir.is_dir():
    for generated in build_dir.rglob('*.c'):
        if b'\\(sy_call_t' in generated.read_bytes():
            generated.unlink()

isa = xnu / 'osfmk/arm64/corecrypto/arm64_isa_compatibility.h'
isa_old = '#if defined(__clang__) && ((defined(__apple_build_version__) && __apple_build_version__ > 5010000))\n'
isa_new = '#if defined(__clang__) && (!defined(__apple_build_version__) || __apple_build_version__ > 5010000)\n'
text = isa.read_text()
if isa_old in text:
    isa.write_text(text.replace(isa_old, isa_new))

tool = xnu / 'SETUP/kextsymboltool/kextsymboltool.c'
seek_old = '\tif (offset != lseek(fd, offset, SEEK_SET)) {\n\t\terr = kErrorDiskFull;\n\t} else {\n\t\terr = kErrorNone;\n\t}\n'
seek_new = (
    '\tif (offset != lseek(fd, offset, SEEK_SET)) {\n'
    '\t\tstruct stat st;\n'
    '\t\tif (0 == fstat(fd, &st) && S_ISCHR(st.st_mode)) {\n'
    '\t\t\treturn kErrorNone;\n'
    '\t\t}\n'
    '\t\terr = kErrorDiskFull;\n'
    '\t} else {\n'
    '\t\terr = kErrorNone;\n'
    '\t}\n'
)
text = tool.read_text()
if 'S_ISCHR' not in text:
    if text.count(seek_old) != 1:
        raise SystemExit(f'{tool}: seekFile() body not found')
    text = text.replace(seek_old, seek_new)
    if '#include <sys/stat.h>' not in text:
        text = text.replace('#include <sys/types.h>', '#include <sys/types.h>\n#include <sys/stat.h>', 1)
    tool.write_text(text)
PY
  git -C "$T" log --oneline -1
}

stage_ldc() {
  say "ldc & xnu-m links"
  if [ "$DRY_RUN" = 1 ]; then
    echo "  [dry-run] would link $X/ldc/ld -> $TOOLCHAIN/CommandLineTools/usr/bin/ld and $X/xnu-m -> $M/out/k27/xnu"
    return 0
  fi
  mkdir -p "$X/ldc"
  ln -sfn "$TOOLCHAIN/CommandLineTools/usr/bin/ld" "$X/ldc/ld"
  ln -sfn "$M/out/k27/xnu" "$X/xnu-m"
}

stage_fakeroot() {
  say "fakeroot (Apple OSS headers + Linux libcc_kext.a + Linux libfirehose_kernel.a)"
  if [ "$DRY_RUN" = 1 ]; then
    echo "  [dry-run] would build fakeroot headers, libcc_kext.a, and libfirehose_kernel.a in $X/fakeroot"
    return 0
  fi
  export_linux_toolchain_env
  local FR=$X/fakeroot
  local S=$WORK/src
  mkdir -p "$S" "$FR/usr/include" "$FR/usr/local/include/os" "$FR/usr/local/include/kernel/os" \
    "$FR/usr/local/lib/kernel" "$FR/AppleInternal" \
    "$FR/System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders/platform"

  # TargetConditionals.h from pinned UniXNU linux scripts
  local tc_src=$RESEARCH/UniXNU/scripts/linux/TargetConditionals.h
  [ -f "$tc_src" ] || { echo "Error: missing $tc_src (run stage tree first)" >&2; return 1; }
  cp "$tc_src" "$FR/usr/include/TargetConditionals.h"

  fetch_shallow "$DISPATCH_URL" "$DISPATCH_COMMIT" "$S/libdispatch"
  fetch_shallow "$PLATFORM_URL" "$PLATFORM_COMMIT" "$S/libplatform"
  fetch_shallow "$AVAIL_URL" "$AVAIL_COMMIT" "$S/AvailabilityVersions"

  if [ ! -x "$FR/usr/local/libexec/availability.pl" ]; then
    make -C "$S/AvailabilityVersions" install -j"$JOBS" \
      OBJROOT="$WORK/build/availability" SYMROOT="$WORK/build/availability" \
      DSTROOT="$FR" > "$WORK/availability.log" 2>&1 || { tail -20 "$WORK/availability.log" >&2; return 1; }
  fi
  cp -R "$S/libplatform/include/." "$FR/usr/local/include/"
  cp -R "$S/libplatform/private/." "$FR/usr/local/include/"
  cp -R "$S/libplatform/private/platform/." "$FR/System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders/platform/"

  local h
  for h in "$S"/libdispatch/os/*.h; do
    unifdef -DKERNEL=1 -DOS_FIREHOSE_SPI=1 -DOS_VOUCHER_ACTIVITY_SPI_TYPES=1 -UOS_VOUCHER_ACTIVITY_SPI \
      -o "$FR/usr/local/include/os/$(basename "$h")" "$h" || [ $? -eq 1 ]
  done
  if [ -d "$S/libdispatch/src/firehose" ]; then
    mkdir -p "$FR/usr/local/include/firehose"
    cp -R "$S/libdispatch/src/firehose/"*.h "$FR/usr/local/include/firehose/" 2>/dev/null || true
  fi

  # 1. XNU installhdrs (populates Kernel.framework headers in fakeroot)
  K27_HEADERS_ONLY=1 K27_VARIANT=native JOBS="$JOBS" UNIXNU_TOOLCHAIN="$TOOLCHAIN" \
    bash "$M/build-k27-piano.sh"

  # 2. Build libcc_kext.a from compiler-rt profile sources + Libc headers (no Xcode)
  if [ ! -f "$FR/usr/local/lib/kernel/libcc_kext.a" ]; then
    local cc_dir=$X/linux-cckext
    mkdir -p "$cc_dir/objs"
    fetch_sparse "$LLVM_URL" "$LLVM_COMMIT" "$cc_dir/llvm-project" \
      compiler-rt/lib/profile compiler-rt/include/profile
    fetch_sparse "$LIBC_URL" "$LIBC_COMMIT" "$cc_dir/Libc" include
    local rt=$cc_dir/llvm-project/compiler-rt
    local prof_objs=()
    local name
    for name in InstrProfiling InstrProfilingBuffer InstrProfilingPlatformDarwin \
                InstrProfilingWriter InstrProfilingInternal InstrProfilingVersionVar; do
      xcrun clang -target arm64e-apple-ios26.0 -arch arm64e -isysroot "$FR" \
        -mkernel -DKERNEL_USE -O3 -fPIC -w \
        -I "$rt/include" \
        -I "$FR/System/Library/Frameworks/Kernel.framework/Headers" \
        -idirafter "$cc_dir/Libc/include" \
        -idirafter "$M/out/k27/xnu/libsyscall/wrappers" \
        -c "$rt/lib/profile/${name}.c" -o "$cc_dir/objs/${name}.o"
      prof_objs+=("$cc_dir/objs/${name}.o")
    done
    xcrun libtool -static -o "$FR/usr/local/lib/kernel/libcc_kext.a" "${prof_objs[@]}"
    echo "  built libcc_kext.a ($(piano_sha256_file "$FR/usr/local/lib/kernel/libcc_kext.a" | cut -c1-16))"
  fi

  # 3. Build libfirehose_kernel.a directly on Linux (one C file, matching UniXNU build-firehose.sh)
  if [ ! -f "$FR/usr/local/lib/kernel/libfirehose_kernel.a" ]; then
    mkdir -p "$WORK/build/firehose/obj"
    xcrun --sdk iphoneos clang -target arm64e-apple-ios26.0 -std=gnu11 -Os -g \
      -mkernel -nostdinc -Wno-packed \
      -DKERNEL=1 -DDISPATCH_USE_DTRACE=0 -DOS_ATOMIC_CONFIG_MEMORY_ORDER_DEPENDENCY=1 \
      -DOS_ATOMIC_CONFIG_STARVATION_FREE_ONLY=0 \
      -I"$S/libdispatch" \
      -I"$FR/System/Library/Frameworks/Kernel.framework/PrivateHeaders" \
      -I"$FR/System/Library/Frameworks/Kernel.framework/Headers" \
      -I"$FR/usr/local/include/os" \
      -I"$FR/usr/local/include/firehose" \
      -I"$FR/usr/include" \
      -I"$FR/usr/local/include" \
      -I"$M/out/k27/xnu/EXTERNAL_HEADERS" \
      -c "$S/libdispatch/src/firehose/firehose_buffer.c" \
      -o "$WORK/build/firehose/obj/firehose_buffer.o"
    xcrun libtool -static -o "$FR/usr/local/lib/kernel/libfirehose_kernel.a" \
      "$WORK/build/firehose/obj/firehose_buffer.o"
    unifdef -DKERNEL=1 -DOS_FIREHOSE_SPI=1 -DOS_VOUCHER_ACTIVITY_SPI_TYPES=1 -UOS_VOUCHER_ACTIVITY_SPI \
      -o "$FR/usr/local/include/kernel/os/firehose_buffer_private.h" \
      "$S/libdispatch/os/firehose_buffer_private.h" || [ $? -eq 1 ]
    echo "  built libfirehose_kernel.a ($(piano_sha256_file "$FR/usr/local/lib/kernel/libfirehose_kernel.a" | cut -c1-16))"
  fi
}

stage_headers() {
  say "kext header links under $X"
  local sdk=""
  sdk=$(piano_find_macos_sdk || true)
  if [ "$DRY_RUN" = 1 ]; then
    echo "  [dry-run] would wire inc-net-piano (IONetworkingFamily-188) and SDK links (MACOS_SDK=${sdk:-unset})"
    return 0
  fi
  mkdir -p "$X/inc-net-piano/IOKit" "$X/inc-gfx/IOKit" "$X/inc-hid/IOKit" "$X/storage-abi/include/IOKit"

  # Open-source IONetworkingFamily headers for PianoNullEthernet & PianoWifiEthernet
  local ionet=$M/.cache/IONetworkingFamily-188
  fetch_shallow "$IONET_URL" "$IONET_COMMIT" "$ionet"
  if [ -d "$ionet/IONetworkingFamily" ]; then
    ln -sfn "$ionet/IONetworkingFamily" "$X/inc-net-piano/IOKit/network"
  else
    ln -sfn "$ionet" "$X/inc-net-piano/IOKit/network"
  fi

  if [ -n "$sdk" ] && [ -d "$sdk/System/Library/Frameworks/Kernel.framework/Headers/IOKit" ]; then
    local kfh=$sdk/System/Library/Frameworks/Kernel.framework/Headers
    local kio=$kfh/IOKit
    [ -d "$kio/graphics" ] && ln -sfn "$kio/graphics" "$X/inc-gfx/IOKit/graphics"
    for d in hidevent hidsystem; do
      [ -d "$kio/$d" ] && ln -sfn "$kio/$d" "$X/inc-hid/IOKit/$d"
    done
    # IOKit/hid: a real directory of per-file links (not a directory symlink) so the
    # IOHIDPrivateKeys.h placeholder below lands beside the SDK's own headers and
    # $sdk itself is never written.
    if [ -d "$kio/hid" ]; then
      mkdir -p "$X/inc-hid/IOKit/hid"
      local f
      for f in "$kio/hid"/*; do
        [ -e "$f" ] || continue
        ln -sfn "$f" "$X/inc-hid/IOKit/hid/$(basename "$f")"
      done
      if [ ! -e "$X/inc-hid/IOKit/hid/IOHIDPrivateKeys.h" ]; then
        printf '#pragma once\n' > "$X/inc-hid/IOKit/hid/IOHIDPrivateKeys.h"
        echo "  note: IOHIDPrivateKeys.h is absent from the SDK; wrote a placeholder under $X/inc-hid/IOKit/hid"
      fi
    fi
    # HIDDriverKit/DriverKit: the DriverKit headers the kexts' HID stack includes.
    for d in HIDDriverKit DriverKit; do
      [ -d "$kfh/$d" ] && ln -sfn "$kfh/$d" "$X/inc-hid/$d"
    done
    [ -d "$kio/storage" ] && ln -sfn "$kio/storage" "$X/storage-abi/include/IOKit/storage"
    echo "  wired SDK kernel headers from $sdk"
  else
    echo "  note: MACOS_SDK not found; skipped inc-gfx/inc-hid/storage-abi symlinks (kernel build does not need them)"
  fi
}

stage_platform() {
  say "platform (ArmDTPlatform, ArmCpu)"
  if [ "$DRY_RUN" = 1 ]; then
    echo "  [dry-run] would run pass-1 XNU recipe generation and build libArmDTPlatform.a + libArmCpu.a"
    return 0
  fi
  export_linux_toolchain_env
  local P=$X/un/build/platform-12377-arm64e
  mkdir -p "$P/ArmDTPlatform" "$P/ArmCpu"

  # Pass 1: generate kernel objects and compile recipes (link is expected to stop without platform libs)
  K27_VARIANT=native K27_EXTRA_LD='' JOBS="$JOBS" UNIXNU_TOOLCHAIN="$TOOLCHAIN" \
    bash "$M/build-k27-piano.sh" > "$WORK/kernel-pass1.log" 2>&1 || true

  local obj_dir=$X/build/xnu/k27-native-obj/DEVELOPMENT_ARM64_BCM2837
  local cpp_recipe=$obj_dir/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json
  local c_recipe=$obj_dir/bsd/DEVELOPMENT/bsd_init.o.json
  if [ ! -f "$cpp_recipe" ] || [ ! -f "$c_recipe" ]; then
    echo "Error: pass-1 XNU build stopped before producing full kernel compile recipes" >&2
    echo "  cpp_recipe ($cpp_recipe): $([ -f "$cpp_recipe" ] && echo present || echo MISSING)" >&2
    echo "  c_recipe   ($c_recipe): $([ -f "$c_recipe" ] && echo present || echo MISSING)" >&2
    echo "--- kernel-pass1.log errors ---" >&2
    grep -nE 'error:|fatal error:|Stop\.|Error [0-9]' "$WORK/kernel-pass1.log" | head -40 >&2 || true
    echo "--- kernel-pass1.log tail ---" >&2
    tail -40 "$WORK/kernel-pass1.log" >&2 || true
    return 1
  fi

  local name src src_dir build_src patch_src pfile
  for name in ArmDTPlatform ArmCpu; do
    src=$(find "$RESEARCH/$name" -name "$name.cpp" | head -1)
    [ -f "$src" ] || { echo "Error: missing $name.cpp under $RESEARCH/$name" >&2; return 1; }
    src_dir=$(dirname "$src")
    build_src=$src
    if [ "$name" = ArmDTPlatform ]; then
      patch_src="$WORK/platform/$name-src"
      rm -rf "$patch_src"
      mkdir -p "$patch_src"
      cp -a "$src_dir"/. "$patch_src"/
      git -C "$patch_src" init -q
      for pfile in "$D"/k27/patches/platform/*.patch; do
        [ -f "$pfile" ] || continue
        git -C "$patch_src" apply "$pfile" || { echo "Error: failed to apply $pfile" >&2; rm -rf "$patch_src/.git"; return 1; }
      done
      rm -rf "$patch_src/.git"
      # Hard assertion: ArmDTPlatform::excludeList() must return "('options')", never empty "()".
      python3 - "$patch_src/ArmDTPlatform.cpp" <<'PYEOF' || { echo "Error: patched ArmDTPlatform.cpp missing ('options') in excludeList()" >&2; return 1; }
import re, sys
text = open(sys.argv[1], encoding="utf-8").read()
m = re.search(r"ArmDTPlatform::excludeList\s*\(\s*void\s*\)\s*\{([^}]*)\}", text, re.S)
if not m or "\"('options')\"" not in m.group(1) or '"()"' in m.group(1):
    sys.exit(1)
PYEOF
      build_src="$patch_src/ArmDTPlatform.cpp"
      src_dir="$patch_src"
    fi
    PIANO_K27_TREE="$M" python3 "$D/tooling/k27/build-native-kext.py" "$name" "$build_src" \
      --out "$WORK/platform/$name" -I "$src_dir"
    xcrun libtool -static -o "$P/$name/lib$name.a" "$WORK/platform/$name"/*.o
  done
}

stage_kernel() {
  say "kernel (K27_VARIANT=native)"
  if [ "$DRY_RUN" = 1 ]; then
    echo "  [dry-run] would build pass-2 native kernel -> $OUT/kernel-k27-native.macho"
    return 0
  fi
  export_linux_toolchain_env
  K27_VARIANT=native JOBS="$JOBS" UNIXNU_TOOLCHAIN="$TOOLCHAIN" \
    bash "$M/build-k27-piano.sh" > "$WORK/kernel.log" 2>&1 \
    || { grep -nE 'error:|fatal error:|Undefined|ld:|Error [0-9]' "$WORK/kernel.log" | head -40 >&2 || true; tail -40 "$WORK/kernel.log" >&2 || true; return 1; }

  local k=$X/build/xnu/k27-native-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped
  if [ ! -f "$k" ]; then
    local cand
    for cand in "$k"*; do
      if [ -f "$cand" ]; then k=$cand; break; fi
    done
  fi
  [ -f "$k" ] || { echo "Error: no unstripped kernel in ${k%/*}" >&2; return 1; }
  mkdir -p "$OUT" "$M/out/k27"
  cp "$k" "$OUT/kernel-k27-native.macho"
  cp "$k" "$M/out/k27/kernel-k27-$TOP-native.macho"
  ( cd "$OUT" && piano_sha256_lines kernel-k27-native.macho > kernel-k27-native.macho.sha256 && cat kernel-k27-native.macho.sha256 )
  echo "PIANO_K27_TREE=$M"
}

stage_verify() {
  say "verify pinned Apple OSS commits upstream"
  if [ "$DRY_RUN" = 1 ]; then
    echo "  [dry-run] would verify XNU/libdispatch/libplatform/AvailabilityVersions commits upstream"
    return 0
  fi
  local t rc=0 pair url commit
  for pair in \
    "$XNU_URL $XNU_COMMIT" \
    "$DISPATCH_URL $DISPATCH_COMMIT" \
    "$PLATFORM_URL $PLATFORM_COMMIT" \
    "$AVAIL_URL $AVAIL_COMMIT"; do
    IFS=' ' read -r url commit <<< "$pair"
    t=$(mktemp -d)
    if git -C "$t" init -q && git -C "$t" fetch -q --depth 1 --filter=blob:none "$url" "$commit"; then
      echo "  ok   $url @ ${commit:0:10}"
    else
      echo "  FAIL $url @ ${commit:0:10}"
      rc=1
    fi
    rm -rf "$t"
  done
  return $rc
}

if [ "$CHECK_ONLY" = 1 ]; then
  stage_toolchain
  exit 0
fi

if [ "${#STAGES[@]}" -eq 0 ]; then
  STAGES=(toolchain tree xnu ldc fakeroot headers platform kernel)
fi
for s in "${STAGES[@]}"; do
  "stage_$s"
done
