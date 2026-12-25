# v0.7.4 State Snapshot — 2026-12-25

Release snapshot for **v0.7.4** (following v0.7.3, snapshot
`v0.7.3-20261225`). Verified live on **two** Xiaomi Pad 8 Pro (24 GB /
1 TB, stock ROM OS4.0.0 / OS4.0.5) tablets with all acceptance checks
passing. The live overview is `docs/kb/current-state.md`.

## Resolved in v0.7.4 (5 issues)

- **BOOT-004** — Reclaimed `+530 MiB` in region0 (post-EBS kernel
  staging + modem PIL) bringing usable memory on 24 GB models to
  **22.97 GiB**, while blacklisting the `pil-tail` 70 MiB DMA range
  protecting Sensors, Audio, and CDSP; fixed `DarwinMemSubtract()`
  in-place alias overwrite; added universal 3/4-OS ESP boot menu
  auto-installer (`deploy-esp-multiboot.py`) and read-only adaptive GPT
  wizard (`gpt-layout.py`) supporting Android / macOS / Linux / Windows
  (`ae01ac7`, `68bfd59`, `7ef0f5b`, `7289625`, `9d7685c`, `55b5bfa`).
- **STORAGE-002** — Fixed `NativeUfs.cpp` Use-After-Give race across all
  four `hostSlotGive()` sites in `hostStoreAsyncDone` /
  `hostStoreRequeueRun` by snapshotting `done` and `ctx` before slot
  release (eliminating heavy-load / Maps-drag APFS `biowait()` deadlocks),
  and added `bindfs` `vfs_busy` / `lower_mp == mp` guards plus
  `NativeRamBlock` telemetry (`9d7685c`, `0111b0d`).
- **NPU-001** — Integrated Hexagon V79 CDSP (2.11 GHz, 8 MiB VTCM, HMX
  339+ GFLOPS), FastRPC, `piano-npud` / `piano-aned`, Live Text and Copy
  Subject out of the box with `launchd` fail-safe rollback, `ld64.lld` /
  Hexagon `clang` auto-probing, `piano-cdsp-ctl boot` ordering, and
  idempotent `IODeviceTree:/` `platform-name=t8132` + `/arm-io`
  `compatible=arm-io,t8132` publishing preventing SiriTTS
  `CFStringCompare(NULL)` crashes (`ae01ac7`, `7ef0f5b`, `7289625`,
  `79d397c`, `0b4bdce`, `2b1cf1e`, `38ce80d`, `57ab762`).
- **DISPLAY-006** — Restored the native macOS System Settings
  "Automatically adjust brightness" toggle by publishing
  `PianoAlsService : IOHIDEventService` fed into `CoreBrightness` (with
  `sunuefi_esp` partition lookup, `--ubuntu-dir` pack builder support,
  `inc-gfx`/`storage-abi` includes, and removal of the manual
  `piano-backlight-auto=1` boot-arg workaround) (`18ee4cc`, `55b5bfa`,
  `2b1cf1e`).
- **CAM-003** — Enabled zero-click out-of-box camera SystemExtension
  activation via offline-baked `sysext-seed`, idempotent
  `start-sysextd.sh` (short-circuit when active, single-ext seamless
  upgrade, multi-ext & corrupt `db.plist` preservation, backgrounded
  `activate`), and `PianoCameraCapture` static TrustCache (`81a4bdf`,
  `3ebf764`).

## Carried forward (3 issues)

- **AUDIO-003** (`in_progress`) — Siri microphone: IOAudio2 DataSource
  controls missing on the published capture device; forensics complete,
  fix pending real-device verification.
- **GPU-005** (`in_progress`) — Electron/ANGLE partial rendering in QQ on
  Metal V2; isolation continues.
- **DISPLAY-004** (`in_progress`) — PR #7 DMA4 hardware cursor reverted
  at `97d05d6`; real-device stutter isolation still pending,
  `piano-dpu-hwcursor=0` invariant held.
