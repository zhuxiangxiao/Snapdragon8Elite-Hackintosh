#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Cross-compile & 4K-sign arm64e NativeAdrenoMetalV2.bundle (Option F1 Stage A, Adreno 830 / 0x44050001)
# on a Debian Linux build host using darwin-a830-cc / darwin-a830-cxx / ld64.lld-24 / sign_macho_4k.py.
set -euo pipefail

STAGE_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$STAGE_ROOT/.." && pwd)"
# shellcheck source=tooling/lib/portable.sh
. "$REPO_ROOT/tooling/lib/portable.sh"
SRC="$STAGE_ROOT/unixnu-nativemetal"
STAGE4="$STAGE_ROOT/stage4-tools"
F1TOOLS="$STAGE_ROOT/f1-tools"

MESA_SRC="${MESA_SRC:-$STAGE_ROOT/mesa}"
MESA_BLD="${MESA_BLD:-$STAGE_ROOT/build-mesa-arm64e}"
MESA_CROSS_TMPL="${MESA_CROSS_TMPL:-$STAGE_ROOT/meson-cross-darwin-arm64e.ini.in}"
MESA_CROSS_ACTIVE="$STAGE_ROOT/build-mesa-cross.ini"

RUST_TARGET_DIR="${RUST_TARGET_DIR:-$STAGE_ROOT/build-rust-target}"
BUILD_OUT="$STAGE_ROOT/build-bundle"
OBJ="$BUILD_OUT/obj"
BUNDLE="$BUILD_OUT/NativeAdrenoMetalV2.bundle"
BUNDLE_ID="${BUNDLE_ID:-org.unixnu.NativeAdrenoMetalV2}"

CC="${CC:-$STAGE_ROOT/bin/darwin-a830-cc}"
CXX="${CXX:-$STAGE_ROOT/bin/darwin-a830-cxx}"
SIGN="${SIGN:-$REPO_ROOT/tooling/k27/sign_macho_4k.py}"
SDK="${SDK:-$(piano_find_macos_sdk || true)}"
SDK="${SDK:-${MACOS_SDK:-${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}/sdks/MacOSX26.1.sdk}}"
export MACOS_SDK="$SDK"
export DARWIN_LD_WRAPPER="$STAGE_ROOT/bin/darwin-a830-ld"

JOBS="${JOBS:-2}"
if ! [[ "$JOBS" =~ ^[0-9]+$ ]] || [ "$JOBS" -lt 1 ]; then
  echo "[ERR] Invalid JOBS='$JOBS' (expected positive integer)" >&2
  exit 2
fi
if [ "${ALLOW_HIGH_JOBS:-0}" != "1" ] && [ "$JOBS" -gt 2 ]; then
  echo "[WARN] Clamping JOBS=$JOBS to 2 (Debian host concurrency rule; set ALLOW_HIGH_JOBS=1 to override)" >&2
  JOBS=2
fi

find_llvm_tool() {
  local env_val="$1"
  local base="$2"
  if [ -n "$env_val" ]; then
    if [ -x "$env_val" ] || command -v "$env_val" >/dev/null 2>&1; then
      command -v "$env_val" 2>/dev/null || printf '%s\n' "$env_val"
      return 0
    fi
  fi
  local cand=""
  if [ -n "${LLVM_BIN:-}" ] && [ -x "$LLVM_BIN/$base" ]; then
    printf '%s\n' "$LLVM_BIN/$base"
    return 0
  fi
  for suffix in "" "-24" "-23" "-22" "-21" "-20" "-19" "-18"; do
    cand="${base}${suffix}"
    if command -v "$cand" >/dev/null 2>&1; then
      command -v "$cand"
      return 0
    fi
    if [ -x "/usr/bin/$cand" ]; then
      printf '%s\n' "/usr/bin/$cand"
      return 0
    fi
  done
  if [ "$(uname -s)" = Darwin ]; then
    for cand in "/opt/homebrew/opt/llvm/bin/$base" "/usr/local/opt/llvm/bin/$base"; do
      if [ -x "$cand" ]; then
        printf '%s\n' "$cand"
        return 0
      fi
    done
  fi
  return 1
}

LLVM_OBJCOPY="$(find_llvm_tool "${LLVM_OBJCOPY:-${OBJCOPY:-}}" llvm-objcopy || true)"
LLVM_STRIP="$(find_llvm_tool "${LLVM_STRIP:-}" llvm-strip || true)"
LLVM_AR="$(find_llvm_tool "${LLVM_AR:-}" llvm-ar || true)"
LLVM_NM="$(find_llvm_tool "${LLVM_NM:-}" llvm-nm || true)"

# Never read/write/modify any external turnip-a830* build directory.
case "$MESA_BLD" in
  */out/turnip-a830*)
    echo "[ERR] Refusing isolated F1 build into protected path MESA_BLD=$MESA_BLD" >&2
    exit 2
    ;;
esac

echo "==> [Preflight] Checking Debian arm64e cross-build & Rust nightly prerequisites..."
missing_apt=()
missing_rust=()
missing_fatal=()

[ -x "$CC" ] || missing_fatal+=("Missing Darwin C compiler: CC=$CC")
[ -x "$CXX" ] || missing_fatal+=("Missing Darwin C++ compiler: CXX=$CXX")
[ -f "$SIGN" ] || missing_fatal+=("Missing 4 KiB AMFI signer: SIGN=$SIGN")
[ -d "$SDK/System/Library/Frameworks" ] || missing_fatal+=("Missing macOS SDK: SDK=$SDK")
[ -f "$STAGE4/rust-pac-rewrite.py" ] || missing_fatal+=("Missing $STAGE4/rust-pac-rewrite.py")
[ -f "$STAGE4/prepare-air-sources.py" ] || missing_fatal+=("Missing $STAGE4/prepare-air-sources.py")
[ -f "$STAGE4/X1EAirDigest.hpp" ] || missing_fatal+=("Missing $STAGE4/X1EAirDigest.hpp")
[ -f "$F1TOOLS/f1_pac_rewrite.py" ] || missing_fatal+=("Missing $F1TOOLS/f1_pac_rewrite.py")
[ -f "$MESA_CROSS_TMPL" ] || missing_fatal+=("Missing Meson cross template $MESA_CROSS_TMPL")

[ -n "$LLVM_OBJCOPY" ] || missing_apt+=("llvm (for llvm-objcopy)")
[ -n "$LLVM_STRIP" ] || missing_apt+=("llvm (for llvm-strip)")
[ -n "$LLVM_AR" ] || missing_apt+=("llvm (for llvm-ar)")
[ -n "$LLVM_NM" ] || missing_apt+=("llvm (for llvm-nm)")
command -v meson >/dev/null 2>&1 || missing_apt+=("meson")
command -v git >/dev/null || missing_apt+=("git")
if command -v meson >/dev/null 2>&1 && ! python3 - "$(meson --version)" <<'MESON_VERSION'
import re
import sys
version = re.match(r'(\d+)\.(\d+)', sys.argv[1])
raise SystemExit(0 if version and tuple(map(int, version.groups())) >= (1, 4) else 1)
MESON_VERSION
then
  missing_fatal+=("Mesa requires Meson >= 1.4.0")
fi
command -v ninja >/dev/null 2>&1 || missing_apt+=("ninja-build")
command -v bison >/dev/null 2>&1 || missing_apt+=("bison")
command -v flex >/dev/null 2>&1 || missing_apt+=("flex")

if ! command -v python3 >/dev/null 2>&1; then
  missing_apt+=("python3")
else
  if ! python3 -c 'import sys; sys.exit(0 if sys.version_info >= (3, 10) else 1)'; then
    missing_fatal+=("python3 >= 3.10 required for Mesa 26.x meson.build")
  fi
  python3 -c 'import mako' >/dev/null 2>&1 || missing_apt+=("python3-mako")
  python3 -c 'import yaml' >/dev/null 2>&1 || missing_apt+=("python3-yaml")
fi

if ! command -v rustup >/dev/null 2>&1; then
  missing_rust+=("curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y --default-toolchain nightly")
else
  if ! command -v cargo >/dev/null 2>&1 || ! cargo +nightly --version >/dev/null 2>&1; then
    missing_rust+=("rustup toolchain install nightly")
  fi
  if ! rustup component list --toolchain nightly --installed 2>/dev/null | grep -Eq '^rust-src([[:space:]]|$)'; then
    missing_rust+=("rustup component add rust-src --toolchain nightly")
  fi
fi

if [ "${#missing_fatal[@]}" -gt 0 ] || [ "${#missing_apt[@]}" -gt 0 ] || [ "${#missing_rust[@]}" -gt 0 ]; then
  echo "[FAIL] Debian Option F1 Stage A preflight failed before any build started." >&2
  for msg in "${missing_fatal[@]:-}"; do
    [ -n "$msg" ] && echo "  - $msg" >&2
  done
  if [ "${#missing_apt[@]}" -gt 0 ]; then
    echo "  Missing Debian packages (${missing_apt[*]}):" >&2
    echo "    sudo apt-get update && sudo apt-get install -y meson ninja-build bison flex python3-mako python3-yaml llvm lld" >&2
  fi
  if [ "${#missing_rust[@]}" -gt 0 ]; then
    echo "  Missing Rust nightly / rust-src toolchain components:" >&2
    for cmd in "${missing_rust[@]}"; do
      echo "    $cmd" >&2
    done
  fi
  exit 1
fi

echo "  CC=$CC"
echo "  CXX=$CXX"
echo "  SIGN=$SIGN"
echo "  SDK=$SDK"
echo "  JOBS=$JOBS"
echo "  LLVM_OBJCOPY=$LLVM_OBJCOPY | LLVM_STRIP=$LLVM_STRIP | LLVM_AR=$LLVM_AR | LLVM_NM=$LLVM_NM"

MESA_ARCHIVES=(
  "$MESA_BLD/src/freedreno/ir3/libfreedreno_ir3.a"
  "$MESA_BLD/src/freedreno/isa/libir3encode.a"
  "$MESA_BLD/src/freedreno/isa/libir3decode.a"
  "$MESA_BLD/src/compiler/isaspec/libisaspec.a"
  "$MESA_BLD/src/freedreno/common/libfreedreno_common.a"
  "$MESA_BLD/src/compiler/nir/libnir.a"
  "$MESA_BLD/src/compiler/libcompiler.a"
  "$MESA_BLD/src/util/libmesa_util.a"
  "$MESA_BLD/src/c11/impl/libmesa_util_c11.a"
  "$MESA_BLD/src/util/libmesa_util_simd.a"
  "$MESA_BLD/src/util/blake3/libblake3.a"
)

MESA_TARGETS=(
  src/freedreno/ir3/libfreedreno_ir3.a
  src/freedreno/isa/libir3encode.a
  src/freedreno/isa/libir3decode.a
  src/compiler/isaspec/libisaspec.a
  src/freedreno/common/libfreedreno_common.a
  src/compiler/nir/libnir.a
  src/compiler/libcompiler.a
  src/util/libmesa_util.a
  src/c11/impl/libmesa_util_c11.a
  src/util/libmesa_util_simd.a
  src/util/blake3/libblake3.a
)

if [ "${SKIP_MESA:-0}" != "1" ]; then
  MESA_PIN=85fda3b36405bcaea8bffc64aa4f2651dc90770d
  MESA_PATCH="$STAGE_ROOT/patches/mesa/0001-mesa-85fda3b-darwin-a830-gen8.patch"
  if [ ! -f "$MESA_SRC/src/meson.build" ] && [ "${AUTO_FETCH_MESA:-0}" = "1" ]; then
    echo "==> [0/7] Auto-fetching pinned Mesa $MESA_PIN into $MESA_SRC..."
    local_mesa_tmp="${MESA_SRC}.tmp.$$"
    rm -rf "$local_mesa_tmp"
    mkdir -p "$local_mesa_tmp"
    # Prefer the GitLab single-commit archive (one tarball, no clone negotiation); fall back to
    # the git shallow fetch when the archive is unavailable. Both write the .mesa-pin marker the
    # pin check below accepts when the tree has no git HEAD (the archive route).
    if curl -fSL -o "$local_mesa_tmp/mesa.tar.gz" \
         "https://gitlab.freedesktop.org/mesa/mesa/-/archive/$MESA_PIN/mesa-$MESA_PIN.tar.gz" &&
       tar -xzf "$local_mesa_tmp/mesa.tar.gz" -C "$local_mesa_tmp" &&
       [ -d "$local_mesa_tmp/mesa-$MESA_PIN" ]; then
      mv "$local_mesa_tmp/mesa-$MESA_PIN" "$local_mesa_tmp/tree"
      rm -f "$local_mesa_tmp/mesa.tar.gz"
      ( cd "$local_mesa_tmp/tree" && patch -p1 -i "$MESA_PATCH" )
    else
      rm -rf "$local_mesa_tmp"
      mkdir -p "$local_mesa_tmp/tree"
      git init -q "$local_mesa_tmp/tree"
      git -C "$local_mesa_tmp/tree" remote add origin https://gitlab.freedesktop.org/mesa/mesa.git
      git -C "$local_mesa_tmp/tree" fetch -q --depth 1 origin "$MESA_PIN" || git -C "$local_mesa_tmp/tree" fetch -q origin
      git -C "$local_mesa_tmp/tree" checkout -q --detach "$MESA_PIN"
      git -C "$local_mesa_tmp/tree" apply "$MESA_PATCH"
    fi
    printf '%s\n' "$MESA_PIN" > "$local_mesa_tmp/tree/.mesa-pin"
    rm -rf "$MESA_SRC"
    mv "$local_mesa_tmp/tree" "$MESA_SRC"
    rm -rf "$local_mesa_tmp"
  fi
  if [ ! -f "$MESA_SRC/src/meson.build" ]; then
    echo "[ERR] Missing patched Mesa source tree at MESA_SRC=$MESA_SRC (see metal-v2/MESA-PIN.md, or set AUTO_FETCH_MESA=1)." >&2
    exit 2
  fi
  mesa_pin_ok=false
  if [ "$(git -C "$MESA_SRC" rev-parse HEAD 2>/dev/null || true)" = "$MESA_PIN" ]; then
    mesa_pin_ok=true
  elif [ "$(cat "$MESA_SRC/.mesa-pin" 2>/dev/null || true)" = "$MESA_PIN" ]; then
    mesa_pin_ok=true
  fi
  if [ "$mesa_pin_ok" != true ] ||
     ! { git -C "$MESA_SRC" apply --reverse --check "$MESA_PATCH" 2>/dev/null ||
         patch -p1 --dry-run -R -d "$MESA_SRC" -i "$MESA_PATCH" >/dev/null 2>&1; }; then
    echo "[ERR] Expected the exact pinned checkout plus the F1 Mesa patch. See metal-v2/MESA-PIN.md." >&2
    exit 2
  fi

  echo "==> [0/7] Configuring & building isolated Darwin arm64e Mesa archives in $MESA_BLD (JOBS=$JOBS)..."
  python3 - "$MESA_CROSS_TMPL" "$MESA_CROSS_ACTIVE" "$CC" "$CXX" "$LLVM_AR" "$LLVM_STRIP" "$SDK" <<'PYEOF'
import sys
tmpl_p, out_p, cc, cxx, ar, strip, sdk = sys.argv[1:8]
txt = open(tmpl_p, "r", encoding="utf-8").read()
for k, v in (("@CC@", cc), ("@CXX@", cxx), ("@OBJC@", cc), ("@OBJCPP@", cxx), ("@AR@", ar), ("@STRIP@", strip), ("@SDK@", sdk)):
    txt = txt.replace(k, v)
with open(out_p, "w", encoding="utf-8") as f:
    f.write(txt)
PYEOF

  if [ "${MESA_CLEAN:-0}" = "1" ] && [ -d "$MESA_BLD" ]; then
    rm -rf "$MESA_BLD"
  fi
  RESOLVED_LLD="$(piano_find_darwin_lld || printf '%s' "${DARWIN_LLD:-auto}")"
  MESA_INPUT_ID=$( {
    printf '%s\n' "$MESA_PIN" "$SDK" "$CC" "$CXX" "$RESOLVED_LLD"
    piano_sha256_lines "$MESA_PATCH" "$MESA_CROSS_ACTIVE" "${BASH_SOURCE[0]}"
  } | piano_sha256_stdin)
  if [ -f "$MESA_BLD/build.ninja" ] &&
     [ "$(cat "$MESA_BLD/.f1-inputs" 2>/dev/null || true)" != "$MESA_INPUT_ID" ]; then
    echo "[ERR] Mesa inputs changed. Select a new MESA_BLD or set MESA_CLEAN=1." >&2
    exit 2
  fi
  if [ ! -f "$MESA_BLD/build.ninja" ]; then
    meson setup "$MESA_BLD" "$MESA_SRC" \
      --cross-file "$MESA_CROSS_ACTIVE" \
      --buildtype=release \
      --default-library=static \
      -Dplatforms= \
      -Dgallium-drivers= \
      -Dvulkan-drivers= \
      -Dtools=freedreno \
      -Dfreedreno-kmds= \
      -Dglx=disabled \
      -Degl=disabled \
      -Dgles1=disabled \
      -Dgles2=disabled \
      -Dopengl=false \
      -Dllvm=disabled \
      -Dexpat=disabled \
      -Dxmlconfig=disabled \
      -Dshader-cache=disabled \
      -Dzstd=disabled \
      -Dzlib=disabled \
      -Dlibunwind=disabled \
      -Dvalgrind=disabled \
      -Dbuild-tests=false \
      --wrap-mode=nodownload
    printf '%s\n' "$MESA_INPUT_ID" > "$MESA_BLD/.f1-inputs"
  fi
  ninja -C "$MESA_BLD" -j "$JOBS" "${MESA_TARGETS[@]}"
else
  if [ ! -s "$MESA_BLD/.f1-inputs" ]; then
    echo "[ERR] SKIP_MESA=1 requires a Mesa directory produced by this builder." >&2
    exit 2
  fi
  echo "==> [0/7] Reusing previously configured Mesa archives in $MESA_BLD (SKIP_MESA=1)..."
fi

for a in "${MESA_ARCHIVES[@]}"; do
  if [ ! -f "$a" ]; then
    echo "[ERR] Missing required Mesa Darwin archive: $a" >&2
    exit 2
  fi
  if ! "$LLVM_AR" t "$a" | grep -E '\.o$' >/dev/null; then
    echo "[ERR] Empty or invalid Mesa archive: $a" >&2
    exit 2
  fi
done

if [ "${SKIP_RUST:-0}" != "1" ]; then
  echo "==> [1/7] Building Rust arm64e-apple-darwin libnative_metal_v2_ffi.a (JOBS=$JOBS)..."
  CARGO_TARGET_DIR="$RUST_TARGET_DIR" \
  CARGO_BUILD_JOBS="$JOBS" \
  CARGO_TARGET_ARM64E_APPLE_DARWIN_LINKER="$CC" \
  CARGO_TARGET_ARM64E_APPLE_DARWIN_AR="$LLVM_AR" \
  CC_arm64e_apple_darwin="$CC" \
  CXX_arm64e_apple_darwin="$CXX" \
  AR_arm64e_apple_darwin="$LLVM_AR" \
  CFLAGS_arm64e_apple_darwin="-target arm64e-apple-macos14.0 -isysroot $SDK -O2 -fPIC" \
  CXXFLAGS_arm64e_apple_darwin="-target arm64e-apple-macos14.0 -isysroot $SDK -O2 -fPIC" \
  SDKROOT="$SDK" \
  NMV2_A830_VENDOR_DIR="$SRC/cpp/transport-a830-ffi/vendor_nmv2" \
  RUSTFLAGS="-C opt-level=${RUST_OPT_LEVEL:-3}" \
  cargo +nightly build \
    --manifest-path "$SRC/Cargo.toml" \
    -p native-metal-v2-ffi \
    --release --locked \
    --target arm64e-apple-darwin \
    -Z build-std=std,panic_unwind \
    -j "$JOBS"
fi

RUST_LIB="$RUST_TARGET_DIR/arm64e-apple-darwin/release/libnative_metal_v2_ffi.a"
if [ ! -f "$RUST_LIB" ]; then
  echo "[ERR] Missing Rust staticlib: $RUST_LIB" >&2
  exit 2
fi

rm -rf "$BUILD_OUT"
mkdir -p "$OBJ/air" "$OBJ/pm4" "$BUNDLE/Contents/MacOS" "$BUNDLE/Contents/Resources"

COMMON_FLAGS=(
  -target arm64e-apple-macos14.0
  -isysroot "$SDK"
  -O2 -g -fPIC -fstack-protector-strong
  -Wall -Wextra -Werror
)

pids=()
throttle_jobs() {
  while [ "${#pids[@]}" -ge "$JOBS" ]; do
    wait "${pids[0]}"
    pids=("${pids[@]:1}")
  done
}
drain_jobs() {
  local pid
  for pid in "${pids[@]:-}"; do
    [ -n "$pid" ] && wait "$pid"
  done
  pids=()
}

echo "==> [2/7] Preparing & compiling air-to-nir + Gen8 errata helper (JOBS=$JOBS)..."
python3 "$STAGE4/prepare-air-sources.py" "$SRC/cpp/air-to-nir/src" "$OBJ/air"
cp "$STAGE4/X1EAirDigest.hpp" "$OBJ/air/"

AIR_FLAGS=(
  "${COMMON_FLAGS[@]}"
  -std=c++20 -DNM_AIR_HAS_MESA=1 -DNDEBUG -DBUILDING_MESA -DMESA_SYSTEM_HAS_KMS_DRM=0
  -DHAVE_FUNC_ATTRIBUTE_PACKED=1
  -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0
  -DHAVE_PTHREAD=1 -DHAVE_TIMESPEC_GET=1 -DHAVE_STRUCT_TIMESPEC=1
  -I"$SRC/cpp/air-to-nir/include"
  -I"$SRC/cpp/air-to-nir/src"
  -I"$SRC/cpp/air-to-nir-gen8/include"
  -I"$SRC/cpp/stage_c/include"
  -isystem "$MESA_SRC/include"
  -isystem "$MESA_SRC/src"
  -isystem "$MESA_SRC/src/compiler"
  -isystem "$MESA_SRC/src/compiler/nir"
  -isystem "$MESA_SRC/src/freedreno"
  -isystem "$MESA_SRC/src/freedreno/common"
  -isystem "$MESA_SRC/src/freedreno/ir3"
  -isystem "$MESA_BLD/src"
  -isystem "$MESA_BLD/src/compiler"
  -isystem "$MESA_BLD/src/compiler/nir"
  -isystem "$MESA_BLD/src/freedreno"
  -isystem "$MESA_BLD/src/freedreno/common"
  -isystem "$MESA_BLD/src/freedreno/ir3"
  -isystem "$MESA_BLD/src/freedreno/isa"
  -isystem "$MESA_BLD/src/util"
)
for f in air_cache.cpp air_metadata.cpp air_to_nir.cpp air_to_nir_cabi.cpp bitcode_reader.cpp ir3_pipeline.cpp mtlb_parser.cpp; do
  unit="$SRC/cpp/air-to-nir/src/$f"
  if [[ -f "$OBJ/air/$f" ]]; then unit="$OBJ/air/$f"; fi
  throttle_jobs
  "$CXX" "${AIR_FLAGS[@]}" -c "$unit" -o "$OBJ/air_${f%.cpp}.o" &
  pids+=("$!")
done
throttle_jobs
"$CXX" "${COMMON_FLAGS[@]}" -std=c++20 -DNDEBUG \
  -I"$SRC/cpp/air-to-nir-gen8/include" \
  -c "$SRC/cpp/air-to-nir-gen8/src/air_to_nir_gen8_errata.cpp" \
  -o "$OBJ/air_gen8_errata.o" &
pids+=("$!")
drain_jobs

echo "==> [3/7] Compiling cpp/pm4-a830 (W2 nmv2_pm4_encoder.c seam) & transport-a830-ffi..."
python3 - "$SRC/cpp/pm4-a830" <<'PYEOF'
import os, re, sys
root = sys.argv[1]
pat = re.compile(r'^\s*#\s*include\s*[<"][^>"]*a[67]xx[^>"]*[>"]', re.MULTILINE)
for dp, _, fns in os.walk(root):
    for fn in fns:
        if fn.endswith((".c", ".cc", ".cpp", ".h", ".hpp", ".mm")):
            p = os.path.join(dp, fn)
            with open(p, "r", encoding="utf-8") as f:
                if pat.search(f.read()):
                    raise SystemExit(f"Banned a6xx/a7xx include in {p}")
PYEOF

PM4_C_FLAGS=(
  "${COMMON_FLAGS[@]}"
  -std=c11 -DNDEBUG
  -I"$SRC/cpp/pm4-a830/vendor_nmv2/include"
  -I"$SRC/cpp/stage_c/include"
)
PM4_CXX_FLAGS=(
  "${COMMON_FLAGS[@]}"
  -std=c++20 -DNDEBUG
  -I"$SRC/schema/include"
  -I"$SRC/cpp/pm4-a830/include"
  -I"$SRC/cpp/pm4-a830/include/pm4_a830_compat"
  -I"$SRC/cpp/pm4-a830/vendor_nmv2/include"
  -I"$SRC/cpp/stage_c/include"
)
TRANS_C_FLAGS=(
  "${COMMON_FLAGS[@]}"
  -std=c11 -DNDEBUG
  -I"$SRC/cpp/transport-a830-ffi/include"
  -I"$SRC/cpp/transport-a830-ffi/vendor_nmv2/include"
)
STAGE_C_FLAGS=(
  "${COMMON_FLAGS[@]}"
  -std=c11 -DNDEBUG
  -I"$SRC/cpp/stage_c/include"
  -I"$SRC/cpp/pm4-a830/vendor_nmv2/include"
)

throttle_jobs
"$CC" "${PM4_C_FLAGS[@]}" -c "$SRC/cpp/pm4-a830/vendor_nmv2/src/nmv2_pm4_encoder.c" -o "$OBJ/nmv2_pm4_encoder.o" &
pids+=("$!")
throttle_jobs
"$CC" "${PM4_C_FLAGS[@]}" -c "$SRC/cpp/pm4-a830/vendor_nmv2/src/nmv2_owned_tex_pool.c" -o "$OBJ/nmv2_owned_tex_pool.o" &
pids+=("$!")
for f in descriptors_a830.cpp gmem_a830.cpp pm4_a830_cabi.cpp; do
  throttle_jobs
  "$CXX" "${PM4_CXX_FLAGS[@]}" -c "$SRC/cpp/pm4-a830/src/$f" -o "$OBJ/pm4_${f%.cpp}.o" &
  pids+=("$!")
done
throttle_jobs
"$CC" "${TRANS_C_FLAGS[@]}" -c "$SRC/cpp/transport-a830-ffi/vendor_nmv2/src/nmv2_transport_iokit.c" -o "$OBJ/nmv2_transport_iokit.o" &
pids+=("$!")
throttle_jobs
"$CC" "${TRANS_C_FLAGS[@]}" -c "$SRC/cpp/transport-a830-ffi/src/nmv2_transport_a830_ffi.c" -o "$OBJ/nmv2_transport_a830_ffi.o" &
pids+=("$!")
for f in nmv2_device_caps.c nmv2_ws_gate.c nmv2_air_cache.c nmv2_air_sampler.c nmv2_air_xr10.c; do
  throttle_jobs
  "$CC" "${STAGE_C_FLAGS[@]}" -c "$SRC/cpp/stage_c/src/$f" -o "$OBJ/stagec_${f%.c}.o" &
  pids+=("$!")
done
drain_jobs

echo "==> [4/7] Compiling RustPacBoundary.c & NativeAdrenoMetalV2.mm..."
throttle_jobs
"$CC" "${COMMON_FLAGS[@]}" -std=c11 -c "$SRC/objc/NativeAdrenoMetalV2/RustPacBoundary.c" -o "$OBJ/RustPacBoundary.o" &
pids+=("$!")
throttle_jobs
"$CXX" "${COMMON_FLAGS[@]}" -std=c++20 -fobjc-arc -fno-objc-msgsend-selector-stubs -Wno-deprecated-declarations -Wno-unguarded-availability-new \
  -I"$SRC/objc/NativeAdrenoMetalV2" \
  -I"$SRC/schema/include" \
  -I"$SRC/cpp/pm4-a830/include/pm4_a830_compat" \
  -I"$SRC/cpp/pm4-a830/include" \
  -I"$SRC/cpp/air-to-nir/include" \
  -I"$SRC/cpp/stage_c/include" \
  -c -x objective-c++ "$SRC/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm" -o "$OBJ/NativeAdrenoMetalV2.o" &
pids+=("$!")
drain_jobs

echo "==> [5/7] Applying PAC symbol renames to libnative_metal_v2_ffi.a..."
"$LLVM_OBJCOPY" \
  --redefine-sym=_pthread_create=_nmb_pac_pthread_create \
  --redefine-sym=__tlv_atexit=_nmb_pac_tlv_atexit \
  --redefine-sym=_atexit=_nmb_pac_atexit \
  --redefine-sym=___cxa_atexit=_nmb_pac_cxa_atexit \
  --redefine-sym=__dyld_register_func_for_add_image=_nmb_pac_dyld_register_func_for_add_image \
  --redefine-sym=__Unwind_Backtrace=_nmb_pac_Unwind_Backtrace \
  --redefine-sym=_dlsym=_nmb_pac_dlsym \
  "$RUST_LIB" \
  "$OBJ/libnative_metal_v2_ffi_pac.a"

echo "==> [6/7] Linking arm64e NativeAdrenoMetalV2.bundle + PAC trampoline rewrite..."
EXE="$BUNDLE/Contents/MacOS/NativeAdrenoMetalV2"
MAP="$BUILD_OUT/NativeAdrenoMetalV2.map"
PAC_RETAIN_FLAGS=(
  -Wl,-u,_nmb_pac_call_x0
  -Wl,-u,_nmb_pac_call_x1
  -Wl,-u,_nmb_pac_call_x2
  -Wl,-u,_nmb_pac_call_x3
  -Wl,-u,_nmb_pac_call_x4
  -Wl,-u,_nmb_pac_call_x5
  -Wl,-u,_nmb_pac_call_x6
  -Wl,-u,_nmb_pac_call_x7
  -Wl,-u,_nmb_pac_call_x8
  -Wl,-u,_nmb_pac_call_x9
  -Wl,-u,_nmb_pac_call_x10
  -Wl,-u,_nmb_pac_call_x11
  -Wl,-u,_nmb_pac_call_x12
  -Wl,-u,_nmb_pac_call_x13
  -Wl,-u,_nmb_pac_call_x14
  -Wl,-u,_nmb_pac_call_x15
  -Wl,-u,_nmb_pac_call_x16
  -Wl,-u,_nmb_pac_call_x17
  -Wl,-u,_nmb_pac_call_x18
  -Wl,-u,_nmb_pac_call_x19
  -Wl,-u,_nmb_pac_call_x20
  -Wl,-u,_nmb_pac_call_x21
  -Wl,-u,_nmb_pac_call_x22
  -Wl,-u,_nmb_pac_call_x23
  -Wl,-u,_nmb_pac_call_x24
  -Wl,-u,_nmb_pac_call_x25
  -Wl,-u,_nmb_pac_call_x26
  -Wl,-u,_nmb_pac_call_x27
  -Wl,-u,_nmb_pac_call_x28
  -Wl,-u,_nmb_pac_call_x29
)

"$CXX" "${COMMON_FLAGS[@]}" \
  -fobjc-arc -fno-objc-msgsend-selector-stubs \
  -bundle \
  --ld-path="$DARWIN_LD_WRAPPER" \
  -Wl,-fixup_chains \
  -Wl,-headerpad,0x400 \
  -Wl,-map,"$MAP" \
  -Wl,-dead_strip \
  -Wl,--icf=none \
  "${PAC_RETAIN_FLAGS[@]}" \
  "$OBJ"/NativeAdrenoMetalV2.o \
  "$OBJ"/RustPacBoundary.o \
  "$OBJ"/air_*.o \
  "$OBJ"/pm4_*.o \
  "$OBJ"/nmv2_pm4_encoder.o \
  "$OBJ"/nmv2_owned_tex_pool.o \
  "$OBJ"/nmv2_transport_iokit.o \
  "$OBJ"/nmv2_transport_a830_ffi.o \
  "$OBJ"/stagec_*.o \
  "$OBJ/libnative_metal_v2_ffi_pac.a" \
  "${MESA_ARCHIVES[@]}" \
  -lz -lobjc \
  -framework CoreFoundation -framework Foundation -framework Metal -framework IOSurface -framework IOKit \
  -F"$SDK/System/Library/PrivateFrameworks" -framework IOGPU \
  -o "$EXE"

python3 "$F1TOOLS/check_bundle_macho.py" "$EXE"

python3 "$F1TOOLS/f1_pac_rewrite.py" \
  --rewrite-script "$STAGE4/rust-pac-rewrite.py" \
  "$EXE" "$MAP" libnative_metal_v2_ffi_pac.a

cp "$EXE" "$BUILD_OUT/NativeAdrenoMetalV2.unstripped"
"$LLVM_NM" "$BUILD_OUT/NativeAdrenoMetalV2.unstripped" > "$BUILD_OUT/NativeAdrenoMetalV2.nm.txt"
for sym in \
  _nmb_pac_call_x0 \
  _nmb_pac_call_x29 \
  _nm_pm4_a740_emit_batch_inprocess \
  _nm_air_compiler_create \
  _nmv2_a830_ffi_open_iokit \
  '_OBJC_CLASS_$_NativeAdrenoMetalDevice' \
  '_OBJC_CLASS_$_NativeAdrenoMetalV2Device' \
  _nmv2_caps_get_limits \
  _nmv2_caps_get_features \
  _nmv2_caps_supports_family \
  _nmv2_caps_supports_feature_set \
  _nmv2_caps_astc_supported \
  _nmv2_ws_gate_ws_allowed \
  _nmv2_ws_gate_level1 \
  _nmv2_ws_gate_flag_exists \
  _nmv2_ws_gate_boot_arg_contains; do
  if ! grep -Fq " $sym" "$BUILD_OUT/NativeAdrenoMetalV2.nm.txt"; then
    echo "[ERR] Bundle missing expected symbol: $sym" >&2
    exit 4
  fi
done

"$LLVM_STRIP" -x "$EXE"

echo "==> [7/7] Generating Info.plist, 4 KiB AMFI signing, & staging f1-stageA-nmv2.tar.gz..."
cat > "$BUNDLE/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key><string>en</string>
  <key>CFBundleExecutable</key><string>NativeAdrenoMetalV2</string>
  <key>CFBundleIdentifier</key><string>${BUNDLE_ID}</string>
  <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
  <key>CFBundleName</key><string>NativeAdrenoMetalV2</string>
  <key>CFBundlePackageType</key><string>BNDL</string>
  <key>CFBundleShortVersionString</key><string>1.0</string>
  <key>CFBundleSupportedPlatforms</key>
  <array>
    <string>MacOSX</string>
  </array>
  <key>CFBundleVersion</key><string>1</string>
  <key>LSMinimumSystemVersion</key><string>14.0</string>
  <key>NSPrincipalClass</key><string>NativeAdrenoMetalV2Device</string>
</dict>
</plist>
PLIST
python3 -c 'import plistlib, sys; plistlib.load(open(sys.argv[1], "rb"))' "$BUNDLE/Contents/Info.plist"
printf 'stageA2-non-compositor-opt-in\n' > "$BUNDLE/Contents/Resources/NativeAdrenoMetalV2.publish"

BUNDLE_CDHASH="$(python3 "$SIGN" --cdhash --identifier "$BUNDLE_ID" --info-plist "$BUNDLE/Contents/Info.plist" "$EXE" | tail -n 1 | tr -d '[:space:]')"
python3 "$SIGN" --verify --info-plist "$BUNDLE/Contents/Info.plist" "$EXE"
if ! [[ "$BUNDLE_CDHASH" =~ ^[0-9a-fA-F]{40}$ ]]; then
  echo "[ERR] Invalid 40-char CDHash returned by sign_macho_4k.py: '$BUNDLE_CDHASH'" >&2
  exit 4
fi
printf '%s\n' "$BUNDLE_CDHASH" > "$BUILD_OUT/NativeAdrenoMetalV2.cdhash"

python3 "$F1TOOLS/check_bundle_macho.py" "$EXE"

TARBALL="$BUILD_OUT/f1-stageA-nmv2.tar.gz"
COPYFILE_DISABLE=1 tar -C "$BUILD_OUT" -czf "$TARBALL" NativeAdrenoMetalV2.bundle
if tar -tzf "$TARBALL" | grep -Ev '^NativeAdrenoMetalV2\.bundle(/|$)' >/dev/null; then
  echo "[ERR] Unexpected extra entries in $TARBALL" >&2
  exit 4
fi

{
  echo "BUNDLE_CDHASH=$BUNDLE_CDHASH"
  piano_sha256_lines "$EXE" "$BUNDLE/Contents/Info.plist" "$TARBALL"
} > "$BUILD_OUT/f1-stageA-nmv2.manifest.txt"

echo "[PASS] Option F1 Stage A Debian bundle built & 4 KiB signed:"
echo "  Bundle : $BUNDLE"
echo "  CDHash : $BUNDLE_CDHASH"
echo "  Tarball: $TARBALL"
