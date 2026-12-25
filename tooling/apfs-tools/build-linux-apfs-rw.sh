#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build out-of-tree linux-apfs-rw (apfs.ko) against a Linux 6.12..7.4 kernel tree on glibc Linux.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PATCH_DIR="${SCRIPT_DIR}/patches/linux-apfs-rw"
KDIR=""
SRC_DIR=""
OUT_DIR=""
ARCH="${ARCH:-arm64}"
CROSS_COMPILE="${CROSS_COMPILE:-}"
DRY_RUN=0

usage() {
    cat <<'EOF'
Usage: build-linux-apfs-rw.sh --kdir <linux-build-dir> --src <linux-apfs-rw-src> --out <out-dir> [--arch arm64] [--cross-compile <prefix>] [--dry-run]
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --kdir) KDIR="$2"; shift 2 ;;
        --src) SRC_DIR="$2"; shift 2 ;;
        --out) OUT_DIR="$2"; shift 2 ;;
        --arch) ARCH="$2"; shift 2 ;;
        --cross-compile) CROSS_COMPILE="$2"; shift 2 ;;
        --dry-run) DRY_RUN=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if [[ -z "${KDIR}" || -z "${SRC_DIR}" || -z "${OUT_DIR}" ]]; then
    echo "error: --kdir, --src and --out are required" >&2
    usage >&2
    exit 2
fi

PATCHES=()
while IFS= read -r p; do
    PATCHES+=("$p")
done < <(find "${PATCH_DIR}" -maxdepth 1 -type f -name '*.patch' | sort)
if [[ ${#PATCHES[@]} -eq 0 ]]; then
    echo "error: no patches found in ${PATCH_DIR}" >&2
    exit 1
fi

run_cmd() {
    if [[ "${DRY_RUN}" -eq 1 ]]; then
        printf '[dry-run]'
        printf ' %q' "$@"
        printf '\n'
    else
        "$@"
    fi
}

if [[ "${DRY_RUN}" -eq 1 ]]; then
    echo "[dry-run] patch directory: ${PATCH_DIR}"
    for p in "${PATCHES[@]}"; do
        echo "[dry-run] apply patch: $(basename "$p")"
    done
    run_cmd make -C "${KDIR}" M="${SRC_DIR}" ARCH="${ARCH}" ${CROSS_COMPILE:+CROSS_COMPILE="${CROSS_COMPILE}"} modules
    run_cmd install -d "${OUT_DIR}"
    run_cmd install -m 0644 "${SRC_DIR}/apfs.ko" "${OUT_DIR}/apfs.ko"
    exit 0
fi

if [[ ! -d "${KDIR}" ]]; then
    echo "error: kernel build dir missing: ${KDIR}" >&2
    exit 1
fi
if [[ ! -d "${SRC_DIR}" ]]; then
    echo "error: linux-apfs-rw source dir missing: ${SRC_DIR}" >&2
    exit 1
fi

WORK_SRC="$(mktemp -d "${TMPDIR:-/tmp}/linux-apfs-rw-build.XXXXXX")"
trap 'rm -rf "${WORK_SRC}"' EXIT
cp -a "${SRC_DIR}/." "${WORK_SRC}/"

for p in "${PATCHES[@]}"; do
    if git -C "${WORK_SRC}" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
        git -C "${WORK_SRC}" apply "$p"
    else
        patch -d "${WORK_SRC}" -p1 < "$p"
    fi
done

if [[ -x "${WORK_SRC}/genver.sh" ]]; then
    (cd "${WORK_SRC}" && ./genver.sh)
fi
if [[ ! -f "${WORK_SRC}/version.h" ]]; then
    printf '#define GIT_COMMIT "pinned"\n' > "${WORK_SRC}/version.h"
fi

JOBS="$(nproc 2>/dev/null || echo 4)"
MODPOST_OPT=""
if [[ ! -f "${KDIR}/Module.symvers" ]]; then
    MODPOST_OPT="KBUILD_MODPOST_WARN=1"
fi
make -C "${KDIR}" -j"${JOBS}" M="${WORK_SRC}" ARCH="${ARCH}" ${CROSS_COMPILE:+CROSS_COMPILE="${CROSS_COMPILE}"} ${MODPOST_OPT} modules
install -d "${OUT_DIR}"
install -m 0644 "${WORK_SRC}/apfs.ko" "${OUT_DIR}/apfs.ko"
echo "Built out-of-tree apfs.ko at ${OUT_DIR}/apfs.ko"
