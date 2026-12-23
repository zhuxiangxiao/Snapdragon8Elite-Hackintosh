# piano-macos — Xiaomi Pad 8 Pro (`piano`) Native macOS 27.3 Workspace

[![Target SoC](https://img.shields.io/badge/SoC-SM8750%20Snapdragon%208%20Elite-blue)](ARCHITECTURE.md)
[![OS Target](https://img.shields.io/badge/macOS-27.3%20(26C5035r)%20Native%20EL1-success)](CHANGELOG.md)
[![Build Host](https://img.shields.io/badge/Build-100%25%20Linux%20Zero--Xcode-informational)](.agents/skills/piano-linux-build/SKILL.md)
[![License](https://img.shields.io/badge/License-BSD--2--Clause--Patent-lightgrey)](LICENSE)

Engineering workspace, Architecture Decision Records (ADRs), Windows automation scripts, and Linux-first reproducible build governance for running **native macOS 27.3 (`26C5035r`) at EL1** on **Xiaomi Pad 8 Pro (`piano`, SM8750)** — completely without Xcode or a macOS build host.

> **Open-Source Boundary**: Tracked files here contain documentation, engineering governance, ADRs, build skills, and host tooling only. Apple binaries, Qualcomm proprietary firmware blobs (`.mbn`), private signing certificates (`.p12`), build outputs (`out/`), device backups/logs (`local/`), and upstream kernel trees (`src/`, `reference/`) are strictly excluded via [`.gitignore`](.gitignore).

---

## Hardware & Subsystem Matrix (`v13.18` Baseline -> `v13.19` Target)

| Subsystem | Driver / Component | `v13.18` Verified State | `v13.19` Planned Target | Reference |
|---|---|---|---|---|
| **Display & Refresh** | `PianoDpu` + `NativeGopDisplay` | **120 Hz & 60 Hz RAM images booting**, zero-copy GPU fence snapshot (`gpuW` avg `1.66 ms`) | Preserve 120 Hz / 60 Hz parity | [`ARCHITECTURE.md`](ARCHITECTURE.md) |
| **GPU & Metal** | `PianoA830` + `NativeAdrenoMetal` (Turnip) | Working Metal-over-Vulkan UI; `PianoA830` leaks 20 `OSDictionary*`/s polling `PianoThermal` | Fix `OSDictionary*` leak + cut thermal IOLog spam; keep `input_floor=734` | [`ROADMAP.md`](ROADMAP.md) |
| **Backlight** | `PianoBacklight` (`Ktz8866`) | Working PWM control, but busy-waits 6.9–10.4 ms/apply (`checkFullPwm` 16 bit-bang reads) | Short-circuit unchanged code + stop per-apply I2C verify spin | [`docs/troubleshooting/v13.18-field-triage.md`](docs/troubleshooting/v13.18-field-triage.md) |
| **Video Decode** | `PianoVideo` (Iris VPU 3.5) + `VTPV` | 1080p `avc1` (`WebKit`+`Chrome`) & 1080p `hvc1` (`Chrome`/`QT`) HW decode; >1080p/`vp09`/`av01` SW | 2K/4K HEVC (`hvc1`+`hev1`, 684 MiB pool, Safari enabled), 2K/4K H.264, WC/SHA-256/`IOLog` cleanup, 4K VP9 port, AV1 Gate A/B test | [`ADR-003`](docs/adr/ADR-003-video-4k-and-codecs.md) |
| **Touch & Keyboard** | `PianoTouch` + `PianoKeyboard` | Verified BOE calibration, built-in trackpad semantics | Never rebuild `PianoTouch.o` | [`SKILL.md`](.agents/skills/piano-linux-build/SKILL.md) |
| **Wi-Fi** | `PianoWifi` (WCN7860) | Working connectivity (`en0`) | Keep unchanged / audit 500 Hz poll | [`ROADMAP.md`](ROADMAP.md) |
| **Bluetooth** | `PianoBluetooth` + Path A Runtime | KC/ADT links `PianoBluetooth`, userspace `bluetoothd` unpatched -> 64 hung `SPBluetoothDataType` | Stage `native_macos27.py`-patched `bluetoothd` + `QcaBTType0` + `BlueTool` + trustcache + `piano-bt=5` | [`docs/handoff/HANDOFF-v13.18-to-v13.19.md`](docs/handoff/HANDOFF-v13.18-to-v13.19.md) |
| **Accessibility Pane** | `AccessibilitySettingsExtension` | Hangs main thread in `+[HCUtilities supportsLEA2]` waiting on unpatched `bluetoothd` | Fixed automatically by Bluetooth bring-up (`piano-bt=5`) | [`docs/troubleshooting/v13.18-field-triage.md`](docs/troubleshooting/v13.18-field-triage.md) |
| **Auth / Passwords** | `KeyStoreStandIn` + `dslocal` | **Change Password** fixed live (`;DisabledTags;SecureToken`); Settings unlock loops via `coreautha` -> MKB `-536870212` | Fix `KeyStoreStandIn.cpp` `piano-aks-ui=1` Path C boundary to deny auth daemons | [`ADR-002`](docs/adr/ADR-002-keystore-auth-boundary.md) |
| **Storage & `.pkg`** | APFS Container `disk3` | Category list fixed live (`fairplayd` disabled); `/` role-less union rejects `rootVolumeOnly="true"` `.pkg` & leaves "macOS/System Data" calculating | Migrate to single-volume `PianoSystem (S)` + in-place `Data (D)` APFS Volume Group (Droid-VM P1+P2) | [`ADR-001`](docs/adr/ADR-001-apfs-volume-group.md) |
| **Dual CSI Camera** | `PianoCamera` (S5KJN1 + OV32D40) | Pre-linked in `v13.18` KC, inert (`piano-camera` unset) | Enable `piano-camera=5`, deploy `piano-camera-grab`, + zero-cert `sysextd` `CMIOExtension` (or `.p12`) | [`ADR-004`](docs/adr/ADR-004-camera-cmio-signing.md) |

---

## Repository Structure

```text
D:\piano-macos\
├── README.md                  # Project overview & quickstart
├── ARCHITECTURE.md            # Boot flow, XNU/kext integration, memory & storage architecture
├── ROADMAP.md                 # v13.19 unified milestone & v13.20+ backlog
├── CHANGELOG.md               # Verified release digests & runtime changes
├── CONTRIBUTING.md            # Contribution rules, ADRs, zero-blob policy
├── AGENTS.md                  # Mandatory protocol & verification gates for coding agents
├── LICENSE                    # BSD-2-Clause-Patent
├── .agents/skills/            # Reproducible Linux build & device ops skills
│   ├── piano-linux-build/
│   └── sheng-linux-build/
├── docs/
│   ├── adr/                   # Architecture Decision Records (001–004)
│   ├── handoff/               # v13.18 -> v13.19 handoff, memory index, evidence ledger
│   └── troubleshooting/       # Field triage & RCA records
├── tools/windows/             # Safe RAM boot, paced COM5 runner, COM6 HID typer
├── src/                       # [gitignored] UniXNU-xiaomipad8pro source tree
├── reference/                 # [gitignored] UniXNU-sheng porting reference
├── out/                       # [gitignored] Versioned boot.img releases & manifests
└── local/                     # [gitignored] GPT backups & raw serial captures
```

---

## Quickstart (Windows Control Host)

### 1. Boot Verified `v13.18` Image into RAM (Never Flash)
Put the tablet into Fastboot mode (`<serial>`) and run:

```powershell
# 120 Hz profile (verifies SHA-256 against release manifest before booting)
.\tools\windows\ram_boot.ps1 -Profile 120hz

# 60 Hz power-saving profile
.\tools\windows\ram_boot.ps1 -Profile 60hz
```

### 2. Run Safe Non-Blocking Tablet Diagnostics (`COM5`)
```powershell
.\tools\windows\com5_run.ps1 -Command "uptime; sysctl machdep.piano_gpu_input_floor"
```

### 3. Build Next Iteration on Debian Linux (`piano-debian`)
Boot the tablet into Debian, then follow [`.agents/skills/piano-linux-build/SKILL.md`](.agents/skills/piano-linux-build/SKILL.md) and [`docs/handoff/HANDOFF-v13.18-to-v13.19.md`](docs/handoff/HANDOFF-v13.18-to-v13.19.md) for the complete `v13.19` zero-Xcode build, host-test, 4 KiB signing, trustcache, and `verify-ram-images.py` flow.

---

## Further Reading

- New engineering session starting `v13.19`? Start with [`AGENTS.md`](AGENTS.md) and [`docs/handoff/HANDOFF-v13.18-to-v13.19.md`](docs/handoff/HANDOFF-v13.18-to-v13.19.md).
- Need historical session or subagent traces? Check [`docs/handoff/MEMORY-INDEX.md`](docs/handoff/MEMORY-INDEX.md).
- Reviewing design trade-offs? Read [`docs/adr/`](docs/adr/).
