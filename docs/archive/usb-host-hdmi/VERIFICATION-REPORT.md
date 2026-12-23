# Verification Report — Rebased USB Host + Type-C Alt-Mode / DP / HDMI Stack (`piano`)

> **Verification Timestamp**: `2026-12-09`
> **Verification Host**: Debian GNU/Linux (`piano-debian`, `CC=clang`, `CXX=clang++`, `JOBS=2`, `ASAN_OPTIONS=detect_leaks=0`)
> **Baseline Target**: Live Debian `$SRC` (`~/piano-macos-build/Snapdragon8Elite-Hackintosh`, `5ba8df86` + live `v13.19`) + `onepluspad-2pro-macos` (`erhai v0.7.1`)
> **Unified Gate Script**: [verify_all.sh](file:///D:/piano-macos/docs/usb-host-hdmi/verify_all.sh) (Debian: `~/piano-macos-build/usb-host-hdmi/verify_all.sh`, SHA-256 `724f2ebef2e8851130f8745dff44056838b7a282f3f5830fe2526710d4d0f5bd`)
> **Exit Verdict**: **`ALL_UNIFIED_VERIFICATION_GATES_PASSED` (`exit code 0`, `1m30s`)**

---

## 1. Direct Live-`$SRC` Stack Integrity & Windows/Debian SHA-256 Parity

Running `cat ~/piano-macos-build/usb-host-hdmi/patches/0[1-6]-*.patch | git -C "$SRC" apply --check -` directly against live Debian `$SRC` passed cleanly with exit code `0`, leaving `$SRC` byte-identical (`git status --short | sha256sum` before and after: `2c0390ddf86abbbb54550f8c3e36b6f8cc8dc19c44e6da289db924cc46fe3199`), and stacked apply on an ephemeral `$SRC` copy modified `35 files changed, 1352 insertions(+), 254 deletions(-)` with `git diff --check` clean:

| Patch | Size (B) | SHA-256 (Windows & Debian Identical) | Live `$SRC` `--check` |
|---|---:|---|---|
| [01-piano-smmu-dram-stage1.patch](file:///D:/piano-macos/docs/usb-host-hdmi/patches/01-piano-smmu-dram-stage1.patch) | `47251` | `aaeab4214a5078bf1e631606159c39259f3fb60c58038cacc610aa2d5a2180b6` | `PASS` |
| [02-piano-dwc3-handoff-repeater-sleep.patch](file:///D:/piano-macos/docs/usb-host-hdmi/patches/02-piano-dwc3-handoff-repeater-sleep.patch) | `31466` | `a56926d81af9138143b8cc9ba3795e7e8b7bccc54d284254b60baae5f0ca4ac3` | `PASS` |
| [03-piano-power-ucsi-wake-otg-mux.patch](file:///D:/piano-macos/docs/usb-host-hdmi/patches/03-piano-power-ucsi-wake-otg-mux.patch) | `64439` | `e34d56b5bdf203286f6b703e46f5d3e0d2c77bc378bbb420b0c8eff6148ce4f3` | `PASS` |
| [04-piano-usbhost-irq-role-dock-lpm-ncm.patch](file:///D:/piano-macos/docs/usb-host-hdmi/patches/04-piano-usbhost-irq-role-dock-lpm-ncm.patch) | `143473` | `58c617032d51e48a0db60628972e782492bc52e6e65866e4a466570e1d615510` | `PASS` |
| [05-piano-dp-hdmi-audio-dpu-cursor.patch](file:///D:/piano-macos/docs/usb-host-hdmi/patches/05-piano-dp-hdmi-audio-dpu-cursor.patch) | `180688` | `b3d501add3666e10eaf21cb2557d2787dc9e369b600a8693e52b866a00cb1b3d` | `PASS` |
| [06-piano-usbc-ctl-tool.patch](file:///D:/piano-macos/docs/usb-host-hdmi/patches/06-piano-usbc-ctl-tool.patch) | `28144` | `06518b77dc6de49d82cffb85ff2fcc3d68cdf8f8200eae3075a872e111b5df65` | `PASS` |

---

## 2. Observed Host Test Suite Results (Stacked `01..06`, ASan + UBSan)

### 2.1 Power OTG/Wake/Mux, Arbiter & `piano-usbc-ctl` (`arbiter/` + `PianoPower/`)
- `usbc_wake_otg_mux_host` (`-Wframe-larger-than=2048`): **`87 checks, 0 failures`**
- `usbc_host`, `ports_host`, `contract_host`, `contract_init_host`, `policy_host`, `power_host`, `battery_host`, `cp_driver_host`, `cp_session_host`: **ALL PASS**
- `test_piano_usbc_ctl_host.sh` (`make test` in `tooling/native/piano-usbc` + `arbiter/`): **`27 checks passed, 0 failures`** (twice)
- `test_arbiter_c1_host`: **`100 checks, 0 failures`**
- `test_qmp_combo_lease_host`: **`81374 checks, 0 failures`** (and `156779` checks on standalone `build_and_test.sh` run)

### 2.2 USB Host USB2/USB3, Narrowed SMMU, DWC3 & xHCI (`usb-host/` + `PianoUsbHost/` + `PianoDwc3/`)
- `PianoUsbHost` & `PianoXhciHost` (`13` ASan+UBSan binaries, `-Wframe-larger-than=2048` on headers):
  - `role_vbus_host`, `smmu_identity_host`, `ucsi_host`, `usbhost_host`, `xhcihost_host` (`5/5` **PASS**)
  - `dram_stage1_host`: **`PASS: 21 GiB span 21500 MiB in 7 table pages; holes and >kInputLimit unmapped`**
  - `nub_interrupt_host`: **`PASS`**
  - `dock_power_host`: **`PASS`**
  - `session_lifecycle_host`: **`PASS`**
  - `test_usbhost_pind_qmp_host`: **`ok`**
  - `test_xhci_peripherals_power_host`: **`ok`**
  - `reg64_host`, `xhci_dma_ring_model_host`: **`ok`**
- `PianoDwc3` (`10` C++ ASan+UBSan suites + Python TX test):
  - `usb_gadget_host`, `ncm_host` (`0 failure(s)`), `smmu_stream_host` (`0 failure(s)`), `usb_idle_host`, `usb_sleep_host` (`ok (0 failures)`), `usb_handoff_host`, `usb_cold_host`, `log_cursor_host`, `usbnet_txflow_model_host`, `dwc3_composite_churn_stress_host` (`7745 verified traffic batches, 25283 HID reports, 64 controller loans, 64 event ring wraps`), `test_piano_usbnet_tx.py`: **ALL PASS**

### 2.3 DP / HDMI External Display, Cursor Yield & Audio SDP (`dp-hdmi/` + `PianoDp/` + `PianoDpu/`)
- Standalone & patched `-DTEST_PATCHED_DP=1`/`-DTEST_PATCHED_DPU=1` (`-Wframe-larger-than=2048`): `test_dp_hdmi_branch_host`, `test_dpu_cursor_yield_host`, `test_dp_audio_sdp_host`, `qmp_combo_mux_host`: **ALL OK**
- Patched `PianoDp`: `dp_host`, `dp_hdmi_branch_host`, `dp_audio_sdp_host`, `qmp_combo_mux_host`: **ALL PASS**
- Patched `PianoDpu` (anchored onto live `v13.19` `DpuFlip`): `test_dpu_slice_startup.py` + **`12`** C++ suites (`dpu_host`, `dpu_flip_host`, `dpu_refresh_host`, `dpu_pcc_host`, `dpu_modes_host`, `dpu_mode_switch_host` [`2118 checks, 0 failures`], `dpu_snapshot_host` [`2777 checks`], `dpu_clean_host`, `dpu_clock_read_host`, `sleep_scanout_host` [`43 checks, 0 failures`], `dpu_panel_host`, `dpu_cursor_yield_host`): **ALL PASS**

---

## 3. Darwin `arm64e` Kext Compiles, Imports, ABI, Stack-Frame & 4K Signing Gates

1. **Cross-Kext `arm64e` Compiles & `check-kext-imports.py` (against `kernel-k273-0079-s0001-v13.17-native.macho`, `0` unresolved across all kexts)**:
   - `ARMPlatformStandIn` (`8` objects; `Sm8750SmmuLock.o` exports `_sm8750_apps_smmu_owner`)
   - `PianoPower` (`23` objects; `404` kernel + `7` lib imports, `0` unresolved; exports `_piano_usbc_wake_attach` & `_piano_dio4485_set_dp_mode`)
   - `PianoUsbHost` (`2` objects; `361` kernel + `8` lib imports incl. `_piano_usbc_wake_attach` & `_sm8750_apps_smmu_owner`, `0` unresolved)
   - `PianoDwc3` (`3` objects; `392` kernel + `213` lib imports incl. `_sm8750_apps_smmu_owner`, `0` unresolved)
   - `PianoDp` (`2` objects; `324` kernel + `4` lib imports incl. `_piano_dio4485_set_dp_mode`, `0` unresolved)
   - `PianoDpu` (`5` objects in `dp-hdmi/run_tests.sh`; `379` kernel + `7` lib imports, `0` unresolved)
   - `PianoXhciHost` (`2` objects via `xhci-abi.py` verified by Worker 3 against `kc273-mac17j.bin`: `427` slots, `3976 B`, strictly `3` overrides `[292, 419, 421]`, `448` imports resolved, `173` thunks)
2. **Option A `DramStage1.h` Symbol Audit**: `llvm-nm -u` on `PianoDwc3.o` and `PianoUsbHost.o` confirmed **0 references** to `arm_vm_excluded_range` or `arm_vm_outside_range`.
3. **`Realtek 8153/8156` & `PianoUsbHostStackA2.json`**: Verified `com.apple.driver.usb.realtek8153patcher = 5.0.0` (26 `IOUSBHostDevice` personalities, 0 `IOResources`), `cdc.ncm = 5.0.0`, `IOSCSIBlockCommandsDevice = 1.0.0`.
4. **Store-Free, Stack-Frame & Log Length Gates**:
   - `build-native-piano-dp.sh` store-free regex gate on `PianoDp.cpp`, `DpHw.h`, `DpSurvey.h`, `DpPort.h`, `DpFake.h`, `QmpComboArbiter.h`, `DpHdmiBranch.h`, `DpEdidQuirks.h`, `DpAudioSdp.h`: `0` matches.
   - `Darwin arm64e -Wframe-larger-than=2048` on `PianoDp.cpp` and `DpuFlip.cpp`: `OK`.
   - `Combined IOLog/note gate`: all `52` added format literals across `01..06` are `< 220` bytes.
5. **Cross-Compiled `arm64e` 4 KiB Binary (`piano-usbc-ctl`)**:
   - **Debian path**: `~/piano-macos-build/usb-host-hdmi/arbiter/piano-usbc-ctl` (`52976` B, `pageShift=12` = `4096 B`)
   - **`sign_macho_4k.py --verify`**: `OK id=org.unixnu.piano.usbc-ctl cdhash=d7d1d3eb15e6379e596b7fb4ab96c0a7df9619b0 flags=0x2 plat=0 nSpec=2 pages=9 slots=['0x0', '0x2', '0x10000']`
   - **SHA-256**: `68fcc319e2190ab157d66674268e72e4cb07ab6ed7a2805a9b44025e6b549bac`
   - **40-hex CDHash**: `d7d1d3eb15e6379e596b7fb4ab96c0a7df9619b0`
   - **`trust-append-module.py` dry-run**: `3 -> 4 modules, last has 1 hashes`
