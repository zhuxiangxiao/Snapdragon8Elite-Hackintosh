# v0.7.1 State Snapshot — 2026-12-23

Release snapshot for **v0.7.1** (following v0.7.0 at `34c4f77`). All
kernel, driver, Metal V2, userland, and CI deliverables in this release
were verified on the Debian cross-build chain and real hardware (Xiaomi
Pad 8 Pro 24 GB / 1 TB, macOS 27.3 `26C5035r`, 120 Hz RAM boot,
`check-kc-gates.py` 6/6 PASS). The live overview is
`docs/kb/current-state.md`.

## Resolved in v0.7.1 (10 issues)

- **BUILD-002** — GitHub Actions Linux clean-room kernel build (`kernel-k27-linux`) and 4/4 `ci.yml` gates green; pure-Linux build docs updated (`caf8343`).
- **DISPLAY-003** — empty `DisplayHold` ring-0 fence coverage (`clean-skip=2` 0% → 99.8%) and full-range `AndroidBrightness.h` helpers (PR #6).
- **AUDIO-002** — bit-bang I2C NACK retry + SCL recovery, `FS19XX_REG_PWRCTRL` (`0x10u`) soft-reset fix, and `BitI2c.h` parity restoration (`fdcf4bd`).
- **VIDEO-001** — H.264 `pocType == 1` + `avcC` unwrapping and 4 ms thermal tick floor (PR #6).
- **USERLAND-001** — out-of-box `PianoStatus.app` staging and hardened `bindfs` pre-login dynamic-island overlay (`4cb36c0`, `539f0d7`).
- **GPU-004** — A830 2-plane YCbCr IOSurface conversion, shared `'STAT'` status page / ABI 17..20, `copyFromBuffer` error recording, and A830 `min_slice_sz` / `TILE_ALL` descriptor fixes (`2811b06`, `69ebb42`, `0062a16`, `57340c8`, `0a82f0e`, `aa0a355`, `5773224`).
- **BT-003** — 15 s cold-boot poll window, `piano-bt-board-id` / `piano-bt-nvm` observability, and LaunchDaemon `KeepAlive` cold-boot recovery (`4cb36c0`, `af3c58c`).
- **BT-004** — IRQ UART wakeup + `0x2e` NVM fallback (`ed5b032`), `BCM_20702B0` (`0x49`) + `0x2005` auto-injection (`f8d0e46`), and Broadcom MultiAdv (`0xFD48..0xFD4E`) → Legacy LE Advertising bridge for AirDrop (`20c8f6f`).
- **POWER-002** — SC8541 `busocp` live-ibus floor guard and widened MiPPS bus OCP margin (`70ef8ab`, `c00192c`).
- **POWER-003** — UCSI post-CCI `connector_event` bounded re-verification grace window preserving `T-14b` `notify_hold` (`6e4daf1`, `338a273`, `7ff7a8e`).

## Carried forward (1 issue)

- **GPU-005** (`in_progress`) — QQ 7.0.6 / Electron 40 ANGLE-Metal partial rendering still reproduces on real hardware after Round-1 descriptor fixes; `NM_V2_TRACE_UPLOAD=1` `stderr` sandbox-escape tracing is now in place for v0.7.2 isolation.
