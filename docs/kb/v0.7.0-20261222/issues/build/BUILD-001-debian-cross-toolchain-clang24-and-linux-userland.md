# BUILD-001: Debian cross toolchain — clang 24 kexts and Linux userland builds

| Field | Value |
|---|---|
| ID | BUILD-001 |
| Subsystem | Build infrastructure (cross toolchain) |
| Status | resolved |
| Target | Debian build host, cross-compiling arm64e kexts and userland for 26C5035r |
| Affected Files | tooling/native/piano-status/build-piano-status.sh, tooling/k27/sign_macho_4k.py, drivers/PianoBluetooth/PianoBluetooth.cpp, drivers/PianoCamera/PianoCamera.cpp |

## Symptom

Three build-side failure classes blocked reproducible builds off the
MacBook: (1) the PianoStatus app bundle build assumed macOS tooling —
`xcrun`, `codesign`, and `plutil` do not exist on the Debian host; (2)
clang 24's stricter diagnostics flagged `set`-only file-scope globals in
`PianoBluetooth.cpp` and `PianoCamera.cpp` as unused; (3) the host test
harness compiled `clang++`-style expectations that the pure-C sources never
needed.

## Root Cause

The original build scripts were written against a macOS `xcrun` workflow
(SDK resolution, codesign, plutil lint) that only exists on the Mac. The
project rule is the opposite: all compilation happens on the Debian host
through the k27 chain, so every tool must have a Linux-native path.
Separately, clang 24 tightened `-Wunused` coverage for file-scope globals
that are only written through generated setters.

## Fix / Decision

- `tooling/native/piano-status/build-piano-status.sh` now runs the Linux
  cross path: it takes `SDK`/`CC`/`LD`/`SIGNER` environment overrides,
  compiles with `-target arm64e-apple-macos14.0 -fobjc-arc -fblocks
  -Wall -Wextra -Werror`, signs through the signer hook, and degrades the
  `xcrun`-only host-test step to a skip note instead of a hard failure
  when the cross chain is not configured.
- Set-only globals are annotated `[[maybe_unused]]` in
  `drivers/PianoBluetooth/PianoBluetooth.cpp` and
  `drivers/PianoCamera/PianoCamera.cpp` (commit `5db74ad`) rather than
  deleted — the globals are part of the driver surface, only their writes
  are conditional.
- Mach-O signing uses `tooling/k27/sign_macho_4k.py` (4 KiB-page-safe
  ad-hoc signature) instead of macOS `codesign`; bundle plists are written
  with Python `plistlib` at build time instead of `plutil`.
- Decision: keep the Mac as an editing/verification station only; the
  Debian host is the single source of compiled artifacts.

## Verification & Guardrails

- `python3 tools/check-oss-buildability.py --ref HEAD` — clean-export
  structural and privacy checks (pure Python, no compilation).
- `python3 tools/repro-check.py --public` — 135/135 public source hashes.
- Guardrail: any new build script must accept `SDK`/`CC`/`LD`/`SIGNER`
  overrides and must not call `xcrun`/`codesign`/`plutil` unconditionally;
  host tests compile on the Debian chain, never on the editing station.