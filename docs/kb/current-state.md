# Current State (live)

This file is the living overview. It always describes the current
`main`-line working state; frozen point-in-time copies live under
`docs/kb/<version-tag>/` (see `versions.json`).

## Project

macOS (27.3 / 26C5035r userland on a 27.3 kext base) running natively on
the Xiaomi Pad 8 Pro (SM8750, 8/12/16/24 GB SKUs, dual-DSI panel) via the
UniXNU bootloader, published as the open monorepo
`mccding/Snapdragon8Elite-Hackintosh`. Upstream projects are attribution
references only; everything compiled is first-party.

## Layout

| Area | Path |
|---|---|
| Kernel extensions & patches | `k27/` |
| Drivers (camera, DPU, GPU sysctls, SMC, USB, Bluetooth, touch, sensors, UFS) | `drivers/` |
| Metal user-space driver | `metal-v2/` |
| On-device installer initramfs & LVGL touch UI | `boot/installer/`, `boot/installer/ui/` |
| External dependency lockfiles | `pins/` (`installer.lock.toml`, `installer-ui.lock.toml`) |
| Userland tools, APFS tools & installer backend | `tooling/native/`, `tooling/userland/`, `tooling/apfs-tools/`, `tooling/installer/` |
| Build and staging | `tooling/k27/`, `tooling/bootimg/`, `tooling/native/*/build-*.sh` |
| Boot profiles | `configs/profiles/` (active: `piano-120hz-v2.toml`) |
| Gates, packagers and checks | `tools/` (`installer-build`, `installer-pack`, `check-kc-gates.py`, `check-oss-parity.py`, `repro-check.py`, `check-oss-buildability.py`, `check-kb-sync.py`) |

## Active build contract

- All compilation, KC linking, Mach-O 4K signing, and image packaging happen
  on the Debian Linux build host or CI container through the cross chain
  (`SDK`/`CC`/`LD`/`SIGNER` overrides, `-target arm64e-apple-macos14.0`,
  `sign_macho_4k.py`); the editing station never compiles.
- Boot profile (`configs/profiles/piano-120hz-v2.toml`): 120 Hz single-mode
  (`piano-dpu-modes=120`, `piano-dpu-hwcursor=0`, `piano-smc=2`,
  `k27-deny-exec=/usr/libexec/mobileactivationd,/usr/libexec/watchdogd`),
  with `/memory@8c0000000` ADT adoption (`--ram-gb {8,12,16,24}`,
  `--iomem-file`, `--memory-adoption`) and SKU-scaled GPU/VM caps.
- **Native APFS Volume Group (M1)**: `NativeUfs` directly publishes the
  `macos` APFS container (`NXSB` at offset `0x20`, raw or inner-GPT)
  read-write (`PianoSystem` role `S` + `Data` role `D`, `vfs.generic.apfs.rosp=2`).
  `NativeRamBlock` is retired from `configs/k27-native-kexts.txt` (`30 -> 29`
  default bundles; reference sources kept in `drivers/NativeRamBlock/`), and
  the 6 Data-store boot-args (`data-persist`, `data-store-lba`,
  `data-volatile-mib`, `data-volatile-reserve-mib`, `data-store-concurrent`,
  `data-store-write-back`) are retired from profiles and `unixnu.toml`.
- **Runtime Firmware Decoupling (M0)**: `PianoTouch` (`novatek_nt36532_piano_fw_{boe,csot}.bin`
  + ADT `/chosen/piano-touch-calibration` `PTCHCAL1`, preserving `TOUCH-002`
  and `kUnitCalibration` fallback), `PianoKeyboard` (`MCU_Upgrade.bin` with
  non-blocking read-only fallback), and `PianoA830`
  (`gen80000_{gmu.bin,sqe.fw,aqe.fw,zap.mbn}`) load firmware at runtime from
  `EFI/UniXNU/firmware/<Kext>/<file>` via `piano_fw_load_any()` and
  `PianoEspFind.h` (`macos_esp` -> `esp` -> `sunuefi_esp` -> GPT EFI System
  Partition GUID `{C12A7328-F81F-11D2-BA4B-00A0C93EC93B}`).
- **Boot & slot boundary**: Developer test boots remain RAM-only via
  `fastboot boot` (never `fastboot flash`). End-user on-device installation
  boots `installer.img` via `fastboot boot` (or `EFI/piano-installer/` via
  `boot/installer/piano-self-image`), protects `windows` (#37), Android, and
  Linux partitions, backs up stock GPTs + `boot_a`/`init_boot_a`/`vendor_boot_a`,
  and writes combined `boot_a` self-signed with RSA-4096 AVB (`<= 95 MiB`
  `UNSIGNED_LIMIT`, GPT slot A flag `0x7F`, `restore-android` recovery).
- Every KC/ESP passes `python3 tools/check-kc-gates.py` 6/6 (`--oss-mode` /
  `--esp-dir` supported) before boot; every push passes
  `privacy-scan.py --diff <base>`, `repro-check.py --public`,
  `check-oss-parity.py`, `check-oss-buildability.py --ref HEAD`, and
  `check-kb-sync.py`.

## In progress

- **v0.7.4** is ready for release (snapshot `v0.7.4-20261225`),
  following **v0.7.3** (snapshot `v0.7.3-20261225`), **v0.7.2.1**
  (`e265bf4`, snapshot `v0.7.2.1-20261224`), and **v0.7.2** (`41f2368`,
  snapshot `v0.7.2-20261224`). Verified live on dual Xiaomi Pad 8 Pro
  (24 GB / 1 TB, stock ROM OS4.0.0 / OS4.0.5) tablets, closing five
  major items: `BOOT-004` (`+530 MiB` region0 reclaim to **22.97 GiB**
  usable with `pil-tail` 70 MiB DMA blacklist + universal 3/4-OS ESP
  auto-installer `deploy-esp-multiboot.py` and read-only GPT wizard
  `gpt-layout.py`), `STORAGE-002` (`NativeUfs` async slot callback/ctx
  snapshot before `hostSlotGive` fixing heavy-load/Maps-drag APFS stalls
  + `bindfs` `vfs_busy` guard), `NPU-001` (out-of-box Hexagon V79 CDSP
  / FastRPC + `piano-npud`/`piano-aned` + Live Text & Copy Subject +
  fail-safe rollback + `platform-name=t8132` SiriTTS fix), `DISPLAY-006`
  (native System Settings auto-brightness toggle via `PianoAlsService :
  IOHIDEventService` + `CoreBrightness`), and `CAM-003` (zero-click OOB
  offline-baked camera `sysext-seed` + `PianoCameraCapture` static
  TrustCache).
- **On-device zero-PC `installer.img` & APFS Volume Group (`installer_img_feasibility`)**:
  - **M0 (Runtime firmware decoupling)**: Decoupled `PianoTouch`,
    `PianoKeyboard`, and `PianoA830` to `EFI/UniXNU/firmware/`, added
    multi-version SHA-256 whitelist loader `piano_fw_load_any()`,
    `PianoEspFind.h`, `tooling/persist/firmware.py` multi-pin support, and
    Gate 3 `--oss-mode` + standalone `--esp-dir` verification in
    `tools/check-kc-gates.py`.
  - **M1 (Native APFS Volume Group)**: `NativeUfs` RW `NXSB` publication +
    async write engine & `doUnmap`, `NativeRamBlock` + 6 boot-arg retirement
    (`29` bundles), `--ram-gb` / `--iomem-file` / `--memory-adoption` ADT
    shrink, Linux 7.4 `tooling/apfs-tools/` (`apfsprogs` + `apfs.ko` +
    `apfs-add-volumes.py` + `grow-data-store.py`).
  - **M2 (`installer.img`)**: `pins/installer.lock.toml`,
    `tools/installer-build` (`<= 96 MiB` Android v2 image + binary probe),
    and `boot/installer/` (`init` with RO `/dev/sda` lock, Gunyah watchdog
    kicker, UCSI-gated CDC-ACM `/dev/ttyGS0`, RO `extract-stock.py`,
    `piano-net`, `piano-self-image`).
  - **M3 (Dual-mode GPT & `boot_a` slot)**: `tooling/installer/` (`layout.py`
    Mode A presets / Mode B `windows`-safe RO lock, `boot_slot.py` +
    `avbtool.py 1.3.0` RSA-4096 `boot_a` + `0x7F` + `restore-android`,
    `identity.py`, `transport.py`, `tablet.py`, `piano-setup`).
  - **M4 (OSS Release packager & two-stage staging)**: `tools/installer-pack`
    (precompiled 4K-signed userland, `UEFI_BOOT` v4, `selector.bin`, KC
    scripts) and two-stage `macos` disk staging (`stage_release.py`,
    `patch_userland.py`).
  - **M5 (Bilingual LVGL touch UI)**: `pins/installer-ui.lock.toml` and
    `boot/installer/ui/` (`drm` & `--host` headless regression suite,
    Volume+/- + Power + keyboard/mouse + ACM fallback). See
    `runbooks/installer-img.md`.
  - *Build-host & tablet gate status*: Local host tests and static OSS gates
    pass; target-host execution on `piano-debian` (`installer-build`,
    `installer-pack`, `apfs-tools` loopback, and real KC 6/6 gates) is
    deferred until `piano-debian` is online, and real-tablet `boot_a` /
    partition writes remain gated on explicit user authorization.
- Pure glibc-Linux is the sole host build and install path (`BUILD-003` /
  `BUILD-005`): all 16 legacy macOS-only host scripts have been removed
  and replaced by `install-host-deps.sh`, `extract-macos-sdk.py`,
  `gpt-layout.py`, `make-systemos-linux.sh`, `build-all-linux.sh`,
  standalone `make-trust.py`, pure-Linux `decrypt-aea.py` (`ipsw fw aea`),
  `decompress-kernelcache.py` (`lzfse`), `volume-manifest.py`, and
  `stage.py`.
- Carried forward to the next cycle (`v0.7.5`):
  - **GPU-005** — Electron/ANGLE partial rendering in QQ 7.0.6
    (`in_progress`; `NM_V2_TRACE_UPLOAD=1` `stderr` trace channel landed
    in `v0.7.1` to capture sandboxed Chromium GPU traces).
  - **DISPLAY-004** — PR #7 (`DMA4` hardware cursor) reverted at `97d05d6`;
    real-device stutter isolation pending (`in_progress`).
  - **AUDIO-003** — Siri microphone IOAudio2 DataSource controls missing
    (`in_progress`; forensics recorded, fix pending real-device verify).
  - Continued USB-Host/DP 4.0, hardware video encoding, auto-rotation,
    sleep/wake, FaceTime, AirDrop throughput, and charging tuning.

## Issue knowledge base

Recorded issues live in per-version snapshot directories with a
subsystem-numbered scheme `<DOMAIN>-<NNN>-<slug>.md` (domains: audio,
boot, build, bt, camera, display, gpu, kc, npu, power, storage, touch,
usb, userland, video, vfs, vm, wifi). The machine
index is `issues.json`; the template is `templates/issue.md`. Runbooks
for repeatable procedures are in `runbooks/`.

## Verification stack (all pure Python, no compilation)

1. `python3 -m unittest discover -s tools/tests -q` — tool and gate unit tests.
2. `python3 tools/check-kc-gates.py [--ram-img … --baseline-img … | --esp-dir …]` — image/ESP gates.
3. `python3 tools/check-oss-parity.py` — repo hygiene and source existence.
4. `python3 tools/repro-check.py --public` — public-source hash pins.
5. `python3 scripts/ci/privacy-scan.py --diff <base>` +
   `python3 tools/check-oss-buildability.py --ref HEAD` — leak and export checks.
6. `python3 tools/check-kb-sync.py` — KB snapshot & issue-index sync gate.
