# Current State (live)

This file is the living overview. It always describes the current
`main`-line working state; frozen point-in-time copies live under
`docs/kb/<version-tag>/` (see `versions.json`).

## Project

macOS (27.3 / 26C5035r userland on a 27.3 kext base) running natively on
the Xiaomi Pad 8 Pro (SM8750, 24 GB / 1 TB, dual-DSI panel) via the
UniXNU bootloader, published as the open monorepo
`mccding/Snapdragon8Elite-Hackintosh`. Upstream projects are attribution
references only; everything compiled is first-party.

## Layout

| Area | Path |
|---|---|
| Kernel extensions | `k27/` |
| Drivers (camera, DPU, GPU sysctls, SMC, USB, Bluetooth, touch, sensors) | `drivers/` |
| Metal user-space driver | `metal-v2/` |
| Userland tools and agents | `tooling/native/`, `tooling/userland/` |
| Build and staging | `tooling/k27/`, `tooling/bootimg/`, `tooling/native/*/build-*.sh` |
| Boot profiles | `configs/profiles/` (active: `piano-120hz-v2.toml`) |
| Gates and checks | `tools/` (`check-kc-gates.py`, `check-oss-parity.py`, `repro-check.py`, `check-oss-buildability.py`, `check-kb-sync.py`) |

## Active build contract

- All compilation happens on the Debian Linux build host through the
  cross chain (`SDK`/`CC`/`LD`/`SIGNER` overrides,
  `-target arm64e-apple-macos14.0`); the editing station never compiles.
- Boot images: RAM-only temporary boot, never slot flash; 120 Hz
  single-mode profile (`piano-dpu-modes=120`, `piano-dpu-hwcursor=0`);
  `data-persist=2`; `piano-smc=2`;
  `k27-deny-exec=/usr/libexec/mobileactivationd,/usr/libexec/watchdogd`.
- Every image passes `python3 tools/check-kc-gates.py` 6/6 before boot;
  every push passes the zero-leak scan, `repro-check.py --public`, and
  `check-oss-parity.py`.

## In progress

- **v0.7.3** is released and tagged (snapshot `v0.7.3-20261225`),
  following **v0.7.2.1** (`e265bf4`, snapshot `v0.7.2.1-20261224`) and
  **v0.7.2** (`41f2368`, snapshot `v0.7.2-20261224`). The v0.7.3 unified
  parity cycle closed `BOOT-003` (`ArmDTPlatform` `excludeList('options')`
  + FD skip-ESP-loader), `TOUCH-002` (`TouchMatrix` connected-domain
  centroid + IRQ-first cutting heavy-press drag jitter 33x), `DISPLAY-005`
  (4-tier HiDPI + `GopScale` scaled dirty rects + 22 GiB DPU page check),
  `GPU-006` (Metal V2 `500..505` zero-copy HW YCbCr fixing neon-green live
  wallpaper & stutter), and `USERLAND-003` (`--live` `wifi_en0_parity` +
  `nohup` removal + `PIANO_DUMP_SEED` zero-arg `build-all-linux.sh image`).
- Pure glibc-Linux is the sole host build and install path (`BUILD-003` /
  `BUILD-005`): all 16 legacy macOS-only host scripts have been removed
  and replaced by `install-host-deps.sh`, `extract-macos-sdk.py`,
  `gpt-layout.py`, `make-systemos-linux.sh`, `build-all-linux.sh`,
  standalone `make-trust.py`, pure-Linux `decrypt-aea.py` (`ipsw fw aea`),
  `decompress-kernelcache.py` (`lzfse`), `volume-manifest.py`, and
  `stage.py`.
- Carried forward to the next cycle (`v0.7.4`):
  - **GPU-005** — Electron/ANGLE partial rendering in QQ 7.0.6
    (`in_progress`; `NM_V2_TRACE_UPLOAD=1` `stderr` trace channel landed
    in `v0.7.1` to capture sandboxed Chromium GPU traces).
  - **DISPLAY-004** — PR #7 (`DMA4` hardware cursor) reverted at `97d05d6`;
    real-device stutter isolation pending (`in_progress`).
  - **AUDIO-003** — Siri microphone IOAudio2 DataSource controls missing
    (`in_progress`; forensics recorded, fix pending real-device verify).
  - Universal 4-OS multiboot ESP auto-installer & adaptive GPT wizard,
    plus specialist tracks (memory reclaim, Hexagon NPU, USB-Host/DP 4.0,
    AirDrop throughput, CPU/GPU & charging/sleep tuning).

## Issue knowledge base

Recorded issues live in per-version snapshot directories with a
subsystem-numbered scheme `<DOMAIN>-<NNN>-<slug>.md` (domains: audio,
boot, build, bt, camera, display, gpu, kc, power, storage, usb, userland,
video, vfs, vm, wifi). The machine
index is `issues.json`; the template is `templates/issue.md`. Runbooks
for repeatable procedures are in `runbooks/`.

## Verification stack (all pure Python, no compilation)

1. `python3 -m unittest discover -s tools/tests -q` — tool and gate unit tests.
2. `python3 tools/check-kc-gates.py [--ram-img … --baseline-img …]` — image gates.
3. `python3 tools/check-oss-parity.py` — repo hygiene and source existence.
4. `python3 tools/repro-check.py --public` — public-source hash pins.
5. `python3 scripts/ci/privacy-scan.py --diff <base>` +
   `python3 tools/check-oss-buildability.py --ref HEAD` — leak and export checks.
6. `python3 tools/check-kb-sync.py` — KB snapshot & issue-index sync gate.