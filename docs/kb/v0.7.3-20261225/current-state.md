# v0.7.3 State Snapshot — 2026-12-25

Release snapshot for **v0.7.3** (unified dual-tablet & public clean-clone
parity release, following v0.7.2.1 at `e265bf4`). Built 100% on pure Linux
(`pure Linux build host`, zero-arg `build-all-linux.sh image` RC=0, 3/3 Linux
C++ host tests PASS, `check-kc-gates.py` 6/6 PASS including Gate 4
`ArmDTPlatform` `('options')`) and verified live on **two** Xiaomi Pad 8
Pro (24 GB / 1 TB, HyperOS 4 / 4.0.5) tablets with byte-identical KC
(`d69faa30...`), embedded `PIANO.fd` (`b30065ef...`), and Metal V2 bundle
(CDHash `2caf3c1e...`), achieving `live-regression-probe.sh` **12 PASS / 0 FAIL**.
The live overview is `docs/kb/current-state.md`.

## Resolved in v0.7.3 (5 issues)

- **BOOT-003** — `ArmDTPlatform` `excludeList()` patched to keep the ADT
  `options` node (`0001-armdt-exclude-options.patch`, guarded by Gate 4 in
  `check-kc-gates.py`), eliminating `BSD_BOOTFAIL_MEDIA_MISSING` on
  multi-OS/existing-ESP devices; embedded `PIANO.fd` (`0003`) skips
  auto-loading disk ESP launchers (`GptEsp=0/AndroidBoot=0`), `BdsDxe`
  dual-GUID gate, `DramStage1` Region 1/0, and UCSI 500 ms grace
  (`16fd236`, `c712fe5`, `b705da8`, `9e7e1e1`).
- **TOUCH-002** — `PianoTouch` switched to IRQ-first `serve()` with
  rest-gate preservation, missed-frame rate tracking, continuous linear-ramp
  EMA (`smoothSlowPx=6, smoothFastPx=20`), and upstream single-peak
  connected-domain + 4-neighbor fringe centroid in `TouchMatrix.h`,
  cutting heavy-press drag jitter 33x (from `46.99 px` down to `~1.43 px`)
  (`d963918`, `4b0b8f5`, `19c5651`, `fbfe549`, `96adabf`).
- **DISPLAY-005** — `PianoDpu` dynamic 22 GiB page check, 4-tier native
  HiDPI (`DisplayVendorID-610` plists), `GopScale.h` scaled dirty-rect
  blitting under `piano-dpu-hwcursor=0` (restoring smooth 120 Hz window
  dragging across all HiDPI scales), and `PianoVideoVTHost.cpp` 10-bit
  copy-fallback (`8843d30`, `4b0b8f5`).
- **GPU-006** — `NativeAdrenoMetalV2.mm` restores Apple private YCbCr
  formats `500..505` to Adreno 830's zero-copy hardware `bindBiPlanarYCbCr`
  (`PM4_A830_FMT_P010`) by default (keeping software conversion behind
  `NM_V2_YCBCR_CONVERT=1` with synchronous `_runConversion` commit and
  64-byte A830 UV stride alignment check), fixing neon-green live wallpaper
  previews and lockscreen/desktop stutter (`96adabf`).
- **USERLAND-003** — `install.sh` now runs `wifi_en0_parity` on `--live`
  upgrades as well (auto-healing `en1/en2 -> en0` and dropping stale
  `PianoNullEthernet` entries), `stage.py` removes `nohup` from
  `apply-update.sh` (fixing `pianousb-shell` detach errors), and
  `build-all-linux.sh` enforces pinned base seed + mismatch fail-closed
  guard + `PIANO_DUMP_SEED` so zero-arg `build-all-linux.sh image` exits 0
  including companion `out/ram-dump` (`4b0b8f5`, `fbfe549`).

## Carried forward (3 issues)

- **AUDIO-003** (`in_progress`) — Siri microphone: IOAudio2 DataSource
  controls missing on the published capture device; forensics complete, fix
  pending real-device verification.
- **GPU-005** (`in_progress`) — Electron/ANGLE partial rendering in QQ on
  Metal V2; isolation continues.
- **DISPLAY-004** (`in_progress`) — PR #7 DMA4 hardware cursor reverted at
  `97d05d6`; real-device stutter isolation still pending, `piano-dpu-hwcursor=0`
  invariant held.
