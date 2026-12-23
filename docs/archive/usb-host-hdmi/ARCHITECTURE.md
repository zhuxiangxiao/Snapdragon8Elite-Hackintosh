# Xiaomi Pad 8 Pro (`piano`, SM8750, macOS 27.3 `26C5035r`) — USB Host (`USB2`/`USB3` xHCI) + Type-C Alt-Mode / DP / HDMI Architecture

> **Target Platform**: Xiaomi Pad 8 Pro (`piano`), Qualcomm Snapdragon 8 Elite (`SM8750`, single USB Type-C port), macOS 27.3 (`26C5035r`, `arm64e`).
> **Baseline & Sole External Reference**: Rebased directly onto live Debian `$SRC` (`~/piano-macos-build/Snapdragon8Elite-Hackintosh`) using [`yzddmr6/onepluspad-2pro-macos`](https://github.com/yzddmr6/onepluspad-2pro-macos) (`erhai` v`0.7.1`) as the sole external upstream reference, combined with mainline Linux (`drivers/phy/qualcomm/phy-qcom-qmp-combo.c`, `drivers/usb/dwc3/dwc3-qcom.c`, `drivers/soc/qcom/pmic_glink_altmode.c`, `drivers/usb/typec/ucsi/ucsi_glink.c`, `drivers/usb/typec/mux/fsa4480.c`, `drivers/gpu/drm/msm/dp/`), `UniXNU/QcomDwc3`, `AsahiLinux/linux`, `acidanthera/WhateverGreen`, and `piano` board hardware bindings (`DIO4485`, `GPIO61`, `SC8541`, `PMIH010x`).
> **Design Goal**: Apply a clean, self-contained 6-patch sequence (`01..06`) directly onto live Debian `$SRC` without duplicating existing `v13.19` work (`wedgeRecover`, `TxGate`, `KeyStoreStandIn`, `PianoDpu` `DpuScale`/`SleepScanout`), while keeping `COM4`/`COM5`/`COM6` USB gadget debug default-safe and `+0 B` daily boot-arg delta.

---

## 1. End-to-End Hardware & Kernel Topology

```mermaid
flowchart TB
    subgraph PORT["Physical Type-C Port & PMIC / MUX Hardware"]
        USBC["Single USB-C Receptacle<br/>(CC1/CC2, VBUS, D+/D-, 4x HS pairs, SBU1/2)"]
        PMIC["PMIH010x PMIC + GLINK (PMIC_RTR_ADSP_APPS)<br/>0x800a Charger | 0x800b UCSI | 0x800c PAN (32 B) | PPID 0x7fd Repeater"]
        SC8541["SC8541 Charge Pump / OTG Boost<br/>(I2C 0x6a on i2c@a94000, REG_REVERSE never written, 1250 mA OTG cap)"]
        DIO["DIO4485 / FSA4480 SBU+USB Mux<br/>(QUP1 SE3 i2c@a8c000 gpio44/45 addr 0x42, Reg 0x04/0x05)"]
        GPIO61["TLMM GPIO61 (0x0f13d000)<br/>CC Orientation Witness (0=Normal, 1=Reverse)"]
        USBC --> PMIC
        USBC --> SC8541
        USBC --> DIO
        PMIC --> GPIO61
    end

    subgraph ARBITER["Power, UCSI Wake, OTG Mutual Exclusion & Mux Plane (03, 06)"]
        POWER["PianoPower.kext (Sole 0x800a/0x800b/0x800c Owner)<br/>piano_usbc_wake_attach (UsbcWake) + OtgPolicy (1250 mA / SC8541 mutex)<br/>+ piano_dio4485_set_dp_mode (thread-safe I2C + rollback)"]
        CTL["Userspace Safety Control<br/>tooling/native/piano-usbc + 4K-signed arm64e piano-usbc-ctl<br/>machdep.piano_usbc.* + lease_s Dead-Man Timer"]
        CTL --> POWER
        PMIC <--> POWER
        SC8541 <--> POWER
        DIO <--> POWER
    end

    subgraph USB["SMMU Stage-1, DWC3 Gadget <-> xHCI Host Controller Loan (01, 02, 04)"]
        SMMU["ARMPlatformStandIn (Sm8750SmmuLock) + Option A DramStage1.h<br/>XNU DRAM map via _gPhysBase/_gPhysSize/_pmap_valid_page (0x40)"]
        DWC3["PianoDwc3.kext (Default Gadget: COM4/COM5/COM6 + NCM)<br/>kAskCancel/kHoReleasing + PMIH010x repeater {0f,01,03,05}<br/>+ 8-branch GCC Sleep/Wake + PWRSTS_RET_ON GDSC"]
        USBHOST["PianoUsbHost.kext (ControllerLoan + PortManager)<br/>NubSource SPI 133/1kHz fallback + STAR 4846132 + GUCTL1<br/>USB2LPMPolicy=0 + piano_usbc_wake_attach + dock-power<br/>UsbcDrSwapBroker + UsbHostPinDPolicy + XhciPeripheralPower"]
        XHCI["PianoXhciHost.kext (427-slot AppleUSBXHCI A2 Subclass)<br/>3976 B, slots 292/419/421, interruptsOn() DAIF guard"]
        STACK["PianoUsbHostStackA2.json<br/>IOSCSIBlockCommandsDevice + HID + cdc.ncm + realtek8153patcher (5.0.0)"]
        SMMU <--> DWC3
        SMMU <--> USBHOST
        DWC3 <-->|"ControllerLoan<br/>(kAskCancel / kHoReleasing)"| USBHOST
        POWER <--> USBHOST
        USBHOST --> XHCI --> STACK
    end

    subgraph DISPLAY["DP / HDMI External Display, Audio SDP & Cursor Yield (05)"]
        DPDRV["PianoDp.kext (Store-Free Gate Clean, max HBR2 5400 Mbps)<br/>QmpComboArbiter + DpHdmiBranch (DP++/LSPCON/IRQ_HPD)<br/>+ DpEdidQuirks (RGB8/Y420) + DpAudioSdp (opt-in) -> piano_dio4485_set_dp_mode"]
        DPU["PianoDpu.kext (Live v13.19 DpuFlip + DpuCursorYield)<br/>Dekker-ordered Lock-Free DMA4 Cursor Yield/Reclaim"]
        DPDRV --> POWER
        DPDRV <--> DPU
    end
```

---

## 2. Rebased 6-Patch Series & Module Contracts

| Patch | File | `erhai v0.7.1` & Reference Basis | Key Invariants & `piano` Adaptations |
|---|---|---|---|
| **01** | [`01-piano-smmu-dram-stage1.patch`](patches/01-piano-smmu-dram-stage1.patch) | `DramStage1.h`, `Sm8750SmmuLock`, `usb-smmu-dram.patch`, `smmu-dram.patch` | **Option A `DramStage1.h`** using ONLY exported `_gPhysBase`, `_gPhysSize`, `_pmap_valid_page` (zero `_arm_vm_excluded_range` / `_arm_vm_outside_range` refs); `_sm8750_apps_smmu_owner` exported from `ARMPlatformStandIn`; SMMU fault clear on reclaim. |
| **02** | [`02-piano-dwc3-handoff-repeater-sleep.patch`](patches/02-piano-dwc3-handoff-repeater-sleep.patch) | `usb-handoff-cancel.patch`, `usb-host-repeater.patch`, `usb-sleep-clocks-gdsc.patch` | Adds `kAskCancel`/`kHoReleasing`, `PMIH010x` `{0x51=0x0f, 0x54=0x01, 0x56=0x03, 0x57=0x05}` repeater save/restore, `drainEvents()` + 8-branch GCC clock gate + `PWRSTS_RET_ON` GDSC. Omits `wedgeRecover`/`TxGate` (already in `$SRC`) & `usb-acm-rx` (keeps `kOutBytes=0x1000` for `COM4`/`COM5`/`COM6`). |
| **03** | [`03-piano-power-ucsi-wake-otg-mux.patch`](patches/03-piano-power-ucsi-wake-otg-mux.patch) | `UsbcWake.h`, `ErhaiUsbss.h`, `UsbssSwitch.h`, `ChargeModel.h` | Exports `piano_usbc_wake_attach()` (`PianoUsbcContract.h`) + `piano_dio4485_set_dp_mode()` (`PianoDio4485Mux.h` with `I2C 0x42` allowlist, unchanged short-circuit & rollback to `0x04=0x98, 0x05=0x18`), plus safe 1250 mA MCA OTG & SC8541 mutual exclusion (`REG_REVERSE` never written). |
| **04** | [`04-piano-usbhost-irq-role-dock-lpm-ncm.patch`](patches/04-piano-usbhost-irq-role-dock-lpm-ncm.patch) | `NubInterrupt.h`, `nub-interrupt`, `host-role`, `dock-power`, `session-lifecycle`, `handoff-cancel`, `lpm-ucsi-wake`, `stack-a2-match` | SPI 133 direct IRQ + 20000/100ms storm fallback + `PianoXhciHost::interruptsOn()` DAIF guard (`427`-slot `3976 B` 3-override ABI preserved); `STAR 4846132` + `GUCTL1`; self-powered PD dock + `deadline=0` attach-scoped loan; `USB2LPMPolicy=0`; `piano_usbc_wake_attach`; `realtek8153patcher: 5.0.0`; `UsbcDrSwapBroker` / `UsbHostPinDPolicy` / `XhciPeripheralPower`; retains `GPIO61` & `DIO4485`. |
| **05** | [`05-piano-dp-hdmi-audio-dpu-cursor.patch`](patches/05-piano-dp-hdmi-audio-dpu-cursor.patch) | `qmp-sm8750-dp.tbl` (HBR2 cap), `DpHdmiBranch.h`, `DpEdidQuirks.h`, `DpAudioSdp.h`, `DpuCursorYield.h`, `QmpComboArbiter.h` | Re-anchored on live `v13.19` `DpuFlip.cpp` (`DpuScale.h`/`SleepScanout.h`); `PianoDp.cpp` stays 100% store-free (delegates SBU switching to `piano_dio4485_set_dp_mode` under opt-in `piano-dp-mux=0` default); `piano-dp-audio=0` opt-in; HBR2 `5400 Mbps` cap; Dekker-ordered lock-free `DMA4` cursor yield. |
| **06** | [`06-piano-usbc-ctl-tool.patch`](patches/06-piano-usbc-ctl-tool.patch) | Native `arm64e` CLI (`piano-usbc-ctl`) | `machdep.piano_usbc.*` dead-man `--lease` CLI + `keep` signal cleanup revert (`SIGINT`/`SIGTERM`/`SIGHUP`/`SIGQUIT`) + zero-Xcode 4K signing `Makefile`. |

---

## 3. Boot-Arg Budget & Gadget Safety Contract

- **Daily Impact**: **`+0 B`** on both DarwinBoot loader line (`939–982 B` < `1008 B` / `1023 B` `LEGACY_MAX`) and `/chosen/piano-boot-args-ram` (`ERHAI-REFERENCE-AUDIT.md` §2).
- **Opt-In Runtime Policy**: `piano-usbhost=0` (default) keeps `COM4`/`COM5`/`COM6` gadget active on `PianoDwc3`. Host loans, `SET_UOR` DR-swap, `DIO4485` mux switching (`piano-dp-mux=0`), and DP audio (`piano-dp-audio=0`) require explicit boot-arg / `piano-usbc-ctl --lease` opt-in with bounded dead-man fallback.

---

## 4. Honest Remaining Hardware Verification Scope

All 6 patches pass direct read-only `$SRC` application, ASan/UBSan host tests, Darwin `arm64e` compilation, symbol import checks, ABI/frame/log gates, and 4K signing on Debian (`piano-debian`). Live SM8750 tablet verification (deferred to the Main Control Plane's attended RAM-boot schedule) is still required for:
1. Live PMIC GLINK `0x800b`/`0x800c` role/altmode transitions with physical USB3 hubs, RTL8153/8156 Ethernet dongles, USB-C-to-HDMI dongles (DP++/LSPCON), and 4K60 DP monitors.
2. Live `DIO4485` (`0x42`) mux register switching via `piano_dio4485_set_dp_mode` alongside `SC8541` (`0x6a`) charging mutual exclusion.
3. Live `PianoAudio` CoreAudio HAL graph hookup for `piano-dp-audio=1`.
