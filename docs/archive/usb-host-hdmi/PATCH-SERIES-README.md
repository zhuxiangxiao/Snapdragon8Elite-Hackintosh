# Patch Series & Live `$SRC` Integration Guide (`piano` USB Host + HDMI/DP)

> **Target Tree**: `~/piano-macos-build/Snapdragon8Elite-Hackintosh` (live Debian `$SRC`, currently at `5ba8df86` + active `v13.19` edits).
> **Sole External Upstream Reference**: `https://github.com/yzddmr6/onepluspad-2pro-macos` (`erhai v0.7.1`, local `D:\piano-macos\reference\onepluspad-2pro-macos`).
> **Status**: All 6 patches (`01..06`) pass `cat patches/0[1-6]-*.patch | git -C "$SRC" apply --check -` directly against live Debian `$SRC` with zero conflicts.

---

## 1. Series Inventory & Byte-Verified SHA-256 Parity

Apply sequentially (`01` -> `06`). Note `03` and `04` are order-independent on files, and `05` consumes `PianoDio4485Mux.h` added in `03`:

| Order | Patch File | Size (B) | SHA-256 (Windows & Debian Identical) | Purpose |
|---:|---|---:|---|---|
| **01** | [`patches/01-piano-smmu-dram-stage1.patch`](patches/01-piano-smmu-dram-stage1.patch) | `47251` | `aaeab4214a5078bf1e631606159c39259f3fb60c58038cacc610aa2d5a2180b6` | Option A `DramStage1.h` (`_gPhysBase`/`_gPhysSize`/`_pmap_valid_page`), `Sm8750SmmuLock` in `ARMPlatformStandIn`, narrowed USB SMMU (`0x40`) + reclaim fault clear |
| **02** | [`patches/02-piano-dwc3-handoff-repeater-sleep.patch`](patches/02-piano-dwc3-handoff-repeater-sleep.patch) | `31466` | `a56926d81af9138143b8cc9ba3795e7e8b7bccc54d284254b60baae5f0ca4ac3` | `PianoDwc3` `kAskCancel`/`kHoReleasing`, `PMIH010x` `{0f,01,03,05}` repeater save/restore, `drainEvents()` + 8-branch GCC clock gate + `PWRSTS_RET_ON` GDSC |
| **03** | [`patches/03-piano-power-ucsi-wake-otg-mux.patch`](patches/03-piano-power-ucsi-wake-otg-mux.patch) | `64439` | `e34d56b5bdf203286f6b703e46f5d3e0d2c77bc378bbb420b0c8eff6148ce4f3` | `PianoPower` `piano_usbc_wake_attach` (`UsbcWake`), safe `1250 mA` MCA OTG + SC8541 mutex, thread-safe `DIO4485` DP mux (`piano_dio4485_set_dp_mode`) |
| **04** | [`patches/04-piano-usbhost-irq-role-dock-lpm-ncm.patch`](patches/04-piano-usbhost-irq-role-dock-lpm-ncm.patch) | `143473` | `58c617032d51e48a0db60628972e782492bc52e6e65866e4a466570e1d615510` | `NubSource` SPI 133 IRQ + `interruptsOn()`, `STAR 4846132`/`GUCTL1`, `dock-power`, `session-lifecycle`, `handoff-cancel`, `USB2LPMPolicy=0`, `piano_usbc_wake_attach`, `realtek8153patcher: 5.0.0`, `UsbcDrSwapBroker`/`PinD`/`Power` |
| **05** | [`patches/05-piano-dp-hdmi-audio-dpu-cursor.patch`](patches/05-piano-dp-hdmi-audio-dpu-cursor.patch) | `180688` | `b3d501add3666e10eaf21cb2557d2787dc9e369b600a8693e52b866a00cb1b3d` | `QmpComboArbiter`, `DpHdmiBranch`, `DpEdidQuirks`, opt-in `DpAudioSdp`, store-free `PianoDp` + `piano_dio4485_set_dp_mode`, `DpuCursorYield` anchored on live `v13.19` `DpuFlip` |
| **06** | [`patches/06-piano-usbc-ctl-tool.patch`](patches/06-piano-usbc-ctl-tool.patch) | `28144` | `06518b77dc6de49d82cffb85ff2fcc3d68cdf8f8200eae3075a872e111b5df65` | `tooling/native/piano-usbc/{piano-usbc-ctl.c,Makefile,tests/test_piano_usbc_ctl_host.sh}` |

---

## 2. Applying Directly to Debian `$SRC` (When Main Thread Integrates)

1. Dry-run verify first:
   ```bash
   cd ~/piano-macos-build/Snapdragon8Elite-Hackintosh
   cat ~/piano-macos-build/usb-host-hdmi/patches/0[1-6]-*.patch | git apply --check -
   ```
2. Apply sequentially (`01` -> `06`):
   ```bash
   for p in ~/piano-macos-build/usb-host-hdmi/patches/0[1-6]-*.patch; do
     git apply "$p"
   done
   ```
3. Run the unified verification gate (`JOBS=2`, `100%` read-only if checked prior to applying, or against an ephemeral worktree):
   ```bash
   JOBS=2 CC=clang CXX=clang++ ASAN_OPTIONS=detect_leaks=0 \
     bash ~/piano-macos-build/usb-host-hdmi/verify_all.sh
   ```

---

## 3. Staging `piano-usbc-ctl` (`arm64e`), Trustcache & Build Notes

1. **Cross-compiled 4K-signed `arm64e` binary** (Debian `~/piano-macos-build/usb-host-hdmi/arbiter/piano-usbc-ctl` or rebuilt via `make -C tooling/native/piano-usbc all verify`):
   - Size: `52,976` bytes (`MH_MAGIC_64`, `CPU_SUBTYPE_ARM64E`, `minos 27.0`, `sdk 26.1`, `pageShift=12` = `4096 B`)
   - **SHA-256**: `68fcc319e2190ab157d66674268e72e4cb07ab6ed7a2805a9b44025e6b549bac`
   - **40-hex CDHash**: `d7d1d3eb15e6379e596b7fb4ab96c0a7df9619b0`
2. **Append CDHash to `kernel.macho.trustcache`** when staging onto persistent Data (`/usr/local/bin/piano-usbc-ctl`):
   ```bash
   python3 ~/piano-macos-build/Snapdragon8Elite-Hackintosh/out/k273/k27-tree/sources/UniXNU/scripts/trust-append-module.py \
     <in-trustcache> <out-trustcache> d7d1d3eb15e6379e596b7fb4ab96c0a7df9619b0
   ```
3. **Note on `PianoUsbHostStackA2` KC Build**: Enable `PIANO_USBHOST_A2=1` (or `PIANO_KEXT_PROFILE=usbhost-a2`) in `build-native-image.sh` only when explicitly building an opt-in USB Host image; daily images stay `PIANO_EXTRA_ARGS=""` with `+0 B` `legacy_clip()` impact (`ERHAI-REFERENCE-AUDIT.md` §2).
4. **Upstream Pre-Existing `PianoDpu.cpp` Note**: Live Debian `$SRC/package/PianoDpu/PianoDpu.cpp` currently carries `kSleepPages` duplicated verbatim inside the Main Thread's tree (untouched by Patch `05`); `dp-hdmi/run_tests.sh` deduplicates it solely inside its ephemeral temporary worktree for `build-native-piano-dpu.sh` verification.
