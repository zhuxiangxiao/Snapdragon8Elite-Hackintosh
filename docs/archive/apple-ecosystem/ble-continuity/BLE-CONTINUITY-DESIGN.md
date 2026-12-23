# Apple Continuity BLE & `ErhaiBtHciShim` Design (`piano` / SM8750 / WCN7860 / macOS 27.3 `26C5035r`)

> **Scope & Policy**: Engineering design, patch integration audit, `0x004C` Continuity TLV codec, `LeConfigCache` sleep/wake replay cache, `ErhaiBtHciShim` H4 compatibility bridge, `FeatureUnlock` readiness evaluator, and zero-CLT tablet diagnostic probe under `docs/apple-ecosystem/ble-continuity/`.
> **External Reference Policy**: Only `https://github.com/yzddmr6/onepluspad-2pro-macos` (`reference/onepluspad-2pro-macos`, `erhai v0.7.1`, `70bcdae`) is used as external SM8750/macOS reference alongside verified local `piano` hardware bindings.

---

## 1. Clean `PianoBluetooth` & Platform Baseline Audit

### 1.1 Kernel Driver Baseline (`package/PianoBluetooth/`)

In the clean Debian `drivers/PianoBluetooth/` tree, the active WCN7860 driver components are:

- **`HciH4.h`**:
  - `H4Decoder::kMax = 4 + 1024` (hard invariant asserted by `tests/hci_link_model_host.cpp`).
  - `H4LeMaskPatcher`: intercepts `0x2001` (`HCI_LE_Set_Event_Mask`) when `piano-bt-lemask=1` and ORs bit 6 (`0x40`, LE Data Length Change) and bit 11 (`0x0800`, LE PHY Update Complete), turning `0x101f` into `0x185f`.
  - `LeReadyAssist`: injects synthetic no-change `0x3e/0x07` (27 octets / 328 us) and `0x3e/0x0c` (1M / 1M PHY) events (`piano-bt-lerdy=1`, `kStepMs = 750`) when a passive peer/controller omits them before GATT/SMP starts.
  - `RadioRssi`: telemetry buckets across LE (`0x02`/`0x0d`) and Classic (`0x22`/`0x2f`) reports.
- **`QbtTty.c` & `BtUartRing.h`**:
  - `BT_TTY_FIFO = 8192u` (`BtUartRing.h:12`), `qbt_transport_active()`, `qbt_transport_tx_take()`, `qbt_transport_receive()`, `qbt_transport_boot_result()`, `qbt_transport_power_result()`, sysctls `machdep.piano_bt_{boot,firmware,power_on,lemask,lerdy}`.
- **`BtHostConfig.h`**: Absent in the clean baseline tree and introduced cleanly as a standalone header by `bt_host_config_le.patch` (`struct HostReplay`, `class LeConfigCache`, `replayLeConfig`, `sizeof(LeConfigCache) = 3512` B).

### 1.2 Path A Userspace Runtime (`tooling/native/piano-bluetooth/`)

Path A binaries (`userland/Type0.c`, `userland/BlueTool.c`, `patcher/native_macos27.py`, `mount-runtime.c`, `probe.m`, `build-runtime.py`):

- **`Type0.c` & `native_macos27.py`**:
  - `ADV_CAPACITY = 6` (`native_macos27.py:79`, `Type0.c:132`): clamps concurrent ExtAdv handles (`0x203b`) to `<= 6`.
  - `THIRD_PARTY_LE_EVENT_MASK` (`0x10095d54b`, `native_macos27.py:31,182`): sets `LE_EXTENDED_ADVERTISING_REPORT_BIT` (`0x101f`).
  - `ADV_ADDRESS_FLAG_CLEAR` (`0x100591454`, `native_macos27.py:42,214`): preserves per-advertising-set RPA assignment (`0x2035`).
  - `ROOT_KEY_STORE_CHECK` (`0x100824864`, `native_macos27.py:65,274-277`): allows `bluetoothd` volatile root keys when persistent Keychain access is unavailable.

### 1.3 `configs/k273-adt.toml` Identity Baseline

- `model = "Mac17,11"`, `target-type = "K114c"`, `board-id = 4`, `chip_id = "6050"`, `vmm-present = 0` (`kern.hv_vmm_present == 0`), `mac-address-wifi0 = "025049414e01"`, `unique-model = "K114cAP"`, `product-name = "Xiaomi Pad 8 Pro"`.

---

## 2. `ErhaiBtHciShim`, PAwR Bit 40 & LE ACL `PB` Fix (`bt_erhai_hci_shim_pawr.patch`)

`bt_erhai_hci_shim_pawr.patch` ports `ErhaiBtHciShim.h` from `onepluspad-2pro-macos` (`drivers/soc/bluetooth/ErhaiBtHciShim.h`, `namespace pianobt`) onto clean `package/PianoBluetooth/` with dual-mode behavior and **zero breakage of `H4Decoder::kMax = 4 + 1024`**:

### 2.1 Path A Legacy Mode (`piano-bt-shim=0`, `transport-encoding=1`)

1. **BT 5.4 PAwR Bit 40 Unconditional Protection + `0x2003` Feature Learning (`HciH4.h` `H4LeMaskPatcher`)**:
   - `onEvent(const uint8_t *ev, size_t len)` learns local LE features from `0x2003` (`HCI_LE_Read_Local_Supported_Features`) Command Complete (`ev[6..13]`) and resets learned features on `0x0c03` (`HCI_Reset`) or `reset()`.
   - When `0x2001` (`HCI_LE_Set_Event_Mask`) passes through `patch(...)`, **byte 5 bit 0 (bit 40, PAwR / LE Enhanced Connection Complete v2) is unconditionally cleared (`b &= ~0x01u`) unless `0x2003` reported `leFeatures[5] & 0x18u`**. On WCN7860 `BTFW.GANGES` (`leFeatures[5] = 0x65`), leaving bit 40 set causes WCN7860 to silently drop Controller->Host LE ACL RX packets over UART.
   - `kAdd0` (`0x40`) and `kAdd1` (`0x08`) remain gated by `enabled` (`machdep.piano_bt_lemask`) and additionally respect learned `leFeatures[0] & 0x20u` / `leFeatures[1] & 0x09u`. Increments `Stats::pawrCleared` (`piano-bt-h4-pawr-cleared`).
2. **LE ACL TX `PB=0b10 -> 0b00` Normalization (`HciH4.h` `H4LeAclPbPatcher`)**:
   - Learns active LE connection handles (`kMaxHandles = 32`) from `0x3e/0x01`, `0x3e/0x0a`, `0x3e/0x29` (`status == 0x00`), removes on `0x05` Disconnection Complete (`status == 0x00`), and clears on `0x0c03` `HCI_Reset`.
   - Normalizes Host->Controller ACL TX headers with `PB=0b10` (`(hdr_[1] & 0x30u) == 0x20u`) to `PB=0b00` per Bluetooth Core Spec Vol 4 Part E 5.4.2 across arbitrary TX chunk splits, while leaving BR/EDR ACL handles untouched (`piano-bt-h4-le-acl-pb-fixed`).

### 2.2 Default Stock `bluetoothd` Mode (`piano-bt-shim=1`, `transport-encoding=3`)

Active by default (`piano-bt=5`, or explicitly `piano-bt-shim=1`; pass `piano-bt-shim=0` to revert to Path A):

- **`publishRadio()`**: sets `transport-encoding = 3` instead of `1` so stock macOS `BlueTool` / `bluetoothd` binds to the POSIX UART endpoint without requiring `/usr/lib/QcaBTType0.dylib` or rootfs modifications.
- **Static `ErhaiBtHciShim` (`gShim`)**: file-scope static instance reset in `start()` (`fShim = &gShim; fShim->resetController();`), avoiding heap allocation/UAF races against the non-exiting worker thread while keeping `PumpShim` kernel stack frames compact (`176 B` in `pumpShim()`, `448 B` in its `flush` lambda, far below `1536 B` / `2048 B`).
- **Session & Controller Lifecycle**: resets `fShim->resetSession()` when `!qbt_transport_active()` and `fShim->resetController()` in `resetTransportStream()` (faults & sleep `quiesce()`).
- **Full `ErhaiBtHciShim` Behavior**:
  - H4 TX frame reassembly up to `kTxBufBytes = 2064` B (A2DP MTU intact, unknown/oversized frames drained cleanly).
  - Local Command Complete replies (`kBcm4355ChipId = 0x85`) for Broadcom/Apple vendor commands (`0xfc79`, `0xfc5a`, `0xfc01`, `0xfc1c`, `0xfc1e`, `0xfc7e`, unknown `0xfc* -> 0x01`) plus `0x0c5a` / `0x0c5b`.
  - Patches `0x1002` byte 18 `|= 0x0c`, learns `0x1005` SCO MTU (drops invalid/oversized SCO TX), strips unprogrammed random `Own_Address_Type` bit 0 (`0x2006`/`0x200b`/`0x200d`/`0x2036`/`0x2041`/`0x2043`), forces HCI-over-UART SCO paths on `0x043d`/`0x043e`.
  - Enforces PAwR bit 40 stripping + `0x2003` gating + LE ACL `PB=0b10 -> 0b00`, recovers `RxFramer` immediately on corrupt ACL/ISO lengths `> kMaxRxFrameBytes` (`2069` B), and injects `0x3e/0x07` & `0x3e/0x0c` after `0x3e/0x04`.
  - Exposes live IORegistry stats (`piano-bt-shim`, `piano-bt-h4-pawr-cleared`, `piano-bt-h4-le-acl-pb-fixed`, `piano-bt-h4-vsc-replies`).

---

## 3. XNU `libkern` Signed Block Descriptors Audit

Audited `reference/onepluspad-2pro-macos/kernel/patches/xnu-12377.121.6/local/libkern-support-signed-macos-block-descriptors.patch` (`ptrauth_key_asda` in `_Block_copy` / `_Block_get_descriptor`) against Debian XNU trees:

1. **Active `k273` (`macOS 27.3`) XNU Tree (`Snapdragon8Elite-Hackintosh/out/k273/k27-tree/out/k27/xnu/libkern/`)**:
   - **`libclosure/runtime.cpp` lines 304-321** (`_Block_copy`): already implements hybrid signed Block descriptor resigning under `#if __has_feature(ptrauth_calls)` using `_Block_descriptor_ptrauth_discriminator` (`0xC0BB`), `ptrauth_strip(..., ptrauth_key_asda)`, `ptrauth_sign_unauthenticated`, and `ptrauth_auth_and_resign` (without needing `XNU_TARGET_OS_OSX`).
   - **`libkern/Block_private.h` lines 436-465** and **`out/x12377/build/xnu/k27-native-obj/EXPORT_HDRS/libkern/libkern/Block_private.h` lines 436-465** (`_Block_get_descriptor`): already implements hybrid arm64e descriptor authentication—authenticating `0xC0BB` PACDA-signed descriptors (`26C5035r` kexts), accepting canonical unsigned descriptors (`raw == stripped`), and trapping via `ptrauth_auth_data` on corrupt PACs.
   - **Verdict**: Already 100% present in the active `k273` tree (`kernel-k273-v13.20-erhai-native.macho`); **no XNU patch is emitted**, avoiding merge conflicts.
2. **Older Dec 5 Base Tree (`unixnu-research/k27-tree/out/k27/xnu`)**:
   - Still carries stock `#if __has_feature(ptrauth_signed_block_descriptors)` (`runtime.cpp:307`, `Block_private.h:439`). Always set `PIANO_K27_TREE=$SRC/out/k273/k27-tree` when compiling kexts against `k273`.

---

## 4. `BtHostConfig.h` Sleep/Wake LE Continuity Cache (`bt_host_config_le.patch`)

`bt_host_config_le.patch` adds standalone `package/PianoBluetooth/BtHostConfig.h` (`sizeof(LeConfigCache) = 3512` B, zero heap allocation, rebased to clean `QcaCodec.h` `SetupIo` without `io.nowUs`):

- Tracks `0x2001` (LE Set Event Mask), `0x2005` (LE Set Random Address), legacy LE Adv/Scan (`0x2006`, `0x2008`, `0x2009`, `0x200a`, `0x200b`, `0x200c`), up to 6 ExtAdv handles (`0x2035..0x2039`, `0x203c`, `0x203d`), ExtScan (`0x2041`, `0x2042`), and `0x0c03` (`HCI_Reset`).
- **Deterministic Replay Ordering (`replayLeConfig`)**:
  1. Disable phase: `0x2039 [0x00, 0x00]`, `0x200a [0x00]`, `0x2042 [0x00, ...]`, `0x200c [0x00, 0x00]`.
  2. Config phase: `0x2001` -> `0x2005` -> legacy params/data -> per-slot `0x2036` BEFORE `0x2035` -> reassembled complete `0x2037`/`0x2038` -> `0x2041`.
  3. Enable phase: only slots/scans previously enabled (`0x200a`, `0x200c`, `0x2039 [0x01, ...]`, `0x2042 [0x01, ...]`).

---

## 5. Continuity `0x004C` TLV Codec & `FeatureUnlockGate` (`apple_continuity_tlv.h`)

`apple_continuity_tlv.h` provides clean-room C++17 codecs, sleep/wake cache, `FeatureUnlockGate` (`Mac17,11` / `K114cAP`, `hv_vmm_present == 0`), and Section 4 `ErhaiBtHciShim`:

| Continuity TLV Type | Feature | Min Len | Role on `Mac17,11` (`26C5035r`) |
|---|---|---|---|
| `0x05` | AirDrop | `18` | Contacts short-hash advertisement / discovery (`sharingd` + `awdl0`) |
| `0x06` | HomeKit | `7` / `13` | Accessory status & state number |
| `0x07` | Proximity Pairing | `14`+ | AirPods/Beats battery & lid state |
| `0x09` / `0x0A` | AirPlay Target / Source | `6` / `1` | AirPlay receiver & target IPv4 presence (`awdl0`) |
| `0x0B` | Magic Switch | `3` | Apple Watch unlock / wrist confidence |
| `0x0C` | Handoff | `14` | `AES-256-GCM` `NSUserActivity` / Universal Clipboard (`K_BLE` via IDS/Keychain) |
| `0x0D` / `0x0E` | Tethering Target / Source | `4` / `6` | Instant Hotspot battery & cellular signal |
| `0x0F` | Nearby Action | `2` / `5`+ | Wi-Fi password share, Continuity Camera, setup triggers |
| `0x10` | Nearby Info | `2` / `5` | Always-on Continuity presence & 3B AuthTag |
| `0x12` | Find My | `2` / `25` | Offline Finding P-224 key (`22B` + keyBits + hint) |

---

## 6. Verification & Diagnostic Results

### 6.1 Host & Arm64e Kext Verification (Debian `piano-debian`, `CC=clang CXX=clang++`, `ASAN_OPTIONS=detect_leaks=0`)

1. **Patch Dry-Run Checks on `$SRC`**:
   - **`bt_host_config_le.patch`**: passes `git apply --check` and `patch --dry-run -p1` on BOTH the pre-16:58 baseline and the live post-17:03 `$SRC/package/PianoBluetooth/` tree (`checking file package/PianoBluetooth/BtHostConfig.h`).
   - **`bt_erhai_hci_shim_pawr.patch`**: passed `git apply --check` and `patch --dry-run -p1` cleanly on the pre-16:58 clean `$SRC/package/PianoBluetooth/` baseline (`ErhaiBtHciShim.h`, `HciH4.h`, `PianoBluetooth.cpp`, `tests/bt_host.cpp`). Note: at `2026-12-09 16:59-17:03 CST`, external changes landed directly in `$SRC/package/PianoBluetooth/` (`PianoBtHciShim.h`, `PianoBtUartIrq.h`, `PianoBluetooth.cpp` `fShim` + unconditional `encoding = 3`, `HciH4.h` `kMax = 4 + 2064`), so on the post-17:03 `$SRC` tree `bt_erhai_hci_shim_pawr.patch` conflicts with `PianoBluetooth.cpp` (9/14 hunks) because `PianoBtHciShim` (PAwR bit 40, `0x2003` gating, LE ACL `PB=0b10 -> 0b00`, `0x3e/0x04 -> 0x07/0x0c`, VSC replies) is already active there; the patch remains preserved for clean baseline / `piano-bt-shim=0|1` A/B toggle integration.
2. **`PianoBluetooth` Host Unit Tests (isolated `/tmp/ble-continuity-work/repo` with BOTH patches applied)**:
   - `bt_host` (includes `testPawrAndLeAclPbAndErhaiShim()`): **`bt_host: all tests passed`**
   - `hci_link_model_host`: **`PASS offline H4 framing, LE mask and features, timeout recovery, SMP/HOGP and ordered sleep/wake`**
   - `bt_bringup_host`: **`bt_bringup_host: all tests passed`**
   - `bt_nvm_uart_unit_host`: **`PASS NVM bounds, firmware segment boundaries, 2400 H4 packets across GENI/tty wraps, and repeat power/credit cleanup`**
   - `run-firmware-host.py` (clean `$SRC`): **`PASS firmware adapter: prefix geometry, strict FAT16/32, real UFS path/cache, fallback, allocation/read errors, corruption and physical bounds`**
3. **Standalone `ErhaiBtHciShim` Test Suite (`onepluspad-2pro-macos/drivers/soc/bluetooth/tests/hci_shim.cpp` ported to `pianobt`)**:
   - **`hci_shim: Broadcom VSCs, continuous RX framer, LE address/mask/PB sanitization, ready events, HFP/SCO routing, oversized drop and A2DP MTU PASS`**
4. **`BtHostConfig.h` Host Test & Stack Frame Gate**:
   - `test_le_config_host`: **`test_le_config_host: all passed (sizeof LeConfigCache=3512, cached=31, ok=31)`**
   - `stack_check.cpp` (`-O2 -Wframe-larger-than=1536 -Werror`): **PASS**
5. **Extended `ble_continuity_host.cpp` (Continuity `0x004C` + `BtLeContinuityCache` + `FeatureUnlockGate` + `ErhaiBtHciShim`)**:
   - **`ble_continuity_host: all passed`**
6. **Arm64e Kext Object Compilation & Kernel Stack Gate (`k273/k27-tree`)**:
   - `build-native-kext.py` (`PianoBluetooth.cpp` + `NativeKextGlue.cpp` + `BtFirmware.c` + `QbtTty.c` + `FatVolume.c`): **5 objects built cleanly**
   - `check-kext-imports.py` vs `kernel-k273-v13.20-erhai-native.macho`: **`356 imports from the kernel, 7 from the libraries (...), 0 unresolved`**
   - `llvm-objdump -d PianoBluetooth.o`: max modified/new frame **`448 B`** (`__ZZN14PianoBluetooth8pumpShimEvENK3$_0clEv`), `__ZN14PianoBluetooth8pumpShimEv` **`176 B`**, well under `1536 B` / `2048 B` (`__ZN14PianoBluetooth6surveyEv` `2096 B` is untouched baseline).
7. **Live Diagnostic Probe (`tablet_ble_continuity_diag.pl`)**:
   - **`perl -c` -> `syntax OK`**. Queries baseline sysctls (`machdep.piano_bt_{boot,firmware,power_on,lemask,lerdy}`), supports both Path A (`/usr/lib/QcaBTType0.dylib`) and `piano-bt-shim=1` stock `bluetoothd` A/B runs, and bounds all subprocesses with `alarm(12)` without invoking CLT stubs.
