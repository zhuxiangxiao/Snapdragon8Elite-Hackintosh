#!/bin/sh
# doctor.sh — read-only pre-flight checker for pure-Linux builds and flashing.
#
# Verifies host OS/arch, Python 3, adb, fastboot, Docker/Podman, git, free
# disk space, and the presence of the reproducibility inputs, then runs
# tools/repro-check.py --skip-debian --quiet if present. Never modifies
# files, never builds anything, never requires Debian SSH (unless
# --with-debian is given).
#
# Exit status: 0 if no FAIL, 1 otherwise. WARN alone does not fail.

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
if [ -f "$ROOT/tooling/lib/portable.sh" ]; then
    # shellcheck source=tooling/lib/portable.sh
    . "$ROOT/tooling/lib/portable.sh"
fi
WITH_DEBIAN=0
MODE=all
while [ $# -gt 0 ]; do
    case "$1" in
        --with-debian) WITH_DEBIAN=1; shift ;;
        --mode)
            MODE="${2:-}"
            case "$MODE" in all|build|flash) ;; *) echo "doctor.sh: invalid --mode: $MODE (expected all|build|flash)" >&2; exit 2 ;; esac
            shift 2 ;;
        --mode=*)
            MODE="${1#--mode=}"
            case "$MODE" in all|build|flash) ;; *) echo "doctor.sh: invalid --mode: $MODE (expected all|build|flash)" >&2; exit 2 ;; esac
            shift ;;
        -h|--help)
            echo "Usage: tools/doctor.sh [--with-debian] [--mode all|build|flash]"
            exit 0 ;;
        *) echo "doctor.sh: unknown argument: $1" >&2; exit 2 ;;
    esac
done

fails=0
warns=0
pass() { printf 'PASS  %s\n' "$1"; }
warn() { printf 'WARN  %s\n' "$1"; warns=$((warns + 1)); }
fail() { printf 'FAIL  %s\n' "$1"; fails=$((fails + 1)); }

echo "== doctor.sh (read-only pre-flight) =="
echo "repo: $ROOT"

# --- host ---------------------------------------------------------------
OS=$(uname -s 2>/dev/null || echo unknown)
ARCH=$(uname -m 2>/dev/null || echo unknown)
case "$OS" in
    Linux|Darwin) pass "host OS/arch: $OS $ARCH" ;;
    *) warn "host OS/arch: $OS $ARCH (untested)" ;;
esac

# --- python 3 >= 3.9 ------------------------------------------------------
if command -v python3 >/dev/null 2>&1; then
    if python3 -c 'import sys; sys.exit(0 if sys.version_info >= (3, 9) else 1)' 2>/dev/null; then
        pass "python3: $(python3 --version 2>&1)"
    else
        fail "python3 too old (need >= 3.9): $(python3 --version 2>&1) — install Python 3.9+"
    fi
else
    fail "python3 not found — install Python 3.9+ from python.org or your package manager"
fi

# --- adb / fastboot -------------------------------------------------------
if [ "$MODE" = all ] || [ "$MODE" = flash ]; then
    for tool in adb fastboot; do
        if command -v "$tool" >/dev/null 2>&1; then
            pass "$tool: $(command -v "$tool")"
        else
            fail "$tool not found — install the Android platform-tools from https://developer.android.com/tools/releases/platform-tools"
        fi
    done
fi

# --- Pure-Linux build toolchain (--mode build) ----------------------------
if [ "$MODE" = build ]; then
    for tool in clang meson ninja bison flex dtc mcopy nasm iasl 7z sgdisk losetup; do
        if command -v "$tool" >/dev/null 2>&1; then
            pass "$tool: $(command -v "$tool")"
        else
            warn "$tool not found — needed for full pure-Linux builds (run tooling/linux/install-host-deps.sh)"
        fi
    done
    lld_path=$(piano_find_darwin_lld 2>/dev/null || true)
    if [ -n "$lld_path" ]; then
        pass "ld64.lld: $lld_path"
    else
        warn "ld64.lld not found — install lld (needed for Metal V2 arm64e bundle)"
    fi
    TOOLCHAIN="${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}"
    for bin_name in ipsw lzfse; do
        found=""
        for cand in "$(command -v "$bin_name" 2>/dev/null || true)" "$TOOLCHAIN/bin/$bin_name" "/usr/local/bin/$bin_name"; do
            if [ -n "$cand" ] && [ -x "$cand" ]; then found="$cand"; break; fi
        done
        if [ -n "$found" ]; then
            pass "$bin_name: $found"
        else
            warn "$bin_name not found — needed for pure-Linux IPSW AEA / kernelcache unpack"
        fi
    done
    mkapfs_found=""
    for cand in "$(command -v mkapfs 2>/dev/null || true)" /sbin/mkapfs /usr/sbin/mkapfs /usr/local/sbin/mkapfs; do
        if [ -n "$cand" ] && [ -x "$cand" ]; then mkapfs_found="$cand"; break; fi
    done
    if [ -n "$mkapfs_found" ]; then
        pass "mkapfs: $mkapfs_found"
    else
        warn "mkapfs not found — install apfsprogs for pure-Linux APFS SystemOS / Data seed creation"
    fi
    if [ "$OS" = Linux ]; then
        if grep -q '^apfs ' /proc/modules 2>/dev/null || modinfo apfs >/dev/null 2>&1; then
            pass "apfs kernel module: available (apfs-dkms)"
        else
            warn "apfs kernel module not found — install apfs-dkms + linux-headers-\$(uname -r)"
        fi
    fi
    if [ -x "$TOOLCHAIN/llvm/bin/clang" ] && [ -x "$TOOLCHAIN/CommandLineTools/usr/bin/ld" ]; then
        ld_ver=$("$TOOLCHAIN/CommandLineTools/usr/bin/ld" -v 2>&1 | head -n 3 || true)
        if printf '%s\n' "$ld_ver" | grep -q 'ld64-609'; then
            fail "UNIXNU_TOOLCHAIN ld is legacy ld64-609 (must be ld64-956.6 from UniXNU setup-toolchain.py)"
        else
            pass "UNIXNU_TOOLCHAIN: $TOOLCHAIN"
        fi
    else
        warn "UNIXNU_TOOLCHAIN not initialized at $TOOLCHAIN — run tooling/linux/install-host-deps.sh or use container/Containerfile"
    fi
fi

# --- container runtime ----------------------------------------------------
if command -v docker >/dev/null 2>&1; then
    pass "docker: $(docker --version 2>&1)"
elif command -v podman >/dev/null 2>&1; then
    pass "podman: $(podman --version 2>&1)"
else
    warn "neither docker nor podman found — install Docker Desktop or Podman (needed only for the containerized build)"
fi

# --- git ------------------------------------------------------------------
if command -v git >/dev/null 2>&1; then
    pass "git: $(git --version 2>&1)"
else
    fail "git not found — install git from git-scm.com or your package manager"
fi

# --- free disk space --------------------------------------------------------
# The one-package delivery is ~655 MiB; builds write under out/. Require
# 2 GiB free as a floor for the volatile path.
if command -v df >/dev/null 2>&1; then
    free_kb=$(df -k "$ROOT" 2>/dev/null | awk 'NR==2 {print $4}')
    case "$free_kb" in
        ''|*[!0-9]*) warn "could not determine free disk space" ;;
        *) if [ "$free_kb" -ge 2097152 ]; then
               pass "free disk space: $((free_kb / 1024)) MiB"
           else
               fail "free disk space too low: $((free_kb / 1024)) MiB (need >= 2048 MiB) — free space before building"
           fi ;;
    esac
else
    warn "df not available; disk space not checked"
fi

# --- repository inputs -------------------------------------------------------
if [ -f "$ROOT/docs/reproducible-build/inventory.json" ]; then
    pass "docs/reproducible-build/inventory.json present"
else
    fail "docs/reproducible-build/inventory.json missing — this is a checkout problem; re-clone the repository"
fi
if [ -f "$ROOT/config/machine.env.example" ]; then
    pass "config/machine.env.example present"
else
    warn "config/machine.env.example missing — gen-identity.py will create config/machine.env directly"
fi
if [ -f "$ROOT/tools/gen-identity.py" ]; then
    pass "tools/gen-identity.py present"
else
    fail "tools/gen-identity.py missing — this is a checkout problem; re-clone the repository"
fi
if [ -f "$ROOT/tools/install-volatile.py" ]; then
    pass "tools/install-volatile.py present"
else
    fail "tools/install-volatile.py missing — this is a checkout problem; re-clone the repository"
fi

# --- reproducibility check (read-only) ---------------------------------------
if [ -f "$ROOT/tools/repro-check.py" ]; then
    if [ "$WITH_DEBIAN" -eq 1 ]; then
        if python3 "$ROOT/tools/repro-check.py" --quiet >/dev/null 2>&1; then
            pass "tools/repro-check.py (with Debian) OK"
        else
            fail "tools/repro-check.py (with Debian) reported drift — run it without --quiet for details"
        fi
    elif python3 "$ROOT/tools/repro-check.py" --public >/dev/null 2>&1; then
        pass "tools/repro-check.py --public OK"
    else
        fail "tools/repro-check.py --public reported drift — run it directly for details"
    fi
else
    warn "tools/repro-check.py missing; reproducibility check skipped"
fi

echo "== summary: $fails FAIL, $warns WARN =="
if [ "$fails" -gt 0 ]; then
    exit 1
fi
exit 0
