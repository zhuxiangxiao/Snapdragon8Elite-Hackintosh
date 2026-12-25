<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# `tooling/apfs-tools/` — Offline APFS Volume Group & Resize Tooling (Linux)

This directory contains the reproducible glibc-Linux build recipes, patch series, and offline
APFS container helpers for **Milestone M1** (`PianoSystem (S)` + `Data (D)` native Volume Group
without `NativeRamBlock`).

## Licensing & Provenance

- **`apfs-add-volumes.py`**, **`grow-data-store.py`**, **`build-apfsprogs.sh`**, **`build-linux-apfs-rw.sh`**:
  First-party scripts in this repository (`BSD-2-Clause-Patent`).
- **Upstream `linux-apfs/apfsprogs`** (`mkapfs`, `apfsck`): GPL-2.0-only.
  Built from source with `patches/apfsprogs/*.patch` via `build-apfsprogs.sh`.
- **Upstream `linux-apfs/linux-apfs-rw`** (`apfs.ko` out-of-tree Linux kernel module): GPL-2.0-only.
  Built from source with `patches/linux-apfs-rw/*.patch` via `build-linux-apfs-rw.sh`.

> **Zero-Binary Policy**: No compiled `.ko`, ELF binaries, `.o`, or `.img` artifacts are ever
> committed to this directory or elsewhere in the repository. All builds output to `--out`
> (defaulting to an ignored `out/` or `local/` path).

## Safety Rules

1. Every container modification (`apfs-add-volumes.py` or `grow-data-store.py`) refuses any
   protected GPT partition (`windows` #37 / Microsoft Basic Data / ESP / Android A/B / Linux
   system partitions), matching `tooling/linux/gpt-layout.py`.
2. Block-device writes require explicit `--confirm-tablet` and are forbidden without user
   authorization.
3. Offline volume group updates and container resizes run `apfsck` unconditionally on completion
   and fail closed on any non-zero exit code.
