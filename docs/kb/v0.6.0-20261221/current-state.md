# v0.6.0 State Snapshot — 2026-12-21

Frozen copy of the project state at the v0.6.0 cut. This snapshot
backfills the verified engineering baseline from the v0.5.0 → v0.6.0
period; the live overview is `docs/kb/current-state.md`, and the
machine-readable summary for this snapshot is `state.json` beside this
file. Process drafts from the period are not carried over — only the
root causes that survived real-machine verification.

## What v0.6.0 contains

- **Boot identity**: 27.3 `Mac17,11` ADT contract pinned — required
  boot properties, CRC32-verified 64 KiB NVV3 nvram bank with
  `nvram-raw=0`, per-machine identity generation, `en0` Wi-Fi naming
  (ADT-001).
- **Audio/video firmware**: RAM-boot images carry the amp preset
  `fs19xx.fsm` (4,348 B) and VPU firmware `vpu35_4v.mbn` (2,413,256 B)
  via the opt-in firmware addon (AUDIO-001).
- **GPU stack**: Native Metal V2 zero-translation architecture with the
  PAC/exception and EL0 cycle-counter hard gates and pinned firmware
  symbols (GPU-002); A830 VA layout (512 GiB client end, 7168 MiB
  paged cap, 32768 objects), slumber interrupt-mask guard, and PM4
  fence hardening with zero-copy page-flip (GPU-003).
- **Kernel extensions**: `AppleKeyStore` personality stand-in so the
  keychain stack binds at boot; the six binary gates enforce image
  identity before every boot; monorepo decoupling with the
  reproducible-build inventory closed loop (KC-003).
- **Touch**: golden `PianoTouch.o` protection and the real 492,488-byte
  touch firmware (BOE + CSOT symbols) gated against the 864-byte stub
  regression (TOUCH-001).
- **Wi-Fi**: WCN7860 5 GHz at 160 MHz / 2402 Mbps, AWDL interop for
  AirDrop/Continuity, and the `en0` adoption chain with the
  control/kick userland tools (WIFI-001).

## Recorded issues in this snapshot

7 issues across 6 subsystems — see `issues.json` at the kb root and the
`issues/` tree beside this file. The v0.7.0 snapshot continues the same
numbering per domain.

## Gate status at the cut

All verification gates green at the cut: tool unit tests, KC/image
gates 6/6, OSS parity, reproducible-build public hashes, and the
privacy/buildability export checks.