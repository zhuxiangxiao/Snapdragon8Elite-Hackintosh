# v0.7.2.1 State Snapshot — 2026-12-24

Patch-release snapshot for **v0.7.2.1** (tagged at `e265bf4`, following v0.7.2
at `41f2368`). Verified on the Debian cross-build chain and real hardware
(Xiaomi Pad 8 Pro 24 GB / 1 TB, macOS 27.3 `26C5035r`, 120 Hz RAM boot,
`check-kc-gates.py` 6/6 PASS). The live overview is
`docs/kb/current-state.md`.

## Resolved in v0.7.2.1 (3 issues)

- **VFS-001** — union-lower inode tag moved from bit 56 to bit 62
  (`VIRT_UNION_LOWER_INO_BIT 1ULL<<56 → 1ULL<<62`, patch `0024`): sealed
  APFS SSV inodes (`0x0fffffff_xxxxxxxx`) carry bit 56 natively, which made
  `/.vol` ENOENT and the Dock show 15 question-mark icons. Bits 60..63 are
  guaranteed zero by the VFS contract (`3827ed8`).
- **USERLAND-002** — liquid/dynamic wallpaper made opt-in
  (`piano-still-wallpaper default_on=false`; Metal V2 120 Hz + VideoToolbox
  path stays behind `--on`), install.sh `stat %Sf` pre-check,
  `GPU_RESTRICT_CHANGED` detection, and a one-shot `killall -9 WindowServer`
  at `--boot` end (Darwin, `NOCHOWN≠1`, changed-only) (`b075914`).
- **BUILD-005** — clean-clone Ubuntu 26.04 closure: three-phase k27/k273
  ordering fixing `kernel-k27-linux`, OS DMG probe hardening (udevadm
  settle, bare-container fallback, sudo NXSB probe, `PIANO_OS_DMG` init +
  `elif [ -d ]` + `sed -n '1p'`), 2 MiB-aligned RAM windows, 16 KiB
  bluetoothd `extract_signature_metadata`, `darwin-a830-cc` Linux stage, and
  the 211/211 repro ledger (`3827ed8`, `b075914`, `e265bf4`).

## Carried forward (3 issues)

- **AUDIO-003** (`in_progress`) — Siri microphone: IOAudio2 DataSource
  controls missing on the published capture device; forensics complete, fix
  pending real-device verification.
- **GPU-005** (`in_progress`) — Electron/ANGLE partial rendering in QQ on
  Metal V2; isolation continues.
- **DISPLAY-004** (`in_progress`) — PR #7 DMA4 hardware cursor reverted at
  `97d05d6`; real-device stutter isolation still pending, `piano-dpu-hwcursor=0`
  invariant held.