# `erhai v0.7.1` (`onepluspad-2pro-macos`) Reference & Live `$SRC` Audit (`piano` USB Host + Type-C Alt-Mode / DP / HDMI Rebase)

> **Policy & Provenance**:
> - **Sole external upstream reference**: [`yzddmr6/onepluspad-2pro-macos`](https://github.com/yzddmr6/onepluspad-2pro-macos) (`erhai` v`0.7.1`, `D:\piano-macos\reference\onepluspad-2pro-macos` / `~/piano-macos-build/reference/onepluspad-2pro-macos`), paired with mainline Linux, `UniXNU/QcomDwc3`, `AsahiLinux/linux`, `acidanthera/WhateverGreen`, and hardware/DT facts already present in live `piano` `$SRC`.
> - **Read-only baseline**: `~/piano-macos-build/Snapdragon8Elite-Hackintosh` (`v13.18` / `v13.19` local working tree) is treated as **100% read-only**. No `$SRC` git history was queried or cited; this audit reflects direct inspection of live source files, `kc273-mac17j.bin`, prebuilt kernel Mach-Os, `boot_args.py` / `build-A-bundled.json` manifests, and `erhai v0.7.1`.

---

## 1. Live Apple KC (`kc273-mac17j.bin`) & Realtek 8153/8156 Verification

Inspected `~/piano-macos-build/Snapdragon8Elite-Hackintosh/out/inputs/k273/kc/kc273-mac17j.bin` (`124,518,400` bytes, magic `0xfeedfacf`, `370` fileset entries, `391` `__PRELINK_INFO` dictionaries) via `$PIANO_K27_TREE/scripts/fileset_kc.py`, cross-checked against `tooling/k27/check-usbhost-stack.py` and `tooling/k27/kext/PianoUsbHostStackA2.json`.

| Bundle Identifier | `CFBundleVersion` | `OSBundleCompatibleVersion` | Personalities | Provider Classes | `OSBundleLibraries` / Inert Gate Verdict |
|---|---|---|---:|---|---|
| `com.apple.driver.usb.realtek8153patcher` | `"5.0.0"` | `None` | `26` | `IOUSBHostDevice` (`100%`) | `com.apple.iokit.IOUSBHostFamily` (`1.0.1`), `com.apple.kpi.{bsd,iokit,libkern,mach}` (`14.0.0`). **Zero `IOResources` or `BOOT_PROVIDERS` personalities** -> completely inert until `PianoUsbHost` creates `PianoUsbHostNub` at `piano-usbhost=6`. |
| `com.apple.driver.usb.cdc.ncm` | `"5.0.0"` | `"5.0"` | `5` | `IOUSBHostInterface` (`2`), `AppleUSBNCM11Control` (`1`), `AppleUSBNCMControl` (`2`) | `AppleUSBHostCompositeDevice` (`1.0`), `cdc` (`5.0`), `networking` (`5.0`), `IONetworkingFamily` (`3.3`), `IOReportFamily` (`1.0`), `IOUSBHostFamily` (`1.0.1`), KPIs (`14.0.0`). |
| `com.apple.driver.usb.cdc.ecm` | `"5.0.0"` | `"5.0"` | `3` | `IOUSBHostInterface` (`3`) | `AppleUSBHostMergeProperties` (`1.0`), `cdc` (`5.0`), `networking` (`5.0`), `IONetworkingFamily` (`3.2`), `IOUSBHostFamily` (`1.0.1`), KPIs (`14.0.0`). |
| `com.apple.driver.usb.ethernet.asix` | `"5.0.0"` | `"5.0"` | `18` | `IOUSBHostDevice` (`9`), `IOUSBHostInterface` (`9`) | `AppleUSBHostCompositeDevice` (`1.0`), `networking` (`5.0`), `IONetworkingFamily` (`3.2`), `IOUSBHostFamily` (`1.0.1`), KPIs (`14.0.0`). |
| `com.apple.driver.usb.networking` | `"5.0.0"` | `"5.0"` | `0` | `[]` | Shared library (`IONetworkingFamily` `3.3`, `IOUSBHostFamily` `1.0.1`, KPIs `14.0.0`). |
| `com.apple.iokit.IOSCSIBlockCommandsDevice` | `"565.60.2"` | `"1.0.0"` | `2` | `IOSCSIPeripheralDeviceNub` (`2`) | `IOSCSIArchitectureModelFamily` (`1.0.0`), `IOStorageFamily` (`1.0.0`), KPIs (`8.9.9`). Required by `check-usbhost-stack.py:44-47`. |
| `com.apple.driver.usb.AppleUSBXHCI` | `"1.2"` | `"1.2"` | `0` | `[]` | Base class for `PianoXhciHost` (Path A2, 427-slot vtable ABI `abi-26C5035r-mac17j.json`). |
| `com.apple.iokit.IOUSBHostFamily` | `"1.2"` | `"1.0.1"` | `2` | `IOResources` (`AppleUSBHostResources`, `AppleUSBHostResourcesTypeC`) | `PianoUsbHostStackA2.json` overrides `IOResourceMatch` to `"PianoUsbHostStack"` on both personalities (plus `IOUSBMassStorageResource`). |

### `com.apple.driver.usb.realtek8153patcher` Exact Personality Audit (`26` Entries)

All 26 `IOKitPersonalities` keys:
`Acer`, `Asus`, `Belkin`, `Clevo`, `Club3D`, `D-Link`, `Dell`, `Elecom`, `Gopod`, `IOI`, `LG`, `Lenovo`, `Linksys`, `Luxshare`, `Nvidia`, `PioneerDJ`, `Realtek`, `Samsung`, `Satechi`, `TP-Link`, `TRENDnet`, `Telaum`, `Toshiba`, `Twinhead`, `Xiaomi`, `dynabook`.

- Every entry sets `IOClass = "AppleUSBRealtek8153Patcher"`, `IOProviderClass = "IOUSBHostDevice"`, `IOProbeScore = 11000`.
- Notable verified VID/PID entries:
  - `Realtek`: `idVendor = 3034` (`0x0bda`), `idProductArray = [32848, 32851, 32854, 33106, 33107, 33109, 33110]` (`0x8050, 0x8053, 0x8056, 0x8152, 0x8153, 0x8155, 0x8156`).
  - `Xiaomi`: `idVendor = 10007` (`0x2717`), `idProduct = 17` (`0x0011`).
- **Gate Compliance (`tooling/k27/check-usbhost-stack.py`)**:
  - `BOOT_PROVIDERS` checked by `check-usbhost-stack.py:39` are `{IOPlatformExpertDevice, IOPlatformDevice, IOService, AppleARMIODevice, IODTNub}`. Neither `realtek8153patcher` (`IOUSBHostDevice`) nor `cdc.ncm`/`cdc.ecm`/`ethernet.asix` (`IOUSBHostDevice` / `IOUSBHostInterface` / `AppleUSBNCM*Control`) nor `IOSCSIBlockCommandsDevice` (`IOSCSIPeripheralDeviceNub`) matches `IOResources` or any `BOOT_PROVIDERS` class.
  - Because `erhai`'s `drivers/soc/usb/host/stack-a2-match.patch` adds `"com.apple.driver.usb.realtek8153patcher": "5.0.0"` to `PianoUsbHostStackA2.json`'s `"libraries"`, Realtek RTL8153/RTL8156 USB Ethernet dongles (including Xiaomi's `0x2717:0x0011` and Realtek's `0x0bda:0x8153`/`0x8156`) automatically switch into ECM/NCM mode once `PianoXhciHost` enumerates them, while adding **zero** boot-time personalities and passing `check-usbhost-stack.py` cleanly.

---

## 2. Legacy `1023 B` `legacy_clip()` & `/chosen/piano-boot-args-ram` Boot-Arg Budget Audit

Inspected `tooling/adt/boot_args.py` and `tooling/bootimg/build-ram-images.py` on live Debian `$SRC`:

- **Limits (`tooling/adt/boot_args.py`)**:
  - `LINE_MAX = 1000` (plain un-split cap `999`)
  - `LONG_LINE_MAX = 1008` (loader command line cap when `piano-long-boot-args=1` is present)
  - `LEGACY_MAX = 1023` (`legacy_clip(full)` cap in DarwinBoot/ADT handoff)
  - `MERGED_MAX = 4095` (combined kernel boot-args budget after XNU merges `/chosen/piano-boot-args-ram`)
  - `KEEP = ('piano-reset-after', 'piano-reset-to', 'piano-boot-guard', 'piano-extra-ram-stage', 'piano-boot-args')`
  - Behavior: When `piano-long-boot-args=1` is present, `boot_args.fit(args, 'ram', reserve=len(' sheng-smp=1'))` keeps `LEGACY_READERS` and `KEEP` tokens on the loader line (`<= 1008 B`) and moves `piano-*` / `native-gop-display-*` tokens accepted by `movable_long()` into the ADT property `/chosen/piano-boot-args-ram`.

### Measured Live `build-A-bundled.json` Byte Budgets (`$SRC/out/*/build-A-bundled.json`)

| Image Build | `cmdline_1cpu` | `cmdline_8cpu` | `piano-boot-args-ram` Tail | Merged (`boot_args_8cpu`) | `legacy_clip(boot_args_8cpu)` | Headroom to `1023 B` |
|---|---:|---:|---:|---:|---:|---:|
| `ram-v13.18-pool-120hz` | `964 B` | `969 B` | `1858 B` | `2828 B` | `1008 B` | `15 B` |
| `ram-v13.18-pool-60hz` | `964 B` | `969 B` | `1856 B` | `2826 B` | `1008 B` | `15 B` |
| `ram-v13.19-rc2-pool-120hz` | `941 B` | `946 B` | `1925 B` | `2872 B` | `1021 B` | `2 B` |
| `ram-v13.19-vg8-120hz` | `959 B` | `964 B` | `1992 B` | `2957 B` | `1019 B` | `4 B` |
| `ram-v13.19-vg9-120hz` | `939 B` | `944 B` | `1992 B` | `2937 B` | `1019 B` | `4 B` |

### `boot_args.fit()` Simulation on Live `v13.18` Daily Baseline

Running `boot_args.fit(args, 'ram', reserve=len(' sheng-smp=1'))` against the exact `ram-v13.18-pool-120hz` token list:

| Configuration | Added Bytes | Loader `1cpu` / `8cpu` | Tail (`piano-boot-args-ram`) | Merged `8cpu` | Headroom to `1023 B` (Loader) / `4095 B` (Merged) |
|---|---:|---:|---:|---:|---|
| **Daily Default (`v13.18` invariant)** | **`+0 B`** | `982 B` / `987 B` | `1840 B` | `2828 B` | **`36 B`** to `1023 B` (`21 B` to `1008 B`) / `1267 B` to `4095 B` |
| + Opt-in USB Host H4/H6 (A1): `piano-usbhost=4 piano-usbhost-handoff=6 piano-usbhost-back=300` | `+62 B` | `982 B` / `987 B` (`+0 B`) | `1903 B` | `2891 B` | `36 B` to `1023 B` / `1204 B` to `4095 B` |
| + Opt-in USB Host H4/H6 + A2 + `sinkhost` (`piano-usbhost-a2=1 piano-usbhost-sinkhost=1`) | `+106 B` | `982 B` / `987 B` (`+0 B`) | `1947 B` | `2935 B` | `36 B` to `1023 B` / `1160 B` to `4095 B` |
| + Opt-in USB Host + DP + DP Audio (`piano-dp=1 piano-dp-audio=1`) | `+134 B` | `982 B` / `987 B` (`+0 B`) | `1975 B` | `2963 B` | `36 B` to `1023 B` / `1132 B` to `4095 B` |
| + Full Arbiter Switches (`own-bus`, `usbc-source=1`, `usbc-drswap=1`, `dp-lanes=2`) | `+213 B` | `982 B` / `987 B` (`+0 B`) | `2054 B` | `3042 B` | `36 B` to `1023 B` / `1053 B` to `4095 B` |

**Result**: Daily builds incur **`+0 B`** impact on both the loader command line and `/chosen/piano-boot-args-ram` (`PIANO_EXTRA_ARGS=""`). When opt-in `piano-usbhost*` / `piano-dp*` / `piano-usbc-*` flags are supplied at image build time (`build-ram-images.py` / `build-dp-test-images.sh`), `movable_long()` routes 100% of them into `/chosen/piano-boot-args-ram`, leaving the loader line untouched (`+0 B`, `<= 987 B`) and leaving `> 1 KiB` headroom below `MERGED_MAX = 4095 B`.

---

## 3. Kernel Symbol Export Audit (`$PIANO_K27_TREE/out/k27/*.macho`)

Verified via `llvm-nm` across all 7 kernels (`kernel-k27-0066-native.macho` through `kernel-k273-0079-s0001-v13.17-native.macho`):

| Symbol | Export Status (All 7 Kernels) | Used in Live `$SRC` | Impact on Patch 01 (`DramStage1.h`) |
|---|---|---|---|
| `_gPhysBase` | **Exported (`S`)** | `PianoDpu/DpuFlip.cpp:47` | Used as primary lower bound of XNU managed DRAM. |
| `_gPhysSize` | **Exported (`S`)** | `PianoDpu/DpuFlip.cpp:47` | Used as extent of XNU managed DRAM (`gPhysBase + gPhysSize`). |
| `_pmap_valid_page` | **Exported (`S`)** | `PianoDpu/DpuFlip.cpp:49` | Used to enumerate valid physical `ppnum_t` DRAM runs (excludes carveouts/ramoops/MMIO). |
| `_arm_vm_excluded_range` | **ABSENT (`0` matches)** | Nowhere | **Cannot be used** (`check-kext-imports.py` / KC link would fail). |
| `_arm_vm_outside_range` | **ABSENT (`0` matches)** | Nowhere | **Cannot be used** (`check-kext-imports.py` / KC link would fail). |

**Architectural Lock (Option A `DramStage1.h`)**: Unlike `erhai`'s `drivers/common/smmu/DramStage1.h` (which calls `excluded` and `outside` callbacks backed by XNU's `_arm_vm_excluded_range`/`_arm_vm_outside_range`), `piano`'s Option A `DramStage1.h` constructs the Stage-1 SMMU RAM map solely from exported `_gPhysBase`, `_gPhysSize`, and page-by-page `_pmap_valid_page(pn)` sweeps (merging contiguous valid `4 KiB` pages into `1 GiB` / `2 MiB` blocks and `4 KiB` PTEs while preserving `2 GiB` / `4 GiB` low-window probe where applicable).

---

## 4. `erhai v0.7.1` -> Live Debian `$SRC` Rebase Mapping (Patches `01`..`06`)

Inspected live `$SRC` packages (`ARMPlatformStandIn`, `PianoDwc3`, `PianoPower`, `PianoUsbHost`, `PianoXhciHost`, `PianoDp`, `PianoDpu`, `NativeGopDisplay`, `tooling/k27/*`) against `D:\piano-macos\reference\onepluspad-2pro-macos`.

### Patch-by-Patch Status & Exact Provenance

| Patch | Goal | Already Present in Live `$SRC` (Do NOT Re-Port) | To Port / Adapt from `erhai v0.7.1` + Helper Modules | Explicit Omissions / `piano`-Specific Anchors |
|---|---|---|---|---|
| **`01-piano-smmu-dram-stage1.patch`** | Dynamic Stage-1 SMMU DRAM mapping + cross-kext Apps SMMU CB lock (`0x40` DWC3/xHCI) | `ARMPlatformStandIn` already builds `KeyStoreStandIn.cpp`, `SepManagerStandIn.cpp`, `DiagnosticDataStandIn.cpp`, `UsbCableKeys.cpp` (`tooling/k27/build-native-standin.sh`). `SmmuStream.h` (`PianoDwc3`) & `SmmuIdentity.h` (`PianoUsbHost`) already exist with hardcoded `2..64 GiB` `kIdentityEntries=64`. | Port `erhai` `drivers/common/smmu/{Sm8750SmmuLock.h,Sm8750SmmuLock.cpp,DramStage1.h}` + `drivers/common/platform/ARMPlatformStandIn.json` + `drivers/soc/usb/patches/usb-smmu-dram.patch` + `drivers/soc/usb/host/smmu-dram.patch` (`Sm8750AppsSmmuGuard`, `ARMPlatformStandIn.json` library exports). | **Option A `DramStage1.h`** only (`_gPhysBase`/`_gPhysSize`/`_pmap_valid_page`; omit `_arm_vm_excluded_range`/`_arm_vm_outside_range`). Wire `com.unixnu.driver.ARMPlatformStandIn` library dependency into `PianoDwc3.json` & `PianoUsbHost.json`. |
| **`02-piano-dwc3-handoff-repeater-sleep.patch`** | Clean gadget->host cancellation, repeater save/restore on loan, 8-branch sleep/wake safety & GDSC retention | **`wedgeRecover()`** (`PianoDwc3.cpp:2237,2375`), **`TxGate` + `IOBasicOutputQueue`** (`Ncm.h`, `PianoUsbNet.cpp`), **`drainEvents(bool)`** (`Dwc3Gadget.h:241,336,354,655`), **`sleepDisconnect()` skeleton** (`Dwc3Gadget.h:325`: `halt(100); busReset(false);`). `UsbHandoff.h` has `kAskState/Release/Reclaim`. `glueClocked()` (`PianoDwc3.cpp:1192`) checks 4 words (`gdsc, master, cfgNoc, aggre`). | Port `kAskCancel` & `kHoReleasing` (`erhai` `usb-handoff-cancel.patch` -> `UsbHandoff.h`, `PianoDwc3.cpp`); `PMIH010x` repeater save/restore across loan (`erhai` `usb-host-repeater.patch` + `usb-shared.patch`); `sleepDisconnect()` upgrade (`endXfer` + `halt(250)`), **8-branch** GCC gate (`kSleepBranches`), `PWRSTS_RET_ON` (`1u<<30`) GDSC retention, and `SleepPowerHal` (`erhai` `usb-sleep-clocks-gdsc.patch`). | **Explicitly omit** `wedgeRecover` (`usb-wedge-recovery.patch`) & `TxGate` (`usb-output-queue.patch`) — already present. **Explicitly omit** `usb-acm-rx.patch` (`ep[out].mps` single-packet queuing; live `Dwc3Gadget.h:250` keeps `Layout::kOutBytes = 0x1000` for `COM4`/`COM5`/`COM6` stability). Use `piano` `kRepTune` `{0x0f, 0x01, 0x03, 0x05}` (`[0x51,0x54,0x56,0x57]`). |
| **`03-piano-power-ucsi-wake-otg-mux.patch`** | Event-driven UCSI wake, safe Xiaomi MCA + SC8541 OTG mutual exclusion, thread-safe `DIO4485` SBU/DP I2C mux | `PianoPower` already owns `0x800a`/`0x800b`/`0x800c` (`PianoUsbcRelay.cpp`, `UsbcObservation.h`, `ChargeContract.h`), `PianoMca.c/.h` (`0x201a OTG_CFG`, `0x200d`, `0x200e`, `0x21020`), `ChargePumpImpl.h` (`Sc8541` on `i2c@a94000` `0x6a`), `Gauge.h` (`I2cBus` bitbang), `ownBus` reporting (`PianoPower.cpp:214`). | Port `UsbcWake` (`piano_usbc_wake_attach` from `erhai` `drivers/soc/power/UsbcWake.h` + `ErhaiPower.cpp`); add safe OTG 5 V control (`<= 1250 mA` cap, `PIANO_MCA_OTG_CFG` + SC8541 `Sc8541::stop`/mutual exclusion so boost and buck-charge pump never collide); add thread-safe `piano_dio4485_set_dp_mode` on `i2c@a8c000` (`gpio44`/`gpio45`, `0x42`, `kMuxIdDio4485 = 0xf6`, `0x04`/`0x05`). | Extend `Gauge.h:103` write allowlist from `address == 0x6a` to permit `{0x6a, 0x42}` (keeping fuel gauges `0x55` read-only). Replace `erhai` OPLUS `qcom_battmgr` OTG (`{0x33, 17/18/64/24}`) & `Wcd9390.h` (`0x0e`) with Xiaomi MCA + SC8541 + `DIO4485`. |
| **`04-piano-usbhost-irq-role-dock-lpm-ncm.patch`** | Production USB Host IRQ gating, DWC3 2.00a host quirks, dock/PD VBUS policy, Realtek NCM/ECM matching, C0/C1 + Pin D arbiter | `ControllerLoan.h` already has `diagnostic`, `deadline`, `fault`, `LoanPhase::held`. `PortRole.h:96` has `hostGate(fresh, v, sinkHost)`. `PianoXhciHost.cpp` overrides vtable slots `292`/`419`/`421` (`abi-26C5035r-mac17j.json`). `PianoUsbHostStackA2.json` already carries `IOSCSIBlockCommandsDevice` + 3 HID fallbacks. | Port `NubInterrupt.h` (`NubSource` SPI 133 gate) + `PianoXhciHost::interruptsOn()` (`mrs %0, daif`) (`erhai` `nub-interrupt.patch`); `STAR 4846132` (`kDwc31Version200a` `GCTL.DSBLCLKGTNG`) + `GUCTL1.RESUME_OPMODE_HS_HOST` (`host-role.patch`); `dock-power.patch` (`v.vbus >= 0` vs `sinkHost`), `session-lifecycle.patch` (`diagnosticSeconds`), `handoff-cancel.patch` (`kAskCancel`), `USB2LPMPolicy=0` + `piano_usbc_wake_attach` (`lpm-ucsi-wake.patch`), `"com.apple.driver.usb.realtek8153patcher": "5.0.0"` (`stack-a2-match.patch`); integrate `UsbcDrSwapBroker.h` (C0/C1), `UsbHostPinDPolicy.h`, `XhciPeripheralPower.h`. | Retain `piano` `kGpioOrientation = 61` (`erhai` deleted `gpio61`); retain `PMIH010x` `[0x51,0x54,0x56,0x57] = {0x0f,0x01,0x03,0x05}`; keep `check-usbhost-stack.py` green. |
| **`05-piano-dp-hdmi-audio-dpu-cursor.patch`** | Full Type-C DP/HDMI Alt-Mode bring-up, QMP Pin C/D arbiter, DP++/LSPCON, CTA EDID quirks, opt-in DP Audio, DPU `DMA4` cursor yield | `PianoDp` (`DpHw.h`, `DpPort.h`, `DpEdid.h`, `DpLinkTrain.h`, `DpHotplug.h`, `DpExternalModes.h`, `DpQmpPhy.h`, `DpSurvey.h`, `DpFake.h`, `PianoDp.cpp`) exists at read-only D1/D2/D6 (`build-native-piano-dp.sh:22-27` enforces store-free grep gate!). `DpuFlip.cpp` at `v13.19` (`kPianoDpuFlipVersion 2u` L708, `flipRun` L787, `DpuHw.h:74` `DMA4`/`DMA5`). `NativeGopDisplay.cpp:3787` (`DisplayPortCount`). | Pair `erhai` `drivers/soc/dp/` portable updates (`qmp-sm8750-dp.tbl` PHY tables capped to `piano` `5400 Mbps` HBR2) + `drivers/soc/display/dpu/{erhai-dpu.patch,SleepScanout.h}` with local helper modules: `QmpComboArbiter.h` (Stage C2 `DP_COM` `0x088e8000` refcount), `DpHdmiBranch.h`, `DpEdidQuirks.h`, `DpAudioSdp.h` (opt-in `piano-dp-audio=1`, default `0`), `DpuCursorYield.h` (wait-free atomic `DMA4` cursor yield for 2-pipe 4K60), and `NativeGopDisplay` (`GopDpHead` dual-display binding). | Update `tooling/k27/build-native-piano-dp.sh` store-free check cleanly when TX/AUX store path lands (keep D1 survey header store-free or exempt DP TX/AUX HAL); preserve `piano` `kRateMaxMbps = kRateHbr2` (`5400 Mbps`); enforce `v13.19` `DpuFlip` anchor compatibility. |
| **`06-piano-usbc-ctl-tool.patch`** | Userspace control CLI for `machdep.piano_usbc.*` arbiter switches & dead-man lease | `tooling/native/` has no `piano-usbc/` tool yet. | Add `tooling/native/piano-usbc/` from `D:\piano-macos\docs\usb-host-hdmi\arbiter\piano-usbc-ctl.c` + build script + host test (`test_piano_usbc_ctl_host.sh`). | Stage & sign 4K Mach-O + trustcache entry when building USB-C userspace image. |

---

## 5. `erhai` (`OnePlus Pad 2 Pro`) vs `piano` (`Xiaomi Pad 8 Pro`) Board Delta Summary

| Subsystem | `erhai` (`onepluspad-2pro-macos` v`0.7.1`) | `piano` (`UniXNU-xiaomipad8pro` Live Target) | Mandatory Rebase Action |
|---|---|---|---|
| **SBU / Orientation I2C Mux** | `WCD9395` (`qcom,wcd9395-usbss`, `i2c3` addr `0x0e`, `drivers/soc/dp/Wcd9390.h`, `erhai-usb-host.patch`) | `DIO4485` (`dioo,dio4485`, `i2c@a8c000` QUP1 SE3 GPIOs `44`/`45`, addr `0x42`, `kMuxIdDio4485 = 0xf6`, `0x04`/`0x05`) | Implement thread-safe `piano_dio4485_set_dp_mode` via `Gauge.h` `I2cBus` (allowlist `0x42` + `0x6a`); ignore `Wcd9390.h`. |
| **Type-C Orientation GPIO** | No orientation GPIO (`erhai-usb-host.patch` removes `kGpioOrientation = 61`) | **TLMM `GPIO61` kept** (`kGpioOrientation = 61`, pull-down input, high = reverse, alongside PAN & QMP witnesses) | Preserve `kGpioOrientation = 61` across `UsbHostHw.h`, `UsbHostSurvey.h`, `DpSurvey.h`, `PianoUsbHost.cpp`, `PianoDp.cpp`. |
| **eUSB2 Repeater (`PMIH010x`, `PPID 0x7fd`) Tuning** | `{0x51=0x0b, 0x53=0x07, 0x54=0x04, 0x57=0x03}` (`erhai-usb.patch`, `erhai-usb-host.patch`) | **`{0x51=0x0f, 0x54=0x01, 0x56=0x03, 0x57=0x05}`** on regs `{0x51, 0x54, 0x56, 0x57}` (`UsbHostHw.h:144-147`) | Keep `piano` `kRepTune` register tuple & values for host save/restore (`0f/01/03/05`). |
| **OTG 5 V Boost & Charge Pump** | OPLUS `qcom_battmgr` (`{0x33, 17/18/64/24}`, `ERHAI_OTG_BOOST_MA`, `ChargeLevers.h`, `ErhaiPower.cpp`) | Xiaomi **MCA** (`0x201a OTG_CFG = {0,1,-1,-1}`, `0x200d OTG_BOOST`, `0x200e OTG_GATE`, `0x21020 OTG_PLUGIN`) + **SC8541** (`0x6a` on `i2c@a94000`) | Implement MCA OTG boost with strict **SC8541 mutual exclusion** (`reverseVbusActive` blocks buck-pump & DR-swap conflicts) and safe **`1250 mA`** OTG cap. |
| **DP Maximum Link Rate** | `8100 Mbps` (`HBR3` in `qmp-sm8750-dp.tbl:21` and `erhai/DpHw.h`) | **`5400 Mbps` (`kRateHbr2`, `PianoDp/DpHw.h:119`)** | Keep `kRateMaxMbps = 5400` (`HBR2`); enforce 2-lane Pin D `8.64 Gbps` budget (`DpEdidQuirks.h`) cleanly without `HBR3`. |
| **USB Debug Console (`COM4`/`COM5`/`COM6`)** | Serial / NCM / HID test workflow (`erhai-usb.patch` enables `usb-acm-rx` single-packet RX) | Default daily **`piano-usb=2`** gadget must remain rock-solid (`+0 B` daily boot-arg delta; `kOutBytes = 0x1000` kept) | Omit `usb-acm-rx` in Patch 02; default `piano-usbhost=0` / `piano-dp=0`; keep `PianoDwc3` gadget owner until opt-in loan. |
