# Xiaomi Pad 8 Pro (`piano`, SM8750, macOS 27.3 `26C5035r`) — DWC3, Narrowed SMMU, USB Host & xHCI Rebase Design

**Role**: Worker 3 — DWC3, Narrowed SMMU, USB Host, xHCI IRQ & RTL8153/8156 Engineer  
**External Reference**: `reference/onepluspad-2pro-macos` (`erhai v0.7.1`) + `reference/UniXNU-sheng` (`QcomDwc3`, `e4efe95`)  
**Target Patch Series (stacked on `src-snapshot`)**:
- [`patches/01-piano-smmu-dram-stage1.patch`](patches/01-piano-smmu-dram-stage1.patch) — SHA-256 `aaeab4214a5078bf1e631606159c39259f3fb60c58038cacc610aa2d5a2180b6` (47,251 bytes)
- [`patches/02-piano-dwc3-handoff-repeater-sleep.patch`](patches/02-piano-dwc3-handoff-repeater-sleep.patch) — SHA-256 `a56926d81af9138143b8cc9ba3795e7e8b7bccc54d284254b60baae5f0ca4ac3` (31,466 bytes)
- [`patches/04-piano-usbhost-irq-role-dock-lpm-ncm.patch`](patches/04-piano-usbhost-irq-role-dock-lpm-ncm.patch) — SHA-256 `58c617032d51e48a0db60628972e782492bc52e6e65866e4a466570e1d615510` (143,473 bytes)

**Standalone Policy Headers & Arbiter Tests**:
- [`usb-host/UsbHostPinDPolicy.h`](usb-host/UsbHostPinDPolicy.h), [`usb-host/XhciPeripheralPower.h`](usb-host/XhciPeripheralPower.h) (mirrored into `package/PianoUsbHost/` by Patch `04`)
- [`arbiter/UsbcDrSwapBroker.h`](arbiter/UsbcDrSwapBroker.h) (mirrored into `package/PianoUsbHost/UsbcDrSwapBroker.h` by Patch `04`)
- Host tests added in `package/PianoUsbHost/tests/`: `dram_stage1_host.cpp` (Patch `01`), `nub_interrupt_host.cpp`, `dock_power_host.cpp`, `session_lifecycle_host.cpp`, `test_usbhost_pind_qmp_host.cpp`, `test_xhci_peripherals_power_host.cpp` (Patch `04`)

---

## 1. Patch `01`: Narrowed DRAM SMMU Stage-1 & Apps SMMU Lock (`01-piano-smmu-dram-stage1.patch`)

### 1.1 Option A `DramStage1.h` (Zero XNU Kernel Rebuild)
- Live SM8750 XNU builds (`kernel-k27-0066-native.macho` / `kernel-k273-0079-s0001-v13.17-native.macho`) export `_gDramBase`, `_gPhysBase`, `_gPhysSize`, and `_pmap_valid_page`, and do **not** export `_arm_vm_excluded_range` or `_arm_vm_outside_range`.
- `package/include/DramStage1.h` retains `smmudram::collect(m, base, size, excluded, outside, valid)` for portable host tests and adds `smmudram::collectValidSpan(m, base, size, valid)` scanning `[base, min(base + size, kInputLimit))` in 4 KiB steps while coalescing contiguous valid runs.
- Under `#ifdef KERNEL`, `collectXnu(Map &m)` declares only `gPhysBase`, `gPhysSize`, and `pmap_valid_page`, mapping only verified XNU-managed DRAM pages inside `[2 GiB, 64 GiB)` instead of mapping a blanket 64 GiB identity space (`SmmuIdentity.h`, `AppleDmaReadback.h`).
- `PianoDwc3.cpp` and `PianoUsbHost.cpp` share the same SMMU fault logging/clearing contract (`kCbFsr`, `kCbFar`, `kCbFsynr0`) on reclaim.

### 1.2 Global Apps SMMU Owner Lock (`_sm8750_apps_smmu_owner`)
- Adds `package/include/Sm8750SmmuLock.h` (`Sm8750AppsSmmuGuard`) and `package/ARMPlatformStandIn/Sm8750SmmuLock.cpp`.
- `ARMPlatformStandIn` exports `_sm8750_apps_smmu_owner`; `PianoDwc3` and `PianoUsbHost` both list `com.unixnu.driver.ARMPlatformStandIn: "1.0.0"` and check imports with `--library-prefix _sm8750_apps_smmu_owner` inside `tooling/k27/`.
- Verified `piano` `0x8c0000000..0xe00000000` (21 GiB) DRAM span with holes and `>= kInputLimit` clamping in `dram_stage1_host.cpp` (7 page-table pages).

---

## 2. Patch `02`: DWC3 Handoff Cancel, eUSB2 Repeater Tuning & 8-Branch Sleep Retention (`02-piano-dwc3-handoff-repeater-sleep.patch`)

- **Handoff Cancel Race Fix (`UsbHandoff.h`, `PianoDwc3.cpp`)**:
  - Adds `kAskCancel = 3`, `kHoReleasing = 7`, `handoffStateName()`, and `handoffSettled()` alongside `gHandoffLock` synchronization in `usbThread`, `callPlatformFunction`, and `start()`.
  - Prevents releasing-in-flight timeouts from stranding `PianoDwc3` parked when host setup cancels.
- **PMIH010x eUSB2 Repeater Tuning (`PianoDwc3.cpp`)**:
  - Saves device defaults and restores SM8750 host repeater registers `{0x51: 0x0f, 0x54: 0x01, 0x56: 0x03, 0x57: 0x05}` + clock force (`0xe8`/`0xed` bit 6) across host release/reclaim while leaving `UsbCold.h::kRptTune` untouched.
- **System Sleep Retention & COM4/COM5/COM6 Preservation (`Dwc3Gadget.h`, `UsbSleep.h`, `PianoDwc3.cpp`)**:
  - `Dwc3Gadget::drainEvents()` / `sleepDisconnect()` executes `wakePhy()` + `DEVTEN=0` + event drain + `endXfer()` + `DALEPENA=3` + `halt()`.
  - `UsbSleep.h` tracks `kSleepBranches[8]` (8 USB/PHY/NOC GCC branches) and `kSleepGdscs[2]`, preserving `PWRSTS_RET_ON | RETAIN_FF_ENABLE` (`SW_COLLAPSE` never written).
  - `SleepPowerHal` + `sleepStep()` keep `COM4`/`COM5`/`COM6` serial debug console alive (`SleepState::kept`) whenever active host is configured (`o.halt == false`), powering down/up only on `o.halt` (`SleepState::quiesced`).

---

## 3. Patch `04`: `NubSource` SPI 133 IRQ, `STAR 4846132`, Dock Power, Attach Loan, LPM/Wake & NCM (`04-piano-usbhost-irq-role-dock-lpm-ncm.patch`)

- **Interrupt Source State Machine (`package/PianoUsbHost/NubInterrupt.h`, `PianoUsbHost.cpp`, `PianoXhciHost.cpp`)**:
  - `NubSource<Action, Target, Nub>` handles `AppleUSBXHCI`'s register -> unregister -> re-register sequence (`open()`/`close()`, atomic `inFlight` drain in `quiesce()`, `foreign()` stale-nub guard), direct GICv3 level SPI `133` attach, storm-guard fallback to `1 kHz` `nubPoll` thread, and `PianoUsbHostNub::{enableInterrupt, disableInterrupt, getInterruptType}`.
  - `PianoXhciHost.cpp` adds `interruptsOn()` (`mrs daif` bit 7 check) so `logging()` never invokes `IOLog` with interrupts masked while strictly preserving `0` added instance fields (`sizeof == 3976 B`) and `3` of `427` virtual overrides (`292`, `419`, `421`).
- **DWC3 Host Quirks (`UsbHostHw.h`, `UsbHostSurvey.h`, `XhciHost.h`)**:
  - Enables `GCTL.DSBLCLKGTNG` (`Synopsys STAR 4846132` for `DWC_usb31 2.00a`) and `GUCTL1.RESUME_OPMODE_HS_HOST` (`0xc11c` bit 10) in `hostSwitch()`, saving/restoring both in `backToDevice()`.
  - Logs xHCI USB2 supported protocol `ports` LPM flags (`kProtoHlc`, `kProtoBlc`).
- **Self-Powered PD Docks & Nub Power Budget (`PortRole.h`, `XhciPeripheralPower.h`, `PianoUsbHost.cpp`)**:
  - `PortRole.h` preserves 3-arg `hostGate(fresh, v, sinkHost)` for existing tests and adds 2-arg `hostGate(fresh, v)` (`v.vbus >= 0`) for self-powered PD docks; `gArgs.sinkHost` defaults to `1` while retaining `piano`'s `GPIO61` + `DIO4485` survey and Mac/PC `Role::device` rejection.
  - `makeNub()` publishes `UsbPowerInputs` / `selectNubPowerProfile()` (`1250 mA` SC8541 OTG boost ceiling, `2100/3000 mA` self-powered PD dock ceiling, `0 mA` sleep currents, `built-in={0}`, `u1-init-disable`, `u2-init-disable`).
- **Attach-Scoped Sessions, LPM Disable, UCSI Wake, DR-Swap Broker & Realtek NCM**:
  - `ControllerLoan::begin(now, budgetMs, test)` allows `budgetMs == 0` when `!test` (`deadline = 0` attach-scoped for normal plugs) while bounding `diagnostic` (`piano-usbhost-diagnostic-seconds`) and explicit `piano-usbhost-back` leases (`<= 3600 s`); `hostSwitchLogged()` uses a 25 s setup bound (`gHostDeadline = gLoan.deadline ? gLoan.deadline : nowMs() + 25000`), and `portManager()` uses `kAskCancel` on `kHoDevice || kHoReleasing`.
  - `makeNub()` publishes `UsbHostControllerUSB2LPMPolicy = 0`; `portManager()` attaches `piano_usbc_wake_attach(&onUsbcWake, nullptr)` (`PianoUsbcContract.h` `int` return) with a 10 s safety fallback (eliminating 1 s polling).
  - Wires `UsbHostPinDPolicy.h` (`Dwc3HostQuirks`) and `UsbcDrSwapBroker.h` (`piano-usbhost-drswap` / `piano-usbhost-drswap-why` IOReg properties).
  - `tooling/k27/kext/PianoUsbHostStackA2.json` adds `"com.apple.driver.usb.realtek8153patcher": "5.0.0"` for RTL8153/RTL8156 USB-C Ethernet dongles.

---

## 4. Verification Summary

- **Patch Series & Stack Commutativity**: Both `01 -> 02 -> 03 -> 04 -> 05 -> 06` and `01 -> 02 -> 04 -> 03 -> 05 -> 06` apply cleanly (`git apply --check`), zero `CRLF` bytes, `git diff --check` clean, disjoint file sets across `01`/`02`/`04`, all added `IOLog`/`note` literals `< 220 B`.
- **Host Unit Tests (`clang++ -std=c++20 -fsanitize=address,undefined`, `ASAN_OPTIONS=detect_leaks=0`)**:
  - `PianoDwc3`: `usb_gadget_host`, `ncm_host`, `smmu_stream_host`, `usb_idle_host`, `usb_sleep_host`, `usb_handoff_host`, `usb_cold_host`, `log_cursor_host`, `usbnet_txflow_model_host`, `dwc3_composite_churn_stress_host`, `test_piano_usbnet_tx.py` — all passed (`0` failures). (`hid_input_host` and `bootflag_sdam_host` are excluded in `src-snapshot` because `PianoKeyboard` and `firmware/selector` are outside `src-snapshot`.)
  - `PianoUsbHost`: `usbhost_host`, `xhcihost_host`, `smmu_identity_host`, `ucsi_host`, `role_vbus_host`, `dram_stage1_host`, `nub_interrupt_host`, `dock_power_host`, `session_lifecycle_host`, `test_usbhost_pind_qmp_host`, `test_xhci_peripherals_power_host` — all `11/11` passed (with `-O2 -Wframe-larger-than=2048` on headers + 5 new tests passing).
- **Real ARM64e Kernel Object Builds & ABI/Import Gates (Debian `PIANO_K27_TREE`, `kernel-k27-0066-native.macho`, `kc273-mac17j.bin`)**:
  - `ARMPlatformStandIn`: 8 objects built; `Sm8750SmmuLock.o` exports `_sm8750_apps_smmu_owner` (`max_frame = 0 B`).
  - `PianoUsbHost`: 2 objects built; `361` kernel imports + `8` library imports (`_piano_port_*`, `_piano_spmi_words`, `_piano_usbc_*` incl. `_piano_usbc_wake_attach`, `_sm8750_apps_smmu_owner`), `0` unresolved; `max_frame = 2048 B`.
  - `PianoDwc3`: 3 objects built; `392` kernel imports + `213` library imports (`_sm8750_apps_smmu_owner`, `_sm8750_gcc_vote_owner`, `_sm8750_rpmh_drv2_owner`, HID/Net), `0` unresolved; `max_frame = 1408 B`.
  - Zero `_arm_vm_excluded_range` / `_arm_vm_outside_range` imports in `PianoDwc3.o` / `PianoUsbHost.o`.
  - `PianoXhciHost`: `xhci-abi.py` verified `427` slots, `0xf88` (`3976 B`) instance size, `[292, 419, 421]` overrides, `448` imports resolved in `kc273-mac17j.bin`; `max_frame = 80 B`.
