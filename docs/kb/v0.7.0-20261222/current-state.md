# v0.7.0-rc State Snapshot — 2026-12-22

Frozen copy of the project state at the v0.7.0 release-candidate cut.
The live overview is `docs/kb/current-state.md`; the machine-readable
summary for this snapshot is `state.json` beside this file.

## What v0.7.0-rc contains

- **Camera**: on-demand discrete 4 KiB page SMMU arena replacing the
  16 MiB contiguous reserve (16 MiB hard cap, idle release, per-window
  L1/L2/L3 tables); guard scanning split — 100 µs poll intercepts SMMU
  faults only, damage guard runs at BUF_DONE and stop.
- **Userland panel**: `tooling/native/piano-status` status-bar agent —
  battery/thermal/charge-limit readouts, GPU/DPU sysctl display, built
  through the Debian cross chain with `Info.plist` and an Aqua-only
  LaunchAgents plist.
- **Boot trust**: `trustcache_append.py` fail-closed on the 24-byte v2
  module header ABI, `num_entries` kept in sync (regression suite of 21
  checks).
- **Build**: clang 24 compatibility (set-only globals annotated),
  Linux-native PianoStatus build path (`SDK`/`CC`/`LD`/`SIGNER`),
  `plistlib`-written bundles instead of macOS plist tooling.
- **Display**: 120 Hz single-layer scanout default
  (`piano-dpu-hwcursor=0`) fixing pointer-motion flicker; dynamic-island
  re-pin workflow documented, Apple binaries stay out of git.
- **Power**: SMC cmd-8 terminal `0xb8` for index probes;
  `PerfPowerServices` removed from `k27-deny-exec`; one-way deduplicated
  thermal-to-charge policy bridge; status panel registered via static
  trust cache.
- **Bluetooth**: sync-runtime installer parity with the staging path
  (LaunchDaemon plist installed on both paths); polled-UART watermark
  contract restored (`rxWatermark = 2`).
- **USB**: DRD host verified at 10 Gbps with UASP; wake-readiness window
  widened to 5000 ms.

## Recorded issues in this snapshot

12 issues across 8 subsystems — see `issues.json` at the kb root and
the `issues/` tree beside this file.

## Gate status at the cut

All five verification gates green: unit tests (tools suite), KC/image
gates 6/6, OSS parity, reproducible-build public hashes (135/135), and
privacy/buildability export checks.