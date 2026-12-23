# Worker 4 Architecture & Implementation Design — DP Alt-Mode / Type-C-to-HDMI / Audio SDP / DPU Cursor Yield

- **Release Scope**: Rebased single Patch `05` (`05-piano-dp-hdmi-audio-dpu-cursor.patch`) against refreshed live `v13.19` snapshot (`src-snapshot`, baseline `4b251e3 live-debian-src-snapshot-refreshed`)
- **Patch SHA-256 (LF-clean, Windows & Debian identical)**: `b3d501add3666e10eaf21cb2557d2787dc9e369b600a8693e52b866a00cb1b3d` (`16 files changed, 4259 insertions(+), 8 deletions(-)`)
- **External Upstream Reference Policy**: `reference/onepluspad-2pro-macos` (`erhai v0.7.1`: `ErhaiUsbss.h`, `UsbssSwitch.h`, `drivers/soc/dp/`, `drivers/soc/display/dpu/`) + verified Linux MSM DP / QMP-combo specs (`qcom,qmp-combo-phy`, `drm_dp_dual_mode_helper`, CTA-861, IEC-60958).

---

## 1. Non-Negotiable Architecture & Safety Gates

1. **Store-Free `PianoDp` Gate (`tooling/k27/build-native-piano-dp.sh`)**:
   - `DpHw.h`, `DpSurvey.h`, `DpPort.h`, `DpFake.h`, `QmpComboArbiter.h`, `DpHdmiBranch.h`, `DpEdidQuirks.h`, `DpAudioSdp.h`, and `PianoDp.cpp` contain **zero** MMIO stores (`"str`, `wr32`, or `volatile * =` assignments).
   - Hardware SBU/AUX DIO4485 switching never writes I2C/MMIO directly from `PianoDp`; instead `PianoDp::muxIpc()` delegates through Patch `03`'s locked `PianoPower` IPC interface (`#include <PianoDio4485Mux.h>`, `int piano_dio4485_set_dp_mode(bool dp, bool usb, uint8_t orientation);`), verified via `check-kext-imports.py --library-prefix _piano_dio4485_` (`_piano_dio4485_set_dp_mode` resolved cleanly alongside `_piano_adsp_health`, `_piano_port_events`, `_piano_port_seen`).
2. **Safe Boot-Arg Defaults (`PianoDp.cpp`)**:
   - `piano-dp-mux=0` (default read-only `plan-only` mode; set `piano-dp-mux=1` to invoke `piano_dio4485_set_dp_mode`).
   - `piano-dp-mux-keep-usb2=0` (set `1` to retain USB2 D+/D- when entering 4-lane Pin C/E DP).
   - `piano-dp-audio=0` (default muted/off; set `piano-dp-audio=1` to arm `DpAudioSdp` LPCM packet/ACR contract).
   - `piano-dp-edid-quirks=1` (CTA-861 / TMDS budget enforcement), `piano-dp-y420=0` (RGB8 priority; set `1` to permit YCbCr 4:2:0 fallback when RGB8 exceeds link/TMDS budget).
3. **Kernel Stack Frame Budget (`<= 2048 B`)**:
   - `PianoDp::runSurvey()` heap-allocates `Survey` via `IOMallocZero(sizeof(Survey))` / `IOFree(...)` (eliminating a pre-existing `3312 B` stack frame).
   - Verified with Darwin `arm64e` `-Wframe-larger-than=2048` on both `PianoDp.cpp` and `DpuFlip.cpp`, plus host `-Wframe-larger-than=2048` on all new tests.

---

## 2. Module Breakdown & Live `v13.19` Integration

### 2.1 QMP Combo PHY Arbitration & DIO4485 Routing (`package/PianoDp/QmpComboArbiter.h`)
- **`pianousbc::QmpComboArbiter`**: Reference-counted shared QMP Combo PCS (`kQmpComBase = 0x088e8000`) entry/exit arbiter across `QmpEntrant::{Dp4, Dp2, Usb3, Usb2Host}` covering Pin C/E 4-lane DP (`kQmpPhyModeDp4`), Pin D/F 2-lane DP + USB3 (`kQmpPhyModePinD`), USB3-only (`kQmpPhyModeUsb3`), and symmetric normal/flipped Type-C orientation via `computeDioRoute()`.
- **`pianodp::combo::MuxController` & `evaluateMuxPlan()`**: Bridges `PianoPortEvent` state (`dp`, `mux`, `pin`, `orientation`) to `MuxSwitchPlan` (`dp`, `usb`, `orientation`, `lanes`, `qmpMode`, `dioEnable`, `dioSelect`), skipping idempotent calls and rolling back `QmpComboArbiter` state on non-zero IPC return codes (`MuxOutcome`).
- **Integration**: `PianoDp::fMux[kPorts]` evaluates mux transitions on `kChDpEnter | kChDpExit | kChPin | kChOrientation | kChMux | kChDetach` and publishes `piano-dp-mux-status` and `piano-dp-qmp-refcount` IORegistry properties.

### 2.2 USB-C-to-HDMI Dongle Detection & `IRQ_HPD` Handling (`package/PianoDp/DpHdmiBranch.h`)
- **Branch Classification (`probeBranchDevice`, `parseBranchDpcd`, `parseDualModeRegisters`)**:
  - Passive DP++ Level-1 (`165 MHz` TMDS default) and Type-2 (`kDualModeAdaptorIdReg` `0xA0`, up to `300 MHz`, clearing `kDualModeTmdsDisable` in `kDualModeTmdsOenReg`) adapters via `0x40` dual-mode signature check (`verifyDualModeSignature`).
  - Active LSPCON (`0xA8`, `kHdmi20MaxTmdsKhz = 600 MHz`, LS -> PCON polling) and active DP-to-HDMI converters (`BranchVendor::Parade` OUI `0x001CF8`, `BranchVendor::MegaChips` OUIs `0x0060AD` & `0x0090CC`, `BranchVendor::Apple` OUI `0x0010FA` with `requiresReceiverPowerKeepAlive`).
- **Short-Pulse `IRQ_HPD` Triage (`kIrqHpdMinPulseUs = 500`, `kIrqHpdMaxPulseUs = 1000`, `classifyHpdPulseUs`, `BranchHotplugTracker`)**:
  - Reads `DPCD 0x200..0x205` (`kDpcdSinkCount` .. `kDpcdSinkStatus`) so `500..1000 us` `IRQ_HPD` triggers CP/sink re-check or re-link without tearing down QMP PHY (`ClearIrqOnly` / `RelinkDp`), while separating sink settle polling from unplug debounce.

### 2.3 EDID Quirks, Bandwidth Budgeting & External Mode Policy (`package/PianoDp/DpEdidQuirks.h`, `DpExternalModes.h`)
- **CTA-861 Parsing (`parseCtaExtensionBlock`, `parseCtaEdidBlocks`, `CtaEdidCaps`)**: Validates block checksums (`edidBlockChecksumOk`), extracts HDMI/HF-VSDB max TMDS (`hfMaxTmdsKhz`), VIC list (`vdbVics`), YCbCr 4:2:0 VDB/CapMap (`y420CapMap`), and Short Audio Descriptors (`CtaSad`).
- **Budget & Encoding Selection (`evaluateMode`, `selectBestExternalMode`, `buildDpExternalModesWithPolicy`)**:
  - Enforces Pin D 2-lane HBR2 (`540 MHz` x 2) / HBR3 (`kDpHbr3Khz = 810000`) link rate budgets, dual-mode / HDMI 2.0 branch TMDS caps, and 2-SSPP-pipe scanout caps.
  - Prioritizes RGB8 (`PixelEncoding::Rgb8`, `DpPixelFormat::Rgb8`), stepping cleanly to `PixelEncoding::Ycbcr420` (`DpPixelFormat::Ycbcr420`) only when `allowY420Fallback` is enabled and both sink + branch (`ycbcr420PassThrough` / `ycbcr444To420Conv`) support Y420.

### 2.4 Lock-Free DPU Cursor SSPP Yield Arbitration (`package/PianoDpu/DpuCursorYield.h`, `DpuFlip.{h,cpp}`, `DpuFlipKernel.h`)
- **Live `v13.19` Architecture Alignment**: Integrates directly with refreshed `src-snapshot` (`4b251e3`: `DpuHw.h`, `DpuFlip.{h,cpp}`, `DpuFlipKernel.h`, `DpuScale.h`, `SleepScanout.h`), anchored via `static_assert` in tests against `DpuHw::kPipes[8]` (`DMA4`) and `DpuHw::kPipes[9]` (`DMA5`) with zero references to removed cursor-plan symbols.
- **Dekker-Ordered Lock-Free Coordination (`CursorYieldCoordinator`)**:
  - Never acquires `DpuFlip`'s `gLock` from DP or vice versa.
  - 1-pipe DP modes (`<= 2560 px`) keep DMA4 free and use DMA5; 2-pipe DP modes (`> 2560 px`, e.g. 4K60) request yield (`dpYieldRequested = 1`), wait for `DpuFlip` to confirm DMA4 unused (`Flipper::usesPipe(8u) == false` -> `YieldedParked`) or bypass safely if `QuarantineBlocked` (`state == flip::State::failed`) / `!panelOnline` (zero black flash), and support `arbitratePanelVsExternal(ArbitrationMode::kPanelVsExternal, ...)` with bounded retry (`kDefaultMaxParkRetries = 10`).
  - Uses `__ATOMIC_SEQ_CST` Dekker ordering between `flipClaiming` (asserted in both `flipCanUseHwCursor()` and `flipObserveCommit()`) and `dpYieldRequested` in `requestForDpPipes()`, eliminating reclaim-window TOCTOU races across concurrent flip and DP threads.
- **Kernel Export Hooks (`DpuFlipKernel.h` / `DpuFlip.cpp`)**: `flipRequestCursorYieldForDp`, `flipCommitDpSsppMask`, `flipReleaseDpSsppMask`, `flipCursorYieldReservedFetch`, `flipCursorYieldTelemetry`, wired into `dpHoldsCursorPipe()` (`Config::dpHoldsPipe`), `flipFunction()`, `flipRun()` watch loop, `flipPanelBegin()`, and `flipPanelEnd()`.

### 2.5 DisplayPort / HDMI Audio SDP & ACR Contract (`package/PianoDp/DpAudioSdp.h`)
- **Gated Opt-In**: Controlled by `piano-dp-audio=1` (`kBootArgDpAudio`, default `0`).
- **Encoding & Register Sequences**: Computes DP ACR (`Maud` / `Naud` across HBR3/HBR2/HBR/RBR and 32/44.1/48/96/192 kHz via `computeAudioAcr`), IEC-60958 Channel Status (`encodeIec60958ChannelStatus` for 16/20/24-bit), HDMI ACR N/CTS lookup (`lookupHdmiNcts`), CTA-861 Audio InfoFrame (`buildCtaAudioInfoframe` with HB0..HB3 BCH ECC parity via `calculateDpSdpParity`), and ordered enable/teardown sequences (`buildAudioEnableSequence`, `buildAudioTeardownSequence`, `PianoDpAudioEndpointContract`).

---

## 3. Patch Inventory (`05-piano-dp-hdmi-audio-dpu-cursor.patch`)

- **New Portable Headers & Unit Tests (`9` files)**:
  - `package/PianoDp/{QmpComboArbiter.h,DpHdmiBranch.h,DpEdidQuirks.h,DpAudioSdp.h}`
  - `package/PianoDp/tests/{dp_hdmi_branch_host.cpp,dp_audio_sdp_host.cpp,qmp_combo_mux_host.cpp}`
  - `package/PianoDpu/DpuCursorYield.h`
  - `package/PianoDpu/tests/dpu_cursor_yield_host.cpp`
- **Modified `src-snapshot` Files (`7` files)**:
  - `package/PianoDp/DpExternalModes.h` (`buildDpExternalModesWithPolicy`)
  - `package/PianoDp/PianoDp.cpp` (`<PianoDio4485Mux.h>`, `fMux`/`fBranch`/`fAudio`, heap `Survey`, boot-arg gates)
  - `package/PianoDpu/DpuFlip.h` (`Config::dpHoldsPipe`, `Flipper::usesPipe(unsigned pipe)`)
  - `package/PianoDpu/DpuFlipKernel.h` & `package/PianoDpu/DpuFlip.cpp` (`gCursorYield` hooks)
  - `tooling/k27/build-native-piano-dp.sh` & `tooling/k27/build-native-piano-dpu.sh`
- **Synchronized Host Suite Directory (`docs/usb-host-hdmi/dp-hdmi/`)**: Canonical headers, tests, and `run_tests.sh` verified identical by SHA-256 across Windows and Debian (`~/piano-macos-build/usb-host-hdmi/dp-hdmi/`).

---

## 4. Observed Verification Results (`dp-hdmi/run_tests.sh`)

Executed on Debian (`piano-debian`) with `CC=clang CXX=clang++ JOBS=2 ASAN_OPTIONS=detect_leaks=0`:

- **Stage `[1/7]` Standalone Host Tests (ASan + UBSan + `-Wframe-larger-than=2048`)**:
  - `test_dp_hdmi_branch_host [STANDALONE]: OK`
  - `test_dpu_cursor_yield_host [STANDALONE]: OK`
  - `test_dp_audio_sdp_host [STANDALONE]: OK`
  - `qmp_combo_mux_host [STANDALONE]: OK`
- **Stage `[2/7]` Clean `src-snapshot` Apply Gate**:
  - `git apply --check 05-piano-dp-hdmi-audio-dpu-cursor.patch` on both `src-snapshot` (`4b251e3`) and live `$SRC`: `OK`
- **Stage `[3/7]` Canonical Header Parity (`cmp -s`)**: OK (`QmpComboArbiter.h`, `DpHdmiBranch.h`, `DpEdidQuirks.h`, `DpAudioSdp.h`, `DpuCursorYield.h`)
- **Stage `[4/7]` Integrated Patched Header Tests (`-DTEST_PATCHED_DP=1` / `-DTEST_PATCHED_DPU=1`)**:
  - All 4 tests passed (`OK`).
- **Stage `[5/7]` Full `PianoDp` & `PianoDpu` Host Suites (`ASan` + `UBSan`)**:
  - `PianoDp`: `dp_host`, `dp_hdmi_branch_host`, `dp_audio_sdp_host`, `qmp_combo_mux_host` — all passed.
  - `PianoDpu`: `test_dpu_slice_startup.py`, `dpu_host`, `dpu_flip_host`, `dpu_refresh_host`, `dpu_pcc_host`, `dpu_modes_host` (`101 checks`), `dpu_mode_switch_host` (`2118 checks, 0 failures`), `dpu_snapshot_host` (`2777 checks`), `dpu_clean_host`, `dpu_clock_read_host`, `sleep_scanout_host` (`43 checks, 0 failures`), `dpu_panel_host`, `dpu_cursor_yield_host` — all passed.
- **Stage `[6/7]` Native Kext Build & Darwin `arm64e` Stack Gate (`build-native-piano-{dp,dpu}.sh`)**:
  - Non-sanitizer host test builds (`-Wall -Wextra -Werror -Wframe-larger-than=2048` on new DP/DPU tests): all passed.
  - `PianoDp`: `2 object(s)`, `check-kext-imports`: `324 imports from the kernel, 4 from the libraries (_piano_adsp_health, _piano_dio4485_set_dp_mode, _piano_port_events, _piano_port_seen), 0 unresolved`.
  - `PianoDpu`: `5 object(s)`, `check-kext-imports`: `379 imports from the kernel, 7 from the libraries, 0 unresolved`. *(Note: `src-snapshot/package/PianoDpu/PianoDpu.cpp` currently carries a pre-existing triple paste of `kSleepPages..logSleepEntry` at lines 210/259/308; `run_tests.sh` deduplicates `PianoDpu.cpp` strictly inside its ephemeral `worktree_snapshot` copy so `build-native-piano-dpu.sh` compiles cleanly while leaving `src-snapshot`, `$LIVE_SRC`, and Patch `05` untouched.)*
  - Darwin `arm64e -Wframe-larger-than=2048 (PianoDp.cpp, DpuFlip.cpp)`: `OK`.
- **Stage `[7/7]` Static Store & Log Format Gate**:
  - Store-free regex check on `PianoDp.cpp`, `DpHw.h`, `DpSurvey.h`, `DpPort.h`, `DpFake.h`, `QmpComboArbiter.h`, `DpHdmiBranch.h`, `DpEdidQuirks.h`, `DpAudioSdp.h`: `0` matches.
  - `< 220 B` `IOLog` / `note` format audit on added calls: `9` added calls checked, all `< 220 B`.
