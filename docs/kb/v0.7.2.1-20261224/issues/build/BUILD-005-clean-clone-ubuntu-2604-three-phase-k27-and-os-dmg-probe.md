# BUILD-005: Clean-clone Ubuntu 26.04 closure — three-phase k27 ordering and OS DMG probe hardening

| Field | Value |
|---|---|
| ID | BUILD-005 |
| Subsystem | Linux build chain (k273 / staging / dry-run) |
| Status | resolved |
| Target | 26C5035r on SM8750, clean-clone Ubuntu 26.04 host, GitHub Actions CI |
| Affected Files | tooling/k273/prepare-k27-tree.sh, tooling/linux/stage-full-parity-linux.sh, tooling/userland/make-k273-data-seed-linux.sh, tooling/userland/test-stage.py, tooling/ci/build-kexts.sh |

## Symptom

On a clean Ubuntu 26.04 clone the kernel build failed: `kernel-k27-linux`
ran the k273 tree preparation before the k27 base was laid down, the OS DMG
probe raced udev and mis-parsed bare loop containers, and the RAM window
math drifted off 2 MiB alignment; the 4-Carbon final review then flagged two
BLOCKERs in the OS DMG probing and dry-run paths.

## Root Cause

(1) The three-phase k27/k273 ordering was inverted — Phase 3 lower-bound
assumptions broke when k27 base artifacts were absent; (2) the OS DMG probe
assumed a settled device node and a named loop container: no `udevadm
settle`, no bare `"${OS_LOOP}"p*` fallback, and the NXSB probe ran without
sudo on restricted hosts; (3) `PIANO_OS_DMG` was used before initialization
and the directory branch lacked the `sed -n '1p'` first-line guard.

## Fix / Decision

- Three-phase k27/k273 ordering fixing `kernel-k27-linux`
  (`tooling/k273/prepare-k27-tree.sh`, Phase 3 lower bound) (`3827ed8`).
- OS DMG probe hardening: `udevadm settle`, `"${OS_LOOP}"p* "$OS_LOOP"`
  bare-container fallback, sudo NXSB probe, `PIANO_OS_DMG` init +
  `elif [ -d ]` + `sed -n '1p'` (`e265bf4`); 2 MiB-aligned RAM windows and
  16 KiB bluetoothd `extract_signature_metadata` (`b075914`).
- `darwin-a830-cc` becomes the default compiler for the Linux stage
  (`MACOS_SDK`/`LLVM_BIN` env contract) (`b075914`).
- CI-measured fix: when `K273_TREE` points outside the repo
  (`$RUNNER_TEMP/k273-tree`), `$D/out/k273` may not exist —
  `tooling/k273/prepare-k27-tree.sh` now runs `mkdir -p "$D/out/k273"`
  immediately before the `kernel-relink.log` relink redirect (GitHub
  Actions `kernel-k27-linux`: all 42 clean-0066-tree patches passed).
- Rejected: keeping the old single-phase ordering "because it worked on the
  maintainer host" — the clean clone is the acceptance target, and the CI
  `kernel-k27-linux` job proves it.

## Verification & Guardrails

- 9-gate suite green pre-commit (check-kb-sync, unittest discover, oss
  parity, repro-check --public 211/211, …); privacy-scan + buildability
  post-commit.
- `bash tooling/linux/bootstrap-k27-linux.sh --dry-run` regression test in
  CI `clean-ubuntu-e2e-synthesis`; `tooling/userland/test-stage.py` dry-run
  regression.
- GitHub Actions `kernel-k27-linux` job green on push.