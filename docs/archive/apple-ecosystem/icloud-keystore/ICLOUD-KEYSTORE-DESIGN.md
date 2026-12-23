# iCloud / KeyStore / FairPlay / Identity Architecture (`piano`, macOS 27.3 `26C5035r`, M1–M2)

> **Sole External Reference Policy**: All cross-port designs in this directory exclusively reference `https://github.com/yzddmr6/onepluspad-2pro-macos` (`erhai v0.7.1`, commit `70bcdae`) alongside verified local `piano` hardware bindings (`D:\piano-macos\docs\adr\ADR-002-keystore-auth-boundary.md`).

---

## 1. Deliverables & Artifact Map

| File | Purpose | Status |
|---|---|---|
| `software_aes_fairplay_uid_erhai.patch` | Rebased `SoftwareAES/NativeAES.cpp` UID1-derived FairPlay selectors (`0x899`, `0x89c`, `0x89d`, `0x8a4`) from `/chosen/unique-chip-id` SHA-256 | Verified `patch --dry-run`, `git apply --check`, `build-native-kext.py` (`arm64e`) |
| `fairplay_uid_host.cpp` | Host ASan/UBSan test harness for UID SHA-256 derivation, selector/ECID isolation, AES-128-CBC symmetry, and `-22` unsupported status | `PASS checks=169` on Debian (`clang++`, ASan+UBSan) |
| `keystore_standin_ecosystem.patch` | Rebased `ARMPlatformStandIn/KeyStoreStandIn.cpp` merging `erhai` `UKB2` `UserBagStore`, `applekeystored` `kCapBags`, `BluetoothServices` `kCapState`, `ADR-002`, `RefKey` (`sel=43`), `GetConfig` (`sel=31`), `SIDP` (`sel=84`), `homed`/`willowd`, and `AksOpenedEco` allowlist | Verified `patch --dry-run`, `git apply --check`, `build-native-kext.py` (`arm64e`, max stack `0x440`), `ks_erhai_host`, `ks_piano_host` (`304` checks) |
| `keystore_ecosystem_policy.h` | Pure C++17 shared contract for `ADR-002` open/selector gating, `UKB2` 24-byte header & handle router, `10/11/12`-char serial validator, and `DRID` v2 `IDENTITY.BIN` pack/parse/IEEE CRC32 validator | Header compiled cleanly (`-Wall -Wextra -Werror`) |
| `keystore_ecosystem_host.cpp` | 6-suite Linux host test executable covering `ADR-002`, `secd`/`bluetoothd`/`homed`, ecosystem `MAXCOMLEN=16` allowlist, `applekeystored`/`UKB2`, and `DRID` v2 `IDENTITY.BIN` | `PASS (1679 assertions across 6 suites)` on Debian (`clang++`, ASan+UBSan) |
| `tablet_iservices_diag.pl` | Live macOS 27.3 `COM5` diagnostics script (zero CLT stubs, `alarm 12` guards) checking `SoftwareAES`, `AppleKeyStore` properties, SysCfg, `DRID`/NVRAM identity, and ecosystem daemons | `perl -c` syntax verified |

---

## 2. Module 1 — `SoftwareAES` Per-UID FairPlay Selectors (`0x899`, `0x89c`, `0x89d`, `0x8a4`)

### 2.1 Audited Baseline (`package/SoftwareAES/NativeAES.cpp`)
In unmodified Debian `$SRC/package/SoftwareAES/NativeAES.cpp` (309 lines):
- Selectors `0` (raw caller key), `2212` (`0x8a4`, AppleImage4 nonce entangling), and `0x899` (FairPlay) were supported, **but** `0x8a4` and `0x899` derived repeating keys from constant ASCII strings (`"UniXNU-piano SoftwareAES device key"` and `"UniXNU-piano SoftwareAES FairPlay key"`).
- Selectors `0x89c` and `0x89d`, `#include <libkern/crypto/sha2.h>`, `#include <IOKit/IODeviceTreeSupport.h>`, and `/chosen/unique-chip-id` reading were missing.

### 2.2 Rebased Design (`software_aes_fairplay_uid_erhai.patch`)
Adapted directly from `onepluspad-2pro-macos/drivers/common/crypto/fairplay-uid-selectors.patch`:
1. **Selector Table**: `{0x899, 0x89c, 0x89d, 0x8a4}`, each paired with its domain-separated label (`"UniXNU software AES key 0x..."` including the trailing NUL byte via `sizeof(...)`) and usage counter (`native_aes_fairplay_key_uses` / `native_aes_nonce_key_uses`).
2. **Per-Unit ECID Binding**: `readUniqueChipId()` queries `/chosen` property `unique-chip-id` (`>= 8` bytes, little-endian `uint64_t`) and fails closed (`false`) if missing, truncated, or zero.
3. **128-bit Key Derivation**: `derivedDeviceKey()` computes `SHA256(label_with_nul || chip_u64_le)` and populates a 128-bit (`bits = 128`) key scrubbed immediately after `performAES()` via RAII `DerivedKeyScrubber` (`cc_clear`).
4. **Strict Unsupported Boundary**: Non-128-bit keys on derived selectors, `operation != IOAESEncrypt && IOAESDecrypt`, shared GID/DKEY/wrapped selectors (`0x8a1`, `0xbb8`, `0xc1c`, `0xc1e`, `0x80000000`), and missing ECID all return `kIOReturnUnsupported` (`0xe00002c7`, mapped by `FairPlayIOKit` to status `-22`) and record `native_aes_last_unsupported_selector`.

---

## 3. Module 2 — `AppleKeyStore` UKB2 `UserBagStore` + `ADR-002` + Ecosystem Allowlist

### 3.1 Capability Matrix & Client Admission (`keystore_standin_ecosystem.patch`)

| Caller / Daemon | Match Condition | Caps | `readOnlyState` | `authRole` | Counter Property | Key / Bag Policy |
|---|---|---|---|---|---|---|
| Hard-blocked auth/keybag | `SecurityAgent`, `AuthorizationHos*`, `authd`, `loginwindow`, `opendirectoryd`, `keybagd` | None | N/A | N/A | `AksRefused` | Always refused (`kIOReturnNotReady`) before entitlements (`ADR-002`) |
| Auth UI (`role=1`) | `coreautha`, `LocalAuthentica*`, `CoreAuth*` (requires `piano-aks-ui=1`, `mode != 0`) | `kCapState` | `true` | `1` | `AksOpenedAuth` | System `0`/`-3` unlocked; `-501`, `-2`, `getSystem(501)` return `kAksNotFound`; key ops `kAksUnsupported` |
| `coreauthd` (`role=2`) | `strcmp(who, "coreauthd") == 0` (requires `piano-aks-ui=1` or `admin+keys`, `mode != 0 && mode != 2`) | `kCapState` | `true` | `2` | `AksOpenedAuth` | Same `ADR-002` isolation even when `coreauthd` holds `isAdmin + access-keychain-keys` |
| `applekeystored` | `isAdmin && domain.select && config.set.user_uuid` | `kCapState \| kCapBags` | `false` | `0` | `AksOpenedBag` | Unlocks `sel=2,3,4,5,6,12,13` on `UKB2` staging/user bags; `wrap`/`unwrap`/`RefKey` return `kIOReturnNotPermitted` |
| System `secd` | `isAdmin && access-keychain-keys` | `kCapState \| kCapKeys` | `false` | `0` | `AksOpenedSys` | System bag `0`/`-3` keys & `sel=43` RefKey; user bags `-2`/`-501`/`1` return `kAksError`/`kAksNotFound` |
| `bluetoothd` | `isAdmin && com.apple.BluetoothServices` | `kCapState` | `false` | `0` | `AksOpenedSys` | System state only (`erhai` parity); `-501` `deviceState` returns `kAksNotFound`; key/bag ops `kIOReturnNotPermitted` |
| User `secd` (`UID >= 500`) | `!isAdmin && strcmp(who, "secd") == 0 && access-keychain-keys` | `kCapState \| kCapKeys` | `false` | `0` | `AksOpenedUserSecd` | Per-UID `userClassKey(uid, keyclass)` via `-uid` or `-2`; gated by `applekeystored` lock state |
| HomeKit (`homed`, `willowd`) | `!isAdmin && (homed \| willowd)` | `kCapState [\| kCapKeys]` | `!canAccessKeys` | `0` | `AksOpenedSys` / `AksOpenedUi` | Preserves `sel=43 RefKey` when entitled; read-only state if unentitled |
| Ecosystem Daemons (17) | `piano-aks-ui=1` & `isEcosystemServiceProcess(who)` | `kCapState` | `true` | `0` | `AksOpenedEco` | Read-only system + `-501`/`-2` state, `sel=31`, `sel=84 (0x1a)` SIDP; key ops `kAksUnsupported`, bag ops `kIOReturnNotPermitted` |
| Generic UI / Non-Auth Apps | `piano-aks-ui=1 && !isAdmin && !canAccessKeys` | `kCapState` | `true` | `0` | `AksOpenedUi` | Read-only device/lock state & `sel=31` / `sel=84` |

**XNU `MAXCOMLEN=16` Truncation Note**: `proc_name(proc_selfpid(), who, 32)` returns `p_comm` truncated to 16 chars (`"AuthorizationHos"`, `"identityservices"`, `"fairplaydeviceid"`). Both `KeyStoreStandIn.cpp` and `keystore_ecosystem_policy.h` match exact 16-char prefixes as well as full names.

### 3.2 `UKB2` Per-UID Bag Lifecycle & Key Hierarchy (`UserBagStore`)
- **System Key**: `deviceKey = SHA256("UniXNU AppleKeyStore v1" || chip_id)` (unchanged — preserves bit-for-bit compatibility with existing Bluetooth/system keychains on handle `0`/`-3`).
- **User Bag UUID**: `userBagUuid(uid) = SHA256(deviceKey || 'V' || le32(uid))[:16]`.
- **User Class Key**: `userClassKey(uid, class) = SHA256(deviceKey || 'K' || le32(uid) || le32(class))`.
- **24-Byte `UKB2` User Bag Blob**: `"UKB2"` (`0..3`) | `version=1` (`4..7`) | `uid` (`8..11`) | `reserved=0` (`12..15`) | `SHA256(deviceKey || 'B' || header[0..15])[:8]` (`16..23`).
- **Handle Routing**:
  - `kStagingHandle = 1`: active after `createBag (sel=2)` (`uid=0, unlocked=true`) or `loadBag (sel=6)` (`uid=blob.uid, unlocked=false`), persisted/bound via `saveBag (sel=3)` / `setSystem (sel=5)`, cleared via `unloadBag (sel=4)` without unregistering the UID node.
  - `kSessionHandle = -2`: maps to `-callerUid` (`UID >= 500`) for entitled `secd`, blocked for `root` `secd`/`applekeystored` (`kAksError`), returns `kAksNotFound` for `coreauthd`/`coreautha`.
  - `-uid` (`<= -500`): `applekeystored` queries registered slots (`kAksNotFound` until `setSystem`), toggles `lockBag (sel=13)` / `unlockBag (sel=12)` gating user `secd` crypto; non-auth read-only clients (`ControlCenter`, `AksOpenedEco`) receive unlocked read-only defaults even before registration.
- **Preserved `piano` Features**: `sel=43` RefKey AEAD (`oc`, `oe`, `od`, `ow`, `ouw`, `ocwe`, `ocww`, `odel`, `oskc`, `orwk`, `ovk`), `sel=31` `encodeDeviceConfig` (`gp=0`), `sel=84` `op=0x1a` SIDP 25-byte zero status (`{0x30, 0x17, 0x04, 0x15, 0...}`), `piano-aks-ui`, `piano-aks-auth`, and runtime `sysctl machdep.piano_aks_auth` (`0..5`).

---

## 4. Module 3 — Task 3 Audit: `DiagnosticDataStandIn.cpp`, `SysCfg`, `DRID` v2 & Builtin `en0`

### 4.1 Verified State of `DiagnosticDataStandIn.cpp` & `SysCfg`
Audited Debian `$SRC/package/ARMPlatformStandIn/DiagnosticDataStandIn.cpp` (56 lines), `tooling/k27/kext/ARMPlatformStandIn.json`, `configs/k273-adt.toml`, `tooling/adt/check-syscfg.py`, and `tooling/adt/make-piano-adt.py` against `onepluspad-2pro-macos/drivers/common/platform/DiagnosticDataReadOnly.cpp` (32 lines) and `boards/erhai/board.toml`:
1. **`AppleDiagnosticDataSysCfg` Already Satisfied (No Functional Patch Needed)**:
   - `DiagnosticDataStandIn.cpp` defines both `AppleDiagnosticDataAccess` and `AppleDiagnosticDataAccessReadOnly` (matched on `IOResources` in `ARMPlatformStandIn.json`), publishing `AppleDiagnosticDataSysCfg` as 24 bytes of `0xFF` (`kErased[24]`) and `IOService::registerService()`.
   - `configs/k273-adt.toml:59` sets `syscfg-v2-data` under `/chosen` to 24 bytes of `0xFF`, enforced at image build time by `tooling/adt/check-syscfg.py`.
   - Difference vs `erhai`: `erhai`'s `DiagnosticDataReadOnly.cpp` inherits `IOService` directly on `IOPlatformDevice`/`chosen` and copies `/chosen/syscfg-v2-data` dynamically instead of hardcoding `kErased[24]`. Current `piano` builds already satisfy userspace `AppleDiagnosticDataAccessReadOnly` waits with zero functional `SysCfg` gap.
2. **Identified ADT / Identity Gaps for M3+ Apple ID / iServices**:
   - `configs/k273-adt.toml` currently lacks `[adt.product.u32] udid-version = 2` (used in `onepluspad-2pro-macos/boards/erhai/board.toml:47`).
   - `configs/k273-adt.toml:28,64` uses retired shared placeholders (`"serial-number" = "DVMPIANO001"`, `"mac-address-wifi0" = "025049414e01"`) and omits per-unit `MLB` and `ROM` (only `mac-address-bluetooth0` is ECID-derived in `tooling/adt/make-piano-adt.py:149-150`).
   - Next integration step should adopt `onepluspad-2pro-macos/tools/installer/identity.py` + `boot/darwin/DarwinBundle.c` (`DRID` v2 `EFI/DARWIN/IDENTITY.BIN`) and `drivers/common/network/null-ethernet-address.patch` (builtin `en0` MAC):

```text
DRID v2 Binary Layout (64 bytes, little-endian, EFI/DARWIN/IDENTITY.BIN):
  [0..3]   "DRID" magic (4B)
  [4..5]   u16le version = 2
  [6..7]   u16le reserved = 0
  [8..15]  u64le unique-chip-id (non-zero, non-all-FF)
  [16..21] mac-address-wifi0 (6B unicast, non-zero, non-FF, non-placeholder)
  [22..27] reserved = 0 (6B)
  [28..37] serial (10 uppercase ASCII [A-Z0-9])
  [38..54] mlb (17 uppercase ASCII [A-Z0-9])
  [55..59] reserved = 0 (5B)
  [60..63] u32le IEEE 802.3 CRC32(bytes[0..59])
```

`keystore_ecosystem_policy.h` (`validateSerial`, `ieeeCrc32`, `packDridV2Identity`, `validateDridV2Blob`) implements and host-tests this exact 64-byte contract (`10/11/12`-char serial validation + `17`-char MLB + `CRC32`).

---

## 5. Verification Evidence

- **`software_aes_fairplay_uid_erhai.patch`**:
  - `patch -d $SRC -p1 --dry-run` -> `checking file package/SoftwareAES/NativeAES.cpp` (exit 0)
  - `git -C $SRC apply --check` -> exit 0
  - `build-native-kext.py SoftwareAES ... --obj k27-native-obj` -> `SoftwareAES: 2 object(s)` (`NativeAES.o` imports `_SHA256_Init`, `_SHA256_Update`, `_SHA256_Final`, `IORegistryEntry::fromPath`)
- **`fairplay_uid_host.cpp`**:
  - `clang++ -std=c++17 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all fairplay_uid_host.cpp -lcrypto -o fairplay_uid_host`
  - `ASAN_OPTIONS=detect_leaks=0 ./fairplay_uid_host` -> `fairplay_uid_host PASS checks=169`
- **`keystore_standin_ecosystem.patch`**:
  - `patch -d $SRC -p1 --dry-run` -> `checking file package/ARMPlatformStandIn/KeyStoreStandIn.cpp` (exit 0)
  - `git -C $SRC apply --check` -> exit 0
  - `build-native-kext.py ARMPlatformStandIn ... --obj k27-native-obj` -> `ARMPlatformStandIn: 1 object(s)` (`92K KeyStoreStandIn.o`, max stack frame `0x440` = 1088 B < 2048 B)
  - `ks_erhai_host` (rebased `onepluspad-2pro-macos/drivers/common/platform/tests/keystore.cpp` excluding `31u`/`43u` implemented selectors) -> `EXIT=0` under ASan+UBSan
  - `ks_piano_host` (`ADR-002`, `RefKey sel=43`, `GetConfig sel=31`, `SIDP sel=84`, 19 ecosystem daemon probes incl. `MAXCOMLEN=16`, `bluetoothd` `kCapState`, `applekeystored`/`secd` `UKB2`) -> `ks_piano_host PASS checks=304` under ASan+UBSan
- **`keystore_ecosystem_host.cpp`**:
  - `clang++ -std=c++17 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all keystore_ecosystem_host.cpp -o keystore_ecosystem_host`
  - `ASAN_OPTIONS=detect_leaks=0 ./keystore_ecosystem_host` -> `keystore_ecosystem_host: PASS (1679 assertions across 6 suites)`
