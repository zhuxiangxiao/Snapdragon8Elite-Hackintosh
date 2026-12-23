# Changelog — `piano-macos`

All notable builds, live configuration updates, and verified artifact digests are tracked here.

---

## [Unreleased] — `v13.19` Target Milestone

Planned unified integration build (`120hz` + `60hz` RAM images):
- **Auth (`KeyStoreStandIn.cpp`)**: Prevent UID 501 `coreautha` / `coreauthd` / `SecurityAgent` from opening read-only `AppleKeyStore` under `piano-aks-ui=1` so Settings unlocks fall back cleanly to OpenDirectory ([ADR-002](docs/archive/adr/ADR-002-keystore-auth-boundary.md)).
- **Bluetooth + Accessibility**: Stage `native_macos27.py`-patched `bluetoothd`, `QcaBTType0.dylib`, `BlueTool`, `piano-bt-runtime-mount`, extend `sign_macho_4k.py` with XML/DER entitlements, update `trustcache`, and enable `piano-bt=5 piano-bt-delay=60` (unblocks `+[HCUtilities supportsLEA2]` deadlock in Accessibility & eliminates `system_profiler SPBluetoothDataType` zombies).
- **APFS Volume Group ([ADR-001](docs/archive/adr/ADR-001-apfs-volume-group.md))**: Provision `PianoSystem (S)` + existing `Data (D)` in `disk3` alongside backwards-compatible single-volume XNU boot patch (fixes `.pkg` `rootVolumeOnly="true"` & Storage "macOS / System Data" calculation).
- **CPU & Power Optimization**: Short-circuit unchanged `Ktz8866` brightness + remove per-apply `checkFullPwm()` 16-read spin; remove `PianoA830` `PianoThermal` `OSDictionary*` leak; eliminate `PianoVideo` WC cached reads, TLB shootdowns, double SHA-256, and per-frame `IOLog` flooding.
- **2K/4K Video & Codecs ([ADR-003](docs/archive/adr/ADR-003-video-4k-and-codecs.md))**: Enable 684 MiB mixed HEVC arena for 2K/4K `hvc1`+`hev1` P010 & Safari HEVC, widen H.264 >1080p/`refs`, port `vp09` (4K60 P010) from `UniXNU-sheng`, and test AV1 Gate A (`VTPV`) + Gate B (`vpu35_4v.mbn`).
- **Dual CSI Camera ([ADR-004](docs/archive/adr/ADR-004-camera-cmio-signing.md))**: Enable `piano-camera=5 piano-camera-pattern=0`, stage `piano-camera-grab`, and enable system-wide `CMIOExtension`.

---

## [v13.18-live-hotfixes] — 2026-12-07 (Applied on Persistent Data, No Rebuild)

Verified live via `COM5` (`local/telemetry/v13.18/com5_diag_v1318_p2.txt` & `com5_a11y_storage_v1318.txt`):
- **Fixed Change Password (`"您的系统管理员不允许修改密码"`)**: Appended `;DisabledTags;SecureToken` to `/Users/piano` `AuthenticationAuthority` in persistent `dslocal`. Verified password change succeeds in macOS System Settings.
- **Fixed Storage Category Deadlock**: Disabled and booted out `system/com.apple.fairplayd` in `launchd` and killed hung `AMPLibraryAgent` / `MusicStorageExtension` / `StorageManagementService`. Verified Storage category breakdown renders immediately.
- **Restored GPU Input Floor (`607 -> 734`)**: Removed `/usr/sbin/sysctl -w machdep.piano_gpu_input_floor=607` override from `/Library/LaunchDaemons/org.droidvm.run.0.plist` (backup saved on tablet at `/private/var/piano/org.droidvm.run.0.plist.bak`, `plutil -lint` `OK`) and restored live sysctl to `734`.
- **Cleared Hung Bluetooth Queries**: Terminated 64 accumulated `system_profiler SPBluetoothDataType` processes, dropping 1-minute load average from `28.08` to `4.45` (will continue regrowing slowly until `v13.19` Bluetooth activation).

---

## [v13.18] — 2026-12-07

First RAM-booted build combining VFS pool updates, `NativeGopDisplay` fence ring, `PianoA830` DCVS tuning, and `Chrome` VideoToolbox sandbox grant (`out/releases/v13.18/`):
- **XNU VFS**: Updated `vfs_attrlist.c` and `vfs_vnops.c` -> `kernel-k273-0080-s0001-v13.18-native.macho` (`sha256: 751bbb050aa79477baed406e3f1137531996e9cbdcbeeb01863bcbff704cf7a9`).
- **Display**: Added GPU fence snapshot ring & `gpuFenceFast()` in `NativeGopDisplay` (`gop_host`: `2522 checks, 0 failures`); live `piano-gop-stats` confirmed `gpuW` drop to `1.66 ms` avg / `10.28 ms` max at `120 Hz`.
- **Video**: Set `PianoVtGrantList = "com.apple.WebKit,Google Chrome He"` + `HardwareAccelerated=true` + root `VTIsHardwareAccelerated=true`; confirmed Chrome GPU sandbox client admitted alongside WebKit/VTDecoderXPCService.
- **GPU**: Tuned `PianoA830` `Adreno830Start.cpp` under `#ifdef ADRENO830_MACOS` (11/11 targeted host tests passed in both modes).
- **KC**: Linked 27 native kexts into `kc-k27-native-v13.18.bin` (`0x6b0c000` B, `0` vtable problem slots, `sha256: c9a1b498be4523c991687deefee4d033d1e7b2a97f751751a6f6648fb7a21f64`).
- **Artifacts** (verified Debian -> Windows SHA-256 parity):
  - `boot-piano-macos-v13.18-pool-120hz.img` (`224,698,368` B, `sha256: af29a06af534c19fd6da65093fce49ce36f8ff9b5b3a17c337c01a3984a7ce2b`)
  - `boot-piano-macos-v13.18-pool-60hz.img` (`224,698,368` B, `sha256: c1a9324659f4a15266180f293e3e9afd4578d1053ec07d20bfafac1d79114cd6`)
  - `build-v13.18-pool-120hz.json` (`sha256: 7e5ba0ff6d9bb4ebe8c7e6cd3b6371ffdb81004158c7a6d82b9984e676db611`)
  - `build-v13.18-pool-60hz.json` (`sha256: 52dec6394f2501283bc323119d1f2310f829c893b47358aa291a1a82fd28769a`)
