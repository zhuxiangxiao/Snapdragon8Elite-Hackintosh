# System Architecture — `piano-macos` (SM8750 / macOS 27.3 Native EL1)

This document summarizes how Xiaomi Pad 8 Pro (`piano`) boots and runs native macOS 27.3 (`26C5035r`) at EL1 from a Linux-built boot image (`boot-*.img`).

---

## 1. End-to-End Boot & Runtime Topology

```mermaid
flowchart LR
    A["Fastboot RAM Boot<br/>fastboot -s <serial> boot"] --> B["ABL / UEFI<br/>DT + ADT + Boot Args"]
    B --> C["XNU k27 Kernel<br/>(BSD VFS + TrustCache + KeyStoreStandIn)"]
    C --> D["27 Native Kexts (KC)<br/>PianoA830 / NativeGopDisplay / PianoVideo<br/>PianoWifi / PianoBluetooth / PianoCamera / NativeUfs"]
    D --> E["APFS Container (disk3)<br/>v13.18: PianoOS+PianoSystemOS union + Data<br/>v13.19 Target: PianoSystem (S) + Data (D) Group"]
    E --> F["macOS 27.3 Userspace<br/>WindowServer + NativeAdrenoMetal (Turnip)<br/>Safari/Chrome -> VTPV -> Iris VPU 3.5<br/>bluetoothd Path A / PianoCameraExtension"]
```

---

## 2. Core Architectural Subsystems

### 2.1 Boot Image & Argument Pipeline
- **Two Refresh Profiles**: Separate `120hz` (`piano-dpu-modes=120`) and `60hz` (`piano-dpu-modes=60`) RAM boot images are built from identical kernel + KC + sensor pack + firmware addons (`PIANO_FW_ADDON=1`, `PIANO_DATA_PERSIST=2`).
- **Legacy `kern.bootargs` 1023-Byte Clipping Boundary**: Early userspace components such as `NativeAdrenoMetal` parse the legacy 1023-byte `kern.bootargs` sysctl while kernel subsystems can read extended boot-arg storage (`PIANO_BOOT_ARGS_MAX`). To prevent `boot_args.py` `legacy_clip()` from truncating critical tokens or landing byte `1023` on trailing whitespace, `PIANO_EXTRA_ARGS` must stay empty and changes are patched **in-place** inside `PIANO_EXACT_ARGS`.
- **Static TrustCache**: All first-party and patched Apple/custom Mach-O userspace executables and dylibs deployed on persistent Data or addon images require 4 KiB (`pageSize=12`) code signatures (with XML/DER entitlements when privileged) and SHA-256 CDHashes appended to `kernel.macho.trustcache`.

### 2.2 Storage & APFS Layout (`v13.18` Union -> `v13.19` Volume Group)
- **Legacy Pool (`v13.18`)**: `disk3` hosts `Data` (`disk3s1`), `PianoOS` (`disk3s2`, real `MNT_ROOTFS`), and `PianoSystemOS` (`disk3s3`, read-only `MNT_UNION` overlay) plus 10 in-memory kernel firmlinks (`native_owner_firmlinks_prepare()`). Because neither `PianoOS` nor `PianoSystemOS` carries APFS System/Data roles or a Volume Group, `Install.framework` rejects `rootVolumeOnly="true"` `.pkg` installers and `CacheDelete` leaves "macOS / System Data" calculating indefinitely.
- **`v13.19` Target Layout ([ADR-001](docs/archive/adr/ADR-001-apfs-volume-group.md))**: Preserves `disk3s1` (`Data`) untouched in place (`changeVolumeRole disk3s1 D`), adds a merged single System volume `PianoSystem` (`-role S -groupWith disk3s1`) into `disk3`, and retains `PianoOS`/`PianoSystemOS` unmodified for instant rollback to `v13.18`.

### 2.3 Graphics, Display & Resource Locking
- **Shared Hardware Coordination**: `PianoA830` (Adreno 830 GPU), `PianoVideo` (Iris VPU 3.5), `PianoCamera` (SM8750 CAMSS), and `PianoDpu` coordinate shared Qualcomm SoC power rails (`MXC`/`MMCX`/`BCM MM1` via `PianoMmVotes.h`) and RPMh DRV-2 / secure-call locks inside `PianoA830`/`PianoPower`.
- **Scanout**: `NativeGopDisplay` provides single-layer BGRA scanout paired with GPU fence snapshot tracking (`swap_submit()` / `gpuFenceFast()`).
- **Backlight**: `PianoBacklight` (`Ktz8866`) drives dual LED strings via bit-bang I2C (`IODelay`), scheduled on brightness updates from `NativeGopDisplay::swapBrightness()`.

### 2.4 Video Pipeline (`PianoVideo` + `VTPV`)
- macOS 27.3's `VideoToolbox.framework` embeds `ParavirtualizedVideoDecoder` and matches `AppleVideoToolboxParavirtualizationDriver` without requiring `kern.hv_vmm_present = 1`.
- Sandbox clients are admitted via `NativeSandboxGrantProcess` (`"com.apple.WebKit,Google Chrome He"`) plus WebKit sandbox entitlement verification.
- Kernel decodes run on SM8750 Iris (`VPU 3.5` running `vpu35_4v.mbn` via PAS 9 + SMMU Stage-1 bank) and copy frames into client-owned `IOSurface`s (`420v` NV12 or `x420` P010).

### 2.5 Security Boundary (`KeyStoreStandIn` + `SepManagerStandIn`)
- Because SM8750 has no Apple SEP, `SepManagerStandIn` and `KeyStoreStandIn` implement controlled fallbacks alongside `acm_fastsim=1` (`AppleCredentialManager`).
- For password changes to work (`ODRecordChangePassword`), local `dslocal` accounts must carry `;DisabledTags;SecureToken`.
- For System Settings LocalAuthentication prompts to validate via OpenDirectory instead of failing in MobileKeyBag (`-536870212`), `coreautha`/`coreauthd`/`SecurityAgent` must not receive an active `AppleKeyStore` connection ([ADR-002](docs/archive/adr/ADR-002-keystore-auth-boundary.md)).

### 2.6 USB Debug & Host Plane
When running macOS with `piano-usb=2 piano-usb-shell=1 piano-usb-hid=1`:
- `COM4`: kernel console log (`stderr-log`)
- `COM5`: `pianousb-shell` root `/bin/zsh` over `/dev/pianousb`
- `COM6`: `PianoUsbHID` text/key/pointer injector
