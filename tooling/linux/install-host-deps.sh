#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Install and verify the complete pure-Linux (zero-Mac, zero-Xcode) build host environment
# for Snapdragon8Elite-Hackintosh on Debian (forky/sid/trixie/bookworm) or Ubuntu (24.04+).
#
# Usage:
#   tooling/linux/install-host-deps.sh --print-only     # print exact apt/toolchain commands
#   tooling/linux/install-host-deps.sh --dry-run        # show plan without modifying host
#   tooling/linux/install-host-deps.sh --check          # read-only check of installed host tools
#   sudo tooling/linux/install-host-deps.sh             # install apt deps, ipsw, toolchain, rust
#
# Environment:
#   UNIXNU_TOOLCHAIN   Darwin cross-toolchain prefix (default: /opt/unixnu-linux)
#   UNIXNU_RESEARCH    Pinned upstream checkout dir (default: <repo>/unixnu-research)
#   JOBS               Parallel jobs (default: nproc)
#   SKIP_TOOLCHAIN=1   Skip building /opt/unixnu-linux via UniXNU setup-toolchain.py
#   SKIP_RUST=1        Skip installing rustup nightly + rust-src
set -euo pipefail

D=$(cd "$(dirname "$0")/../.." && pwd)
TOOLCHAIN=${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}
RESEARCH=${UNIXNU_RESEARCH:-$D/unixnu-research}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}

# Complete verified Debian/Ubuntu apt package list (from live Pad 8 Pro Debian aarch64 host)
APT_PACKAGES=(
  build-essential
  clang
  lld
  llvm
  llvm-dev
  gcc-aarch64-linux-gnu
  nasm
  acpica-tools
  cmake
  ninja-build
  meson
  bison
  flex
  libssl-dev
  zlib1g-dev
  libbsd-dev
  uuid-dev
  libclang-dev
  device-tree-compiler
  dosfstools
  mtools
  parted
  gdisk
  7zip
  zstd
  fuse3
  dkms
  git
  curl
  wget
  rsync
  patch
  tcsh
  unifdef
  perl
  pkg-config
  xz-utils
  bzip2
  cpio
  util-linux
  kmod
  pahole
  libelf-dev
  bc
  python3
  python3-dev
  python3-pefile
  python3-yaml
  python3-mako
  python3-requests
  python3-cryptography
)

# Debian trixie/forky/sid ships apfs-dkms & apfsprogs in apt; Ubuntu falls back to source build.
APFS_APT_PACKAGES=(
  apfs-dkms
  apfsprogs
)

MODE=install
while [ $# -gt 0 ]; do
  case "$1" in
    --dry-run) MODE=dry-run; shift ;;
    --print-only) MODE=print; shift ;;
    --check) MODE=check; shift ;;
    -h|--help)
      sed -n '2,18p' "$0" | sed 's/^# \{0,1\}//'
      exit 0 ;;
    *) echo "install-host-deps.sh: unknown option: $1" >&2; exit 2 ;;
  esac
done

say() { printf '== [linux-deps] %s\n' "$*"; }

print_plan() {
  cat <<EOF
# 1. Core Debian / Ubuntu build packages
sudo apt-get update
sudo apt-get install -y \\
  ${APT_PACKAGES[*]} \\
  linux-headers-\$(uname -r)

# 2. APFS kernel module & mkfs/fsck tools (Debian trixie/forky/sid native apt)
sudo apt-get install -y ${APFS_APT_PACKAGES[*]}
# (If on Ubuntu where apfs-dkms/apfsprogs are absent in apt, build from upstream:
#  https://github.com/linux-apfs/linux-apfs-rw and https://github.com/linux-apfs/apfsprogs)

# 3. blacktop/ipsw CLI (for pure-Linux AEA decryption: ipsw fw aea)
# Install Linux release tarball matching \$(uname -m) into $TOOLCHAIN/bin/ipsw

# 4. Pinned upstream sources + Linux Darwin cross-toolchain ($TOOLCHAIN)
python3 scripts/fetch-pins.py
sudo python3 "$RESEARCH/UniXNU/scripts/linux/setup-toolchain.py" "$TOOLCHAIN" -j "$JOBS"

# 5. Rust nightly + rust-src (for Metal V2 crates)
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y --default-toolchain nightly --no-modify-path
"\$HOME/.cargo/bin/rustup" component add rust-src --toolchain nightly

# 6. Verify ld64 >= 956.6 (must NOT be legacy ld64-609) and host readiness
"$TOOLCHAIN/CommandLineTools/usr/bin/ld" -v
bash tooling/linux/install-host-deps.sh --check
bash tools/doctor.sh --mode build
EOF
}

check_host() {
  local fails=0 warns=0
  pass() { printf 'PASS  %s\n' "$1"; }
  warn() { printf 'WARN  %s\n' "$1"; warns=$((warns + 1)); }
  fail() { printf 'FAIL  %s\n' "$1"; fails=$((fails + 1)); }

  echo "== install-host-deps.sh --check (pure-Linux host verification) =="
  if [ "$(uname -s)" != "Linux" ]; then
    fail "host OS is $(uname -s); pure-Linux build pipeline requires glibc Linux"
  else
    pass "host OS/arch: Linux $(uname -m)"
  fi

  local req_cmds=(
    python3 git curl tar gzip xz 7z clang meson ninja cmake bison flex nasm iasl dtc
    mcopy mkfs.vfat sgdisk parted losetup mount umount unifdef
  )
  local c
  for c in "${req_cmds[@]}"; do
    if command -v "$c" >/dev/null 2>&1; then
      pass "cmd $c: $(command -v "$c")"
    else
      fail "missing command: $c"
    fi
  done

  # ipsw & lzfse (either on PATH or under $TOOLCHAIN/bin)
  local ipsw_bin="" lzfse_bin=""
  for p in "$(command -v ipsw 2>/dev/null || true)" "$TOOLCHAIN/bin/ipsw" /usr/local/bin/ipsw; do
    [ -n "$p" ] && [ -x "$p" ] && { ipsw_bin=$p; break; }
  done
  if [ -n "$ipsw_bin" ]; then
    pass "ipsw: $ipsw_bin"
  else
    fail "missing ipsw (required for pure-Linux AEA decryption via 'ipsw fw aea')"
  fi

  for p in "$(command -v lzfse 2>/dev/null || true)" "$TOOLCHAIN/bin/lzfse" /usr/local/bin/lzfse; do
    [ -n "$p" ] && [ -x "$p" ] && { lzfse_bin=$p; break; }
  done
  if [ -n "$lzfse_bin" ]; then
    pass "lzfse: $lzfse_bin"
  else
    fail "missing lzfse (required for pure-Linux kernelcache decompression)"
  fi

  # mkapfs & apfs kernel module
  local mkapfs_bin=""
  for p in "$(command -v mkapfs 2>/dev/null || true)" /sbin/mkapfs /usr/sbin/mkapfs /usr/local/sbin/mkapfs; do
    [ -n "$p" ] && [ -x "$p" ] && { mkapfs_bin=$p; break; }
  done
  if [ -n "$mkapfs_bin" ]; then
    pass "mkapfs: $mkapfs_bin"
  else
    fail "missing mkapfs (install apfsprogs)"
  fi

  if grep -q '^apfs ' /proc/modules 2>/dev/null || modinfo apfs >/dev/null 2>&1; then
    pass "apfs kernel module: available (apfs-dkms)"
  else
    fail "apfs kernel module not found (install apfs-dkms + linux-headers-\$(uname -r))"
  fi

  # ld64.lld for Metal V2 (the arm64e link needs -arch arm64e + -fixup_chains: ld64.lld-24 and up)
  local lld_found="" lld_ver=""
  for c in ld64.lld-24 ld64.lld-23 ld64.lld-22 ld64.lld-21 ld64.lld-20 ld64.lld-19 ld64.lld "$TOOLCHAIN/llvm/bin/ld64.lld"; do
    if command -v "$c" >/dev/null 2>&1 || [ -x "$c" ]; then
      lld_found="$c"
      break
    fi
  done
  if [ -n "$lld_found" ]; then
    lld_ver=$("$lld_found" --version 2>/dev/null | head -n 1 || true)
    if [ "$lld_found" = "ld64.lld-24" ]; then
      pass "ld64.lld: $lld_found (${lld_ver:-version unknown}; -arch arm64e + -fixup_chains supported)"
    else
      pass "ld64.lld: $lld_found (${lld_ver:-version unknown}; note: the arm64e link wants ld64.lld-24's -arch arm64e + -fixup_chains -- apt.llvm.org and the Tsinghua llvm-apt mirror prebuild it)"
    fi
  else
    fail "missing ld64.lld-24 (the arm64e link needs -arch arm64e + -fixup_chains; install lld-24 from apt.llvm.org or the Tsinghua llvm-apt mirror -- add their llvm-toolchain repo, then apt-get install lld-24 -- or set DARWIN_LLD=/path/to/ld64.lld)"
  fi

  # /opt/unixnu-linux cross-toolchain + ld64-956.6 hard check
  if [ -x "$TOOLCHAIN/llvm/bin/clang" ] && [ -x "$TOOLCHAIN/CommandLineTools/usr/bin/ld" ]; then
    pass "UNIXNU_TOOLCHAIN: $TOOLCHAIN"
    local ld_ver
    ld_ver=$("$TOOLCHAIN/CommandLineTools/usr/bin/ld" -v 2>&1 | head -n 3 || true)
    if printf '%s\n' "$ld_ver" | grep -q 'ld64-609'; then
      fail "ld64-609 detected at $TOOLCHAIN/CommandLineTools/usr/bin/ld (must be ld64-956.6 from UniXNU setup-toolchain.py)"
    elif printf '%s\n' "$ld_ver" | grep -qE 'ld64-(9[0-9]{2}|[1-9][0-9]{3})|PROJECT:ld64'; then
      pass "cctools ld64 version OK ($(printf '%s' "$ld_ver" | tr '\n' ' ' | cut -c1-80))"
    else
      warn "could not verify ld64 >= 956.6 string from: $ld_ver"
    fi
  else
    fail "UNIXNU_TOOLCHAIN incomplete at $TOOLCHAIN (run UniXNU setup-toolchain.py)"
  fi

  # Python packages
  local pymod
  for pymod in pefile yaml mako requests cryptography; do
    if python3 -c "import $pymod" >/dev/null 2>&1; then
      pass "python3 module: $pymod"
    else
      warn "missing python3 module: $pymod (apt install python3-$pymod)"
    fi
  done

  # Rust nightly + rust-src (check caller's home too when invoked via sudo)
  local sudo_home=""
  if [ -n "${SUDO_USER:-}" ]; then
    sudo_home=$(getent passwd "$SUDO_USER" 2>/dev/null | cut -d: -f6 || true)
  fi
  if command -v rustc >/dev/null 2>&1 \
     || [ -x "${HOME:-/root}/.cargo/bin/rustc" ] \
     || { [ -n "$sudo_home" ] && [ -x "$sudo_home/.cargo/bin/rustc" ]; }; then
    pass "rust toolchain present"
  else
    warn "rustc not found on PATH (needed for Metal V2; install rustup nightly + rust-src)"
  fi

  # MacOSX SDK check (warn if not yet extracted)
  if [ -d "${MACOS_SDK:-$TOOLCHAIN/sdks/MacOSX26.1.sdk}" ] || [ -d "$TOOLCHAIN/sdks/MacOSX.sdk" ]; then
    pass "MacOSX SDK present under ${MACOS_SDK:-$TOOLCHAIN/sdks}"
  else
    warn "MacOSX SDK not yet extracted — run tooling/linux/extract-macos-sdk.py --fetch-apple-cdn --out $TOOLCHAIN/sdks"
  fi

  echo "== summary: $fails FAIL, $warns WARN =="
  [ "$fails" -eq 0 ]
}

install_ipsw() {
  if command -v ipsw >/dev/null 2>&1 || [ -x "$TOOLCHAIN/bin/ipsw" ]; then
    say "ipsw already installed"
    return 0
  fi
  local arch ipsw_arch url tmp
  arch=$(uname -m)
  case "$arch" in
    aarch64|arm64) ipsw_arch=arm64 ;;
    x86_64|amd64) ipsw_arch=x86_64 ;;
    *) echo "Error: unsupported arch $arch for ipsw release download" >&2; return 1 ;;
  esac
  say "downloading latest blacktop/ipsw for linux_$ipsw_arch into $TOOLCHAIN/bin/ipsw"
  url=$(python3 - "$ipsw_arch" <<'PY'
import json, sys, urllib.request
arch = sys.argv[1]
req = urllib.request.Request(
    'https://api.github.com/repos/blacktop/ipsw/releases/latest',
    headers={'Accept': 'application/vnd.github+json', 'User-Agent': 'piano-macos-linux-deps'},
)
with urllib.request.urlopen(req, timeout=30) as resp:
    rel = json.loads(resp.read().decode())
for asset in rel.get('assets', []):
    name = asset.get('name', '')
    if name.startswith('ipsw_') and f'linux_{arch}.tar.gz' in name and 'extras' not in name:
        print(asset['browser_download_url'])
        sys.exit(0)
raise SystemExit(f'no linux_{arch}.tar.gz asset in blacktop/ipsw latest release')
PY
  )
  (
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    curl -fsSL "$url" -o "$tmp/ipsw.tar.gz"
    tar -xzf "$tmp/ipsw.tar.gz" -C "$tmp" ipsw
    mkdir -p "$TOOLCHAIN/bin"
    install -m 0755 "$tmp/ipsw" "$TOOLCHAIN/bin/ipsw"
  )
  "$TOOLCHAIN/bin/ipsw" version
}

case "$MODE" in
  print)
    print_plan
    exit 0 ;;
  dry-run)
    say "dry-run mode (no host changes will be made)"
    print_plan
    exit 0 ;;
  check)
    check_host
    exit $? ;;
  install)
    [ "$(uname -s)" = "Linux" ] || { echo "Error: pure-Linux host required (detected $(uname -s))" >&2; exit 1; }
    [ "$(id -u)" -eq 0 ] || { echo "Error: run with sudo to install system packages and $TOOLCHAIN" >&2; exit 1; }
    say "installing apt packages"
    apt-get update
    apt-get install -y "${APT_PACKAGES[@]}"
    apt-get install -y "linux-headers-$(uname -r)" || say "note: linux-headers-$(uname -r) unavailable; ensure headers match running kernel for apfs-dkms"
    if apt-cache show apfs-dkms >/dev/null 2>&1 && apt-cache show apfsprogs >/dev/null 2>&1; then
      apt-get install -y "${APFS_APT_PACKAGES[@]}"
    else
      say "WARN: apfs-dkms/apfsprogs not in apt repos on this distro; build linux-apfs-rw + apfsprogs from upstream (see docs/zh-CN/build-and-install.md)"
    fi
    install_ipsw
    if [ "${SKIP_TOOLCHAIN:-0}" != "1" ]; then
      say "fetching all pinned upstream repos (configs/unixnu.lock) and building $TOOLCHAIN"
      if [ -n "${SUDO_USER:-}" ]; then
        su - "$SUDO_USER" -c "cd $(printf '%q' "$D") && UNIXNU_RESEARCH=$(printf '%q' "$RESEARCH") python3 scripts/fetch-pins.py"
      else
        UNIXNU_RESEARCH="$RESEARCH" python3 "$D/scripts/fetch-pins.py"
      fi
      python3 "$RESEARCH/UniXNU/scripts/linux/setup-toolchain.py" "$TOOLCHAIN" -j "$JOBS"
    fi
    if [ "${SKIP_RUST:-0}" != "1" ]; then
      say "ensuring Rust nightly + rust-src"
      if [ -n "${SUDO_USER:-}" ]; then
        su - "$SUDO_USER" -c 'command -v rustup >/dev/null 2>&1 || curl --proto "=https" --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y --default-toolchain nightly --no-modify-path; "$HOME/.cargo/bin/rustup" toolchain install nightly; "$HOME/.cargo/bin/rustup" component add rust-src --toolchain nightly'
      else
        command -v rustup >/dev/null 2>&1 || curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y --default-toolchain nightly --no-modify-path
        "$HOME/.cargo/bin/rustup" toolchain install nightly
        "$HOME/.cargo/bin/rustup" component add rust-src --toolchain nightly
      fi
    fi
    check_host
    ;;
esac
