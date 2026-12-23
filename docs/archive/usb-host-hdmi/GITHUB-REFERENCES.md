# Open-Source Hardware & Architecture Reference Dossier (`piano` USB Host + Type-C Alt-Mode / DP / HDMI)

> **Provenance & Scope**: All register bases, offsets, bitfields, data layouts, and state-machine sequences below are derived strictly from:
> 1. **`onepluspad-2pro-macos` (`erhai` v`0.7.1`)** — sole external SM8750/macOS upstream reference (`D:\piano-macos\reference\onepluspad-2pro-macos`: `drivers/common/smmu/{DramStage1.h,Sm8750SmmuLock.h}`, `drivers/soc/usb/patches/*`, `drivers/soc/usb/host/*`, `drivers/soc/power/{UsbcWake.h,UsbcPan.h,ChargeLevers.h,ErhaiPower.cpp}`, `drivers/soc/dp/{DpHw.h,DpPort.h,DpEdid.h,DpLinkTrain.h,DpHotplug.h,DpExternalModes.h,DpQmpPhy.h,qmp-sm8750-dp.tbl}`, `drivers/soc/display/dpu/*`),
> 2. **Live `piano` baseline `$SRC` hardware headers** (`package/PianoDwc3/PianoUsbHw.h`, `package/PianoUsbHost/UsbHostHw.h`, `package/PianoDp/{DpHw.h,DpPort.h,DpEdid.h,DpFake.h,DpSurvey.h}`, `package/PianoDpu/DpuHw.h`, `package/PianoPower/{PianoMca.h,PianoMca.c,ChargePump.h,QcomGlink.h}`, `dts/piano.dts`),
> 3. **`UniXNU/QcomDwc3`** (`~/piano-macos-build/unixnu-research/QcomDwc3`: `QcomDwc3.cpp`, `QcomQmpUsb3.h`, `QcomEusb2Phy.h`, `QcomUcsi.h`),
> 4. **Mainline Linux** (`phy-qcom-qmp-combo.c`, `dwc3-qcom.c`, `pmic_glink_altmode.c`, `ucsi_glink.c`, `fsa4480.c`, `drm/msm/dp/{dp_reg.h,dp_catalog.c,dp_audio.c}`, `drm_dp_dual_mode_helper.{h,c}`),
> 5. **`AsahiLinux/linux`** (`tipd` / `tps6598x` + `apple,dcp`),
> 6. **`acidanthera/WhateverGreen`** (LSPCON, connector-type patching, EDID overrides, RGB vs YCbCr).

---

## 1. Mainline Linux & Qualcomm SM8750 Hardware Reference

### 1.1 MMIO Memory Map & Interrupt / Clock / SMMU Topology (SM8750 `piano`)

| Block | DT / Hardware Address | Size | Key Clocks / GDSC / IRQ / SMMU | Verified Source |
|---|---|---:|---|---|
| **DWC3 / xHCI Core** (`usb@a600000`) | `0x0a600000` (xHCI `0x0000..0x7fff`; DWC3 globals `+0xc100`) | `0x100000` (QSCRATCH `+0xf8800`) | SPI `133` (INTID `165`), SMMU stream `0x40` (`DramStage1` + `Sm8750AppsSmmuGuard` S1 WB-IS CB for DWC3/xHCI) | `UsbHostHw.h`, `PianoUsbHw.h`, `QcomDwc3.cpp`, `erhai` `DramStage1.h` |
| **QSCRATCH Glue** | `0x0a6f8800` (`kDwc3 + 0xf8800`) | — | `GENERAL_CFG +0x08`, `HS_PHY_CTRL +0x10`, `SS_PHY_CTRL +0x30`, `EXTRA_INP` | `UsbHostHw.h`, `dwc3-qcom.c` |
| **QMP USB3/DP Combo PHY** (`phy@88e8000`) | `0x088e8000` | `0x4000` | `USB3_PHY` GDSC (`GCC +0x50018`), `aux` (`0x39064`), `com_aux` (`0x39068`), `pipe` (`0x3906c`), `BCR`s `0x50000` / `0x50008`, `TCSR` clkref | `UsbHostHw.h`, `DpHw.h`, `erhai` `qmp-sm8750-dp.tbl` |
| **DP0 Controller** (`displayport-controller@af54000`) | AHB `0x0af54000`, AUX `0x0af54200`, LINK `0x0af55000`, P0 `0x0af56000`, P1 `0x0af57000` | per-block | Parent `MMCX` + MDSS GDSC; MDSS hwirq `12` (MDSS SPI `83`); no SMMU stream of its own (DPU `0x800` fetches); `piano` max rate `5400 Mbps` (`HBR2`, vs `erhai` `8100 Mbps`) | `PianoDp/DpHw.h`, `erhai` `DpHw.h` |
| **DISPCC DP Clocks** (`clock-controller@af00000`) | `0x0af00000` | `0xa000` | Branches: `LINK 0x804c`, `ROUTER 0x8050`, `LINK_INTF 0x8054`, `CRYPTO 0x8058`, `PIXEL0 0x805c`, `PIXEL1 0x8060`, `AUX 0x8064`; RCGs: `LINK 0x81e8`, `LINK_DIV 0x8200`, `PIXEL0 0x8204`, `PIXEL1 0x821c`, `AUX 0x8234` | `PianoDp/DpHw.h` |
| **DIO4485 / FSA4480 SBU Mux** (`typec-mux@42`) | I2C3 `i2c@a8c000` (`QUP1 SE3`, GPIOs `44`/`45`), 7-bit addr `0x42` | I2C | `0x00=0xf6` (`DIO4485`), `0x04` enable, `0x05` select, `0x07` status1, `0x12` function enable, `0x1e` reset (note: `erhai` uses `WCD9395` `0x0e` instead) | `UsbHostHw.h`, `PianoDp/DpHw.h`, `fsa4480.c` |
| **PMIC Type-C & eUSB2 Repeater** | `PMIH010x` SID `7` Type-C (`+0x600`), Repeater `@0xfd00` (PPID `0x7fd`) | SPMI | Type-C: `+0x06` snk, `+0x08` src, `+0x0a` SM, `+0x0b` misc, `+0x44` mode; Repeater: `0x08` status, `0x46` enable, `0xe8` `FORCE_EN_5` b6, `0xed` `FORCE_VAL_5` b6; `piano` tuning `[0x51,0x54,0x56,0x57] = {0x0f,0x01,0x03,0x05}` | `UsbHostHw.h`, `QcomEusb2Phy.h` |
| **GPIO61 Orientation** (`piano` only) | `TLMM 0x0f100000 + 61 * 0x1000` (`+0x0` cfg, `+0x4` io) | `0x1000` | Input pull-down (`0x4` b0 high = `reverse`, low = `normal`; kept on `piano`, removed on `erhai`) | `UsbHostHw.h:25` |
| **DPU DP Scanout Arena** | MDP `INTF_0`, `INTF_3`, `CTL1`, `LM4/LM5`, `PP4/PP5`, `MERGE_3D_2` | — | SMMU SID `0x800`; `DMA4` (`kPipes[8]`) / `DMA5` (`kPipes[9]`) cursor-capable SSPPs (2-pipe needed for width `> 2560`, e.g. 4K60) | `PianoDpu/DpuHw.h:71-77`, `erhai` `DpHw.h` |

---

### 1.2 QMP Combo PHY v8 Register Map & Combo Mode Switching (`phy-qcom-qmp-combo.c` + `erhai` `qmp-sm8750-dp.tbl`)

SM8750 (`qmp_combo_offsets_v8`, `erhai` `drivers/soc/dp/qmp-sm8750-dp.tbl`) places blocks inside the `0x4000` PHY aperture:
- `DP_COM`: **`+0x0000`**
- `USB3_SERDES`: **`+0x1000`** | `USB3_PCS`: **`+0x1e00`** (`PCS_STATUS1 +0x14` = `+0x1e14`, `b6 = PHYSTATUS`) | `USB3_PCS_USB`: **`+0x2100`**
- `DP_SERDES`: **`+0x3000`** (`CMN_STATUS +0x2c8` b0 `freq_done` b1 `pll_locked`, `C_READY_STATUS +0x2f0` b0 `ready`)
- `DP_TX_A`: **`+0x3400`** | `DP_TX_B`: **`+0x3800`** (`tx_swing +0x14`, `tx_pre_emphasis +0x0c` per `erhai` `qmp-sm8750-dp.tbl:25-26`)
- `DP_PHY`: **`+0x3c00`** (`VCO_DIV +0x0070` per `erhai` `qmp-sm8750-dp.tbl:24`, `CFG +0x10`, `CFG_1 +0x14`, `PD_CTL +0x18`, `MODE +0x1c`, `AUX_CFG0..9 +0x20..+0x44`, `AUX_INTERRUPT_STATUS +0xe0`, `STATUS +0xe4`)

#### `DP_COM` (`phy-qcom-qmp-dp-com-v3.h`, shared USB3 + DP block at `+0x0000`)

| Offset | Register | Key Bits & Programming Values |
|---:|---|---|
| `+0x00` | `DP_COM_PHY_MODE_CTRL` | `BIT(0)` = `USB3_MODE`, `BIT(1)` = `DP_MODE`: **`0x01`** USB3-only, **`0x02`** DP 4-lane (Pins C/E), **`0x03`** USB3 + DP 2-lane combo (Pins D/F) |
| `+0x04` | `DP_COM_SW_RESET` | Clear `BIT(0)` after `TYPEC_CTRL` / `PHY_MODE_CTRL` setup (pulsed ONLY on `0 -> 1` common bring-up!) |
| `+0x08` | `DP_COM_POWER_DOWN_CTRL` | `BIT(0)` = `SW_PWRDN` (set `1` to enable power) |
| `+0x0c` | `DP_COM_SWI_CTRL` | Clear bits `1:0` during `com_init` |
| `+0x10` | `DP_COM_TYPEC_CTRL` | `BIT(1)` = `SW_PORTSELECT_MUX` (software select), `BIT(0)` = `SW_PORTSELECT_VAL` (`0` = normal, `1` = reverse) |
| `+0x14` | `DP_COM_TYPEC_PWRDN_CTRL` | Unused/reserved on v8 COM power control |
| `+0x1c` | `DP_COM_RESET_OVRD_CTRL` | `BIT(0)` `DP_PHY_RESET`, `BIT(1)` `DP_PHY_RESET_MUX`, `BIT(2)` `USB3_PHY_RESET`, `BIT(3)` `USB3_PHY_RESET_MUX` |

#### Combo Reference-Counting State Machine (`phy-qcom-qmp-combo.c` -> `QmpComboArbiter.h` & `UsbHostPinDPolicy.h`)
- Mainline Linux protects `DP_COM`, clocks, GDSC, and resets with `qmp->phy_mutex` and reference counts (`init_count`, `usb_init_count`):
  1. First entrant (`0 -> 1`): enables `USB3_PHY` GDSC + `aux`/`com_aux`/`TCSR` clkref, writes `DP_COM_POWER_DOWN_CTRL`, `DP_COM_TYPEC_CTRL`, `DP_COM_PHY_MODE_CTRL`, clears `DP_COM_SW_RESET` once.
  2. **Pins C/E (4-lane DP, USB2-only)**: `DP_COM_PHY_MODE_CTRL = 0x02` (`DP_MODE`), `DIO4485` `0xe0` / `0x00|0x60` (or `0xf8` / `0x18|0x78` when `dio_usb=1`), DWC3 QSCRATCH `GENERAL_CFG +0x08` in UTMI-as-PIPE mode so USB2 host continues operating.
  3. **Pins D/F (2-lane DP + 1-lane USB3 SS)**: `DP_COM_PHY_MODE_CTRL = 0x03` (`USB3_MODE | DP_MODE`); second entrant (`1 -> 2`) attaches or upgrades `0x01 -> 0x03` **without** pulsing `DP_COM_SW_RESET`, GCC BCRs, or resetting peer resets; partial departure (`2 -> 1`) parks only the departing half.

---

### 1.3 DWC3 Glue (`dwc3-qcom.c`) & xHCI Controller Roles

- `GCTL (+0xc110)`: `PRTCAPDIR` `[13:12]` = `1` Host, `2` Device, `3` OTG; `CORESOFTRESET` `BIT(11)`; `DSBLCLKGTNG` `BIT(0)` (also `STAR 4846132` workaround for `kDwc31Version200a` in `erhai` `host-role.patch`).
- `GSTS (+0xc118)`: `CURMOD` `[1:0]` (`0` Device, `1` Host).
- `QSCRATCH (+0xf8800)` (clocked-only writes! Enforced by `UsbSleep.h` and `erhai` `usb-sleep-clocks-gdsc.patch` 8-branch GCC clock gate `kSleepBranches` + `PWRSTS_RET_ON`):
  - `GENERAL_CFG (+0x08)`: `UTMI-as-PIPE` bits (`b8` clock-off gate, `b0 | b3`).
  - `HS_PHY_CTRL (+0x10)`: `BIT(20)` `UTMI_OTG_VBUS_VALID`, `BIT(28)` `SW_SESSVLD_SEL`.
  - `SS_PHY_CTRL (+0x30)`: `BIT(24)` `LANE0_PWR_PRESENT`.
- `GUCTL / GUCTL1 / GUSB*`: `GUCTL.HSTINAUTORETRY` (`BIT(14)`), `GUCTL1.RESUME_OPMODE_HS_HOST`, `GUSB2PHYCFG.SUSPHY` (`BIT(6)`), `ENBLSLPM` (`BIT(8)`), `GUSB3PIPECTL.SUSPHY` (`BIT(17)`).
- **Apple `PianoXhciHost` 3-slot vtable requirement** (`data/usb-xhci/abi-26C5035r-mac17j.json`, `Package/PianoXhciHost/PianoXhciHost.cpp`): overrides slots `292` (desired power `3`), `419` (`regRead64` low-first), and `421` (`regWrite64` hi-lo quirk), plus `interruptsOn()` reading `DAIF` (`erhai` `nub-interrupt.patch`).

---

### 1.4 DIO4485 / FSA4480 Register Map (`fsa4480.c`, `piano` Board Mux)

Accessed over `i2c@a8c000` (`QUP1 SE3`, GPIOs `44`/`45`, 7-bit addr `0x42`) via `Gauge.h` `I2cBus` (extended with `0x42` allowlist in Patch 03):

| Offset | Register | Verified Bits & State Encodings |
|---:|---|---|
| `0x00` | `DEVICE_ID` | `piano` `DIO4485` reads **`0xf6`** (`kMuxIdDio4485`) |
| `0x04` | `SWITCH_ENABLE` | `BIT(7)` `ENABLE_DEVICE`, `[6:5]` `ENABLE_SBU`, `[4:3]` `ENABLE_USB`: USB-only **`0x98`**, DP+USB **`0xf8`**, DP-only **`0xe0`** |
| `0x05` | `SWITCH_SELECT` | USB/Normal **`0x18`**, DP Normal **`0x00`** (DP-only) / **`0x18`** (`+USB`), DP Reverse **`0x60`** (DP-only) / **`0x78`** (`+USB`) |
| `0x07` | `SWITCH_STATUS1` | Physical switch state readback |
| `0x12` | `FUNCTION_ENABLE` | Secondary function enables |
| `0x1e` | `RESET` | Soft reset |

---

### 1.5 PMIC GLINK UCSI (`ucsi_glink.c`) & Alt-Mode PAN (`pmic_glink_altmode.c`)

- **Channel**: `PMIC_RTR_ADSP_APPS` (`PianoPower` owns `0x800a` charger, `0x800b` UCSI, `0x800c` PAN).
- **UCSI (`0x800b`)**: opcodes `0x11` `READ_BUF`, `0x12` `WRITE_BUF`, `0x13` `NOTIFY`. Mailbox size on `piano`: **UCSI v1.1 = `48 B`** (`VERSION +0`, `CCI +4`, `CONTROL +8`, `MESSAGE_IN +16`, `MESSAGE_OUT +32`; v2.x = `528 B`).
  - `GET_CONNECTOR_STATUS`: `b19` `connected`, `b20` `we source`, `b21` `partner_usb_data`, `b31:29` `partner_type` (`1 DFP`, `2 UFP`, `3 cable`, `4 cable+UFP`, `5 debug`, `6 audio`).
  - `SET_UOR` (`cmd 0x09`): UCSI command emitted by Stage C1 `UsbcDrSwapBroker.h` when `machdep.piano_usbc.drswap=1` and connected partner is a sink-powered `DFP` (dock/hub) with SC8541 reverse VBUS inactive.
- **PAN (`0x800c`, `opcode 0x16`, `32 B` `usbc_notify`)**: `@12` `port`, `@13` `orientation`, `@14` `mux` (`0..4`), `@16` `VID`, `@18` `SVID` (`0xff01` DP), `@20` `b5:0` pin assignment (`1=A .. 6=F`), `b6` `HPD_STATE`, `b7` `IRQ_HPD` (per `erhai` `drivers/soc/power/UsbcPan.h`).

---

### 1.6 MSM DisplayPort Link, Audio SDP, AUX & DPCD (`dp_reg.h`, `dp_catalog.c`, `dp_audio.c`)

#### Core / AUX / Link Registers (`PianoDp/DpHw.h`, `erhai` `drivers/soc/dp/DpHw.h`)
- **AHB (`0x0af54000`)**: `HW_VERSION 0x00`, `SW_RESET 0x10`, `PHY_CTRL 0x14`, `INTR_STATUS 0x20..0x2c`.
- **AUX (`0x0af54200`)**: `HPD_CTRL 0x00`, `HPD_INT_STATUS 0x04`, `HPD_INT_ACK 0x08` (W1C), `HPD_INT_MASK 0x0c`, `REFTIMER 0x18`, `AUX_CTRL 0x30`, `AUX_DATA 0x34` (FIFO), `AUX_TRANS_CTRL 0x38` (`I2C 0x100`, `GO 0x200`), `AUX_STATUS 0x44`.
- **Link (`0x0af55000`)**: `MAINLINK_CTRL 0x00`, `STATE_CTRL 0x04`, `CONFIGURATION_CTRL 0x08`, `LANE_MAP 0x38`, `MAINLINK_READY 0x40`.
- **P0 (`0x0af56000`) / P1 (`0x0af57000`)**: `TIMING_ENGINE_EN 0x10`, `INTF_CONFIG 0x14`.

#### DP Audio / SDP Link Registers (`dp_reg.h` / `dp_catalog.c` / `dp_audio.c` -> `DpAudioSdp.h`)

| Offset (`kDpLink 0x0af55000 +`) | Register Name | Bitfields & Programming Role |
|---:|---|---|
| `0x080`..`0x098` | `MMSS_DP_AUDIO_TIMING_*` | Timing generation for `RBR`/`HBR` at `32`/`44.1`/`48 kHz` |
| `0x200` | `MMSS_DP_AUDIO_CFG` | `BIT(0)` enables/disables internal DP audio engine (`dp_catalog_audio_enable`) |
| `0x204` / `0x208` | `MMSS_DP_AUDIO_STATUS` / `PKT_CTRL` | Audio status & packet control |
| `0x210` | `MMSS_DP_AUDIO_ACR_CTRL` | Programs `M_AUD` / `N_AUD` ACR (`kDpDefaultNaud = 0x8000`, `select << 4 | BIT(31) | BIT(14) | BIT(8)`) |
| `0x228` / `0x22c` / `0x24c` | `MMSS_DP_SDP_CFG{,2,3}` | Enables Audio Timestamp (`BIT(1)`), Stream (`BIT(2)`), CopyMgmt (`BIT(5)`), ISRC (`BIT(6)`), InfoFrame (`BIT(20)`), and `UPDATE_SDP` strobe (`0x24c BIT(0)`) |
| `0x2a8`..`0x2b0` | `MMSS_DP_AUDIO_INFOFRAME_0..2` | CTA-861-G Audio InfoFrame payload (`HB2 = 0x1B`, `HB3 = 0x48`, RS(15,13) ECC) |

---

### 1.7 USB-C-to-HDMI Dongle, DP++ / LSPCON & DPCD Registers (`drm_dp_dual_mode_helper`)

1. **DPCD (`DpHotplug.h`, `DpHdmiBranch.h`)**:
   - `0x005` `DOWNSTREAMPORT_PRESENT`, `0x007` `DOWNSTREAM_PORT_COUNT`, `0x080..0x08f` `DP_DOWNSTREAM_PORT_0` caps.
   - `0x200` `DP_SINK_COUNT`, `0x201` `DP_DEVICE_SERVICE_IRQ_VECTOR`, `0x202..0x204` link status, `0x205` `SINK_STATUS`, `0x500..0x50b` Branch OUI.
   - Short `IRQ_HPD` with healthy `0x202..0x204` services `0x201` IRQs without tearing down the main link; `SINK_COUNT == 0` settles cleanly for downstream HDMI HPD debounce.
2. **DP++ Dual-Mode & LSPCON I2C-over-AUX (`0x40` 7-bit)**:
   - `0x00..0x0f` HDMI Dual-Mode Adapter ID, `0x10` `ADAPTOR_ID` (`0xa8` = Type-2 LSPCON), `0x20` `TMDS_OEN`, `0x40` `LSPCON_MODE_CHANGE` (`0x01` = PCON), `0x41` `LSPCON_CURRENT_MODE`.

---

## 2. `UniXNU/QcomDwc3`, `AsahiLinux/linux`, & `acidanthera/WhateverGreen` Patterns

1. **`UniXNU/QcomDwc3`** (`~/piano-macos-build/unixnu-research/QcomDwc3`):
   - `QcomDwc3Xhci`: 3-slot `AppleUSBXHCI` subclass (desired power `3`, low-first `read64`, `write-64-hi-lo-quirk`) matched in `PianoXhciHost.cpp` for 27.3 `abi-26C5035r-mac17j.json`.
   - `QcomUcsi.h`: `PMIC_RTR_ADSP_APPS` `0x800b` mailbox finite-state machine (`FirstRead -> Clearing -> Resetting -> Enabling -> AskStatus -> AckStatus -> Ready`).
2. **`AsahiLinux/linux` (`tipd` / `apple,dcp`)**:
   - Serialized `DR_SWAP` with readback verification of `DATAROLE` before updating USB/DP crossbar routes.
   - Crossbar (`DP_COM` + `DIO4485`) configures SBU AUX + SerDes lanes prior to link training and serializes HPD/teardown updates.
3. **`acidanthera/WhateverGreen` (`DpEdidQuirks.h`, `DpHdmiBranch.h`)**:
   - LSPCON `LS -> PCON` switch (`0x40`/`0x41`) before link training to avoid 4K@60Hz HDMI black screens.
   - Forced full-range `RGB8` (`misc0 = 0x20`) preference over limited-range TV YCbCr modes on 4-lane HBR2 (`17.28 Gbps`), reserving `YCbCr 4:2:0` fallback for 4K@60Hz on 2-lane Pin D docks (`8.64 Gbps`).
   - Direct `NativeGopDisplay` (`IOMobileFramebufferLegacy`) multi-display publishing (`DisplayPortCount = 2`) independent of `AppleGraphicsDevicePolicy`.
