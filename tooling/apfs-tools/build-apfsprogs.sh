#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build patched upstream linux-apfs/apfsprogs (mkapfs, apfsck) on glibc Linux.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PATCH_DIR="${SCRIPT_DIR}/patches/apfsprogs"
SRC_DIR=""
OUT_DIR=""
CROSS_COMPILE="${CROSS_COMPILE:-}"
DRY_RUN=0

usage() {
    cat <<'EOF'
Usage: build-apfsprogs.sh --src <apfsprogs-src> --out <install-dir> [--cross-compile <prefix>] [--dry-run]
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --src) SRC_DIR="$2"; shift 2 ;;
        --out) OUT_DIR="$2"; shift 2 ;;
        --cross-compile) CROSS_COMPILE="$2"; shift 2 ;;
        --dry-run) DRY_RUN=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if [[ -z "${SRC_DIR}" || -z "${OUT_DIR}" ]]; then
    echo "error: --src and --out are required" >&2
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

if [[ "${DRY_RUN}" -eq 0 && ! -d "${SRC_DIR}" ]]; then
    echo "error: apfsprogs source directory missing: ${SRC_DIR}" >&2
    exit 1
fi

if [[ "${DRY_RUN}" -eq 1 ]]; then
    echo "[dry-run] patch directory: ${PATCH_DIR}"
    for p in "${PATCHES[@]}"; do
        echo "[dry-run] apply patch: $(basename "$p")"
    done
    CC_BIN="${CROSS_COMPILE:+${CROSS_COMPILE}gcc}"
    CC_BIN="${CC_BIN:-${CC:-gcc}}"
    AR_BIN="${CROSS_COMPILE:+${CROSS_COMPILE}ar}"
    AR_BIN="${AR_BIN:-${AR:-ar}}"
    EXTRA_LDFLAGS="${CROSS_COMPILE:+-static}"
    run_cmd make -C "${SRC_DIR}/mkapfs" CC="${CC_BIN}" AR="${AR_BIN}" LDFLAGS="${EXTRA_LDFLAGS}"
    run_cmd make -C "${SRC_DIR}/apfsck" CC="${CC_BIN}" AR="${AR_BIN}" LDFLAGS="${EXTRA_LDFLAGS}"
    run_cmd install -d "${OUT_DIR}/bin"
    run_cmd install -m 0755 "${SRC_DIR}/mkapfs/mkapfs" "${OUT_DIR}/bin/mkapfs"
    run_cmd install -m 0755 "${SRC_DIR}/apfsck/apfsck" "${OUT_DIR}/bin/apfsck"
    exit 0
fi

WORK_SRC="$(mktemp -d "${TMPDIR:-/tmp}/apfsprogs-build.XXXXXX")"
trap 'rm -rf "${WORK_SRC}"' EXIT
cp -a "${SRC_DIR}/." "${WORK_SRC}/"

for p in "${PATCHES[@]}"; do
    if git -C "${WORK_SRC}" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
        git -C "${WORK_SRC}" apply "$p"
    else
        patch -d "${WORK_SRC}" -p1 < "$p"
    fi
done

JOBS="$(nproc 2>/dev/null || echo 4)"
CC_BIN="${CROSS_COMPILE:+${CROSS_COMPILE}gcc}"
CC_BIN="${CC_BIN:-${CC:-gcc}}"
AR_BIN="${CROSS_COMPILE:+${CROSS_COMPILE}ar}"
AR_BIN="${AR_BIN:-${AR:-ar}}"
EXTRA_LDFLAGS="${CROSS_COMPILE:+-static}"
make -C "${WORK_SRC}/mkapfs" -j"${JOBS}" CC="${CC_BIN}" AR="${AR_BIN}" LDFLAGS="${EXTRA_LDFLAGS}"
make -C "${WORK_SRC}/apfsck" -j"${JOBS}" CC="${CC_BIN}" AR="${AR_BIN}" LDFLAGS="${EXTRA_LDFLAGS}"
install -d "${OUT_DIR}/bin"
install -m 0755 "${WORK_SRC}/mkapfs/mkapfs" "${OUT_DIR}/bin/mkapfs"
install -m 0755 "${WORK_SRC}/apfsck/apfsck" "${OUT_DIR}/bin/apfsck"
echo "Built mkapfs and apfsck in ${OUT_DIR}/bin"
