# v0.7.2-rc1 State Snapshot — 2026-12-23

Release-candidate snapshot for **v0.7.2-rc1** (tagged at `c16787e`, following
v0.7.1 at `16aa74f`). Verified on the Debian cross-build chain and real
hardware (Xiaomi Pad 8 Pro 24 GB / 1 TB, macOS 27.3 `26C5035r`, 120 Hz RAM
boot, `check-kc-gates.py` 6/6 PASS). The live overview is
`docs/kb/current-state.md`.

## Resolved in v0.7.2-rc1 (1 issue)

- **VM-001** — 4 KiB desktop VM parity (free-page + compressor-reserve, patch
  `0018`), fixed-PAC shared authenticated cache mappings (`vm_shared_auth`,
  patch `0019`), desktop sizing + KVA-bounded compressor (patch `0020`), and
  the GPU reserveWired soft cap with the unique-surface default (`fca588a`,
  `c16787e`).

## Carried forward (1 issue)

- **DISPLAY-004** (`in_progress`) — PR #7 (DMA4 hardware cursor) merged at
  `b0a7822` then reverted at `97d05d6` pending real-device stutter isolation;
  the `piano-dpu-hwcursor=0` invariant holds at
  `configs/profiles/piano-120hz-v2.toml`.