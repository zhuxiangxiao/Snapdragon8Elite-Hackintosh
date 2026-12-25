#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Portable shell helpers for Linux and macOS build scripts.
# Source this file from scripts under tooling/ or metal-v2/:
#   . "$REPO_ROOT/tooling/lib/portable.sh"

# Print lowercase 64-char SHA-256 hex digest of a file (works with sha256sum, shasum, or python3).
piano_sha256_file() {
  local target=$1
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum -- "$target" | awk '{print $1}'
  elif command -v shasum >/dev/null 2>&1 && shasum -a 256 </dev/null >/dev/null 2>&1; then
    shasum -a 256 -- "$target" | awk '{print $1}'
  else
    python3 -c 'import hashlib, sys; h = hashlib.sha256(); f = open(sys.argv[1], "rb"); [h.update(c) for c in iter(lambda: f.read(1 << 20), b"")]; print(h.hexdigest())' "$target"
  fi
}

# Print "DIGEST  FILENAME" lines (compatible with sha256sum / shasum -a 256).
piano_sha256_lines() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$@"
  elif command -v shasum >/dev/null 2>&1 && shasum -a 256 </dev/null >/dev/null 2>&1; then
    shasum -a 256 "$@"
  else
    python3 - "$@" <<'PY'
import hashlib, sys
for p in sys.argv[1:]:
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    print(f"{h.hexdigest()}  {p}")
PY
  fi
}

# Print lowercase 64-char SHA-256 hex digest of stdin.
piano_sha256_stdin() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum | awk '{print $1}'
  elif command -v shasum >/dev/null 2>&1 && shasum -a 256 </dev/null >/dev/null 2>&1; then
    shasum -a 256 | awk '{print $1}'
  else
    python3 -c 'import hashlib, sys; print(hashlib.sha256(sys.stdin.buffer.read()).hexdigest())'
  fi
}

# Resolve an LLVM bin directory carrying clang/clang++ across Debian, Ubuntu,
# UNIXNU_TOOLCHAIN, and macOS Homebrew layouts.
piano_find_llvm_bin() {
  local cand=""
  if [ -n "${LLVM_BIN:-}" ] && [ -x "$LLVM_BIN/clang" ]; then
    printf '%s\n' "$LLVM_BIN"
    return 0
  fi
  for cand in \
    "${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}/llvm/bin" \
    /usr/lib/llvm-24/bin /usr/lib/llvm-23/bin /usr/lib/llvm-22/bin \
    /usr/lib/llvm-21/bin /usr/lib/llvm-20/bin /usr/lib/llvm-19/bin /usr/lib/llvm-18/bin; do
    if [ -x "$cand/clang" ]; then
      printf '%s\n' "$cand"
      return 0
    fi
  done
  if [ "$(uname -s)" = Darwin ]; then
    for cand in /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin; do
      if [ -x "$cand/clang" ]; then
        printf '%s\n' "$cand"
        return 0
      fi
    done
  fi
  if command -v clang >/dev/null 2>&1; then
    dirname "$(command -v clang)"
    return 0
  fi
  return 1
}

# Resolve ld64.lld across Debian/Ubuntu versioned names, LLVM_BIN, and macOS.
piano_find_darwin_lld() {
  local c=""
  if [ -n "${DARWIN_LLD:-}" ]; then
    if command -v "$DARWIN_LLD" >/dev/null 2>&1; then
      command -v "$DARWIN_LLD"
      return 0
    fi
    if [ -x "$DARWIN_LLD" ]; then
      printf '%s\n' "$DARWIN_LLD"
      return 0
    fi
  fi
  if [ -n "${LLVM_BIN:-}" ] && [ -x "$LLVM_BIN/ld64.lld" ]; then
    printf '%s\n' "$LLVM_BIN/ld64.lld"
    return 0
  fi
  for c in ld64.lld-24 ld64.lld-23 ld64.lld-22 ld64.lld-21 ld64.lld-20 ld64.lld-19 ld64.lld-18 ld64.lld; do
    if command -v "$c" >/dev/null 2>&1; then
      command -v "$c"
      return 0
    fi
  done
  for c in /usr/lib/llvm-24/bin/ld64.lld /usr/lib/llvm-23/bin/ld64.lld /usr/lib/llvm-22/bin/ld64.lld \
           /usr/lib/llvm-21/bin/ld64.lld /usr/lib/llvm-20/bin/ld64.lld /usr/lib/llvm-19/bin/ld64.lld \
           /usr/lib/llvm-18/bin/ld64.lld; do
    if [ -x "$c" ]; then
      printf '%s\n' "$c"
      return 0
    fi
  done
  if [ "$(uname -s)" = Darwin ]; then
    for c in /opt/homebrew/opt/lld/bin/ld64.lld /usr/local/opt/lld/bin/ld64.lld \
             /opt/homebrew/opt/llvm/bin/ld64.lld /usr/local/opt/llvm/bin/ld64.lld; do
      if [ -x "$c" ]; then
        printf '%s\n' "$c"
        return 0
      fi
    done
  fi
  return 1
}

# Resolve llvm-nm (Mach-O aware) without falling back to GNU binutils nm on Linux.
piano_find_llvm_nm() {
  local c=""
  if [ -n "${LLVM_NM:-}" ]; then
    if command -v "$LLVM_NM" >/dev/null 2>&1; then
      command -v "$LLVM_NM"
      return 0
    fi
    if [ -x "$LLVM_NM" ]; then
      printf '%s\n' "$LLVM_NM"
      return 0
    fi
  fi
  if [ -n "${LLVM_BIN:-}" ] && [ -x "$LLVM_BIN/llvm-nm" ]; then
    printf '%s\n' "$LLVM_BIN/llvm-nm"
    return 0
  fi
  for c in llvm-nm llvm-nm-24 llvm-nm-23 llvm-nm-22 llvm-nm-21 llvm-nm-20 llvm-nm-19 llvm-nm-18; do
    if command -v "$c" >/dev/null 2>&1; then
      command -v "$c"
      return 0
    fi
  done
  for c in \
    "${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}/llvm/bin/llvm-nm" \
    /usr/lib/llvm-24/bin/llvm-nm /usr/lib/llvm-23/bin/llvm-nm /usr/lib/llvm-22/bin/llvm-nm \
    /usr/lib/llvm-21/bin/llvm-nm /usr/lib/llvm-20/bin/llvm-nm /usr/lib/llvm-19/bin/llvm-nm \
    /usr/lib/llvm-18/bin/llvm-nm; do
    if [ -x "$c" ]; then
      printf '%s\n' "$c"
      return 0
    fi
  done
  if [ "$(uname -s)" = Darwin ]; then
    for c in /opt/homebrew/opt/llvm/bin/llvm-nm /usr/local/opt/llvm/bin/llvm-nm; do
      if [ -x "$c" ]; then
        printf '%s\n' "$c"
        return 0
      fi
    done
    if command -v xcrun >/dev/null 2>&1; then
      xcrun -f nm 2>/dev/null && return 0
    fi
  fi
  return 1
}

# Resolve a MacOSX SDK directory across env overrides, standard Linux locations, and Darwin xcrun.
piano_find_macos_sdk() {
  local cand=""
  for cand in \
    "${MACOS_SDK:-}" \
    "${SDK:-}" \
    "${PIANO_MACOS_SDK:-}" \
    "${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}/sdks/MacOSX26.1.sdk" \
    "${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}/sdks/MacOSX.sdk" \
    /opt/macos-sdk \
    "$HOME/.local/share/macos-sdk" \
    /usr/local/macos-sdk; do
    if [ -n "$cand" ] && [ -d "$cand/System/Library/Frameworks" ]; then
      printf '%s\n' "$cand"
      return 0
    fi
  done
  if [ "$(uname -s)" = Darwin ] && command -v xcrun >/dev/null 2>&1; then
    cand=$(xcrun --sdk macosx --show-sdk-path 2>/dev/null || true)
    if [ -n "$cand" ] && [ -d "$cand/System/Library/Frameworks" ]; then
      printf '%s\n' "$cand"
      return 0
    fi
  fi
  return 1
}

# Build a Darwin/Mach-O static archive (.a) portably across macOS (xcrun libtool)
# and Linux ($UNIXNU_TOOLCHAIN cctools libtool, llvm-libtool-darwin, or llvm-ar --format=darwin).
# Never invokes GNU autotools libtool or ELF binutils ar.
piano_archive_macho_static() {
  local out_archive=$1
  shift
  local cand=""
  if [ "$(uname -s)" = Darwin ] && command -v xcrun >/dev/null 2>&1; then
    cand=$(xcrun -f libtool 2>/dev/null || true)
    if [ -n "$cand" ] && [ -x "$cand" ]; then
      "$cand" -static -o "$out_archive" "$@"
      return $?
    fi
  fi
  for cand in \
    "${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}/CommandLineTools/usr/bin/libtool" \
    "${LLVM_BIN:-}/llvm-libtool-darwin" \
    "${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}/llvm/bin/llvm-libtool-darwin" \
    /usr/lib/llvm-24/bin/llvm-libtool-darwin /usr/lib/llvm-23/bin/llvm-libtool-darwin \
    /usr/lib/llvm-22/bin/llvm-libtool-darwin /usr/lib/llvm-21/bin/llvm-libtool-darwin \
    /usr/lib/llvm-20/bin/llvm-libtool-darwin /usr/lib/llvm-19/bin/llvm-libtool-darwin \
    /usr/lib/llvm-18/bin/llvm-libtool-darwin; do
    if [ -n "$cand" ] && [ -x "$cand" ]; then
      "$cand" -static -o "$out_archive" "$@"
      return $?
    fi
  done
  for cand in llvm-libtool-darwin llvm-libtool-darwin-24 llvm-libtool-darwin-23 \
              llvm-libtool-darwin-22 llvm-libtool-darwin-21 llvm-libtool-darwin-20 \
              llvm-libtool-darwin-19 llvm-libtool-darwin-18; do
    if command -v "$cand" >/dev/null 2>&1; then
      "$cand" -static -o "$out_archive" "$@"
      return $?
    fi
  done
  for cand in \
    "${LLVM_BIN:-}/llvm-ar" \
    "${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}/llvm/bin/llvm-ar" \
    /usr/lib/llvm-24/bin/llvm-ar /usr/lib/llvm-23/bin/llvm-ar \
    /usr/lib/llvm-22/bin/llvm-ar /usr/lib/llvm-21/bin/llvm-ar \
    /usr/lib/llvm-20/bin/llvm-ar /usr/lib/llvm-19/bin/llvm-ar \
    /usr/lib/llvm-18/bin/llvm-ar; do
    if [ -n "$cand" ] && [ -x "$cand" ]; then
      rm -f "$out_archive"
      "$cand" --format=darwin rcs "$out_archive" "$@"
      return $?
    fi
  done
  for cand in llvm-ar llvm-ar-24 llvm-ar-23 llvm-ar-22 llvm-ar-21 llvm-ar-20 llvm-ar-19 llvm-ar-18; do
    if command -v "$cand" >/dev/null 2>&1; then
      rm -f "$out_archive"
      "$cand" --format=darwin rcs "$out_archive" "$@"
      return $?
    fi
  done
  if command -v libtool >/dev/null 2>&1 && libtool -V 2>&1 | grep -qiE 'cctools|apple'; then
    libtool -static -o "$out_archive" "$@"
    return $?
  fi
  echo "Error: no Mach-O static archiver found (install llvm for llvm-libtool-darwin/llvm-ar, or cctools libtool in UNIXNU_TOOLCHAIN)" >&2
  return 1
}
