# M3 ARM64 Non-SEP / `VirtualMac` vs Hardware-SEP Daemon Audit (`piano`, macOS 27.3 `26C5035r`)

> **Sole External Reference Policy**: All external SM8750/macOS cross-port architectural comparisons exclusively reference [`onepluspad-2pro-macos`](https://github.com/yzddmr6/onepluspad-2pro-macos) (`D:\piano-macos\reference\onepluspad-2pro-macos`, `erhai v0.7.1`, commit `70bcdae`) paired with local `piano` hardware contracts (`ADR-002`, `SoftwareAES`, `KeyStoreStandIn`, `SepManagerStandIn`, `k27_compat.c`).

---

## 1. Executive Summary & Refutation of Prior Pessimistic Conclusion

Earlier bring-up notes (including the prior "SEP-blocked" framing in [`FEASIBILITY-MATRIX.md`](../FEASIBILITY-MATRIX.md)) classified **iCloud Keychain / Octagon / CKKS**, **iMessage / FaceTime**, and **HomeKit sync** as blocked due to missing hardware SEP (`AppleSEPManager` / BAA). Forensic cross-audit of `v13.19` telemetry, `kc273-mac17j.bin`, `MacOSX26.1.sdk.tar.xz`, `$XNU`, `onepluspad-2pro-macos`, and live Debian `$SRC` proves that conclusion **conflated three distinct software-fixable failures with hardware SEP attestation**:

1. **Primary Cause of `-26275` (`errSecDecode`) in `v13.19` (`secd`, `akd`, `cloudd`) Was Missing `UKB2` Per-UID Keybags, Not Hardware SEP**:
   - In [`SecBase.h` line 392](MacOSX26.1.sdk), `-26275` is `errSecDecode` wrapping kernel IOReturn `0xe00002bc` (`-536870212` = `kAksError`).
   - In `v13.19` (`com5_vg_triage_appleid.txt:11-26`, `com5_vg_triage9_2fa.txt:70,79`, `com5_vg_triage17_akd_all.txt`), `secd[1003]` lacked `UKB2` `UserBagStore` (`handle -501` / `-2` / user `-3`) and hit `ks_crypt: e00002bc failed to 'oe' item (class 10, bag: -3)`. That broke *all* Data Protection Keychain writes (`akd` `PersistGrandslamTokens` `com.apple.gs.idms.hb`/`pet`, `last knownMID`, `cloudd` device ID), leaving `secd` stuck at `octagon-user-controllable-views Code=25 "User is not signed into iCloud."`.
   - Worker 1's `keystore_standin_ecosystem.patch` (verified already applied in Debian `$SRC/package/ARMPlatformStandIn/KeyStoreStandIn.cpp`, `2330` lines) landed `UKB2` `UserBagStore`, `AksOpenedEco` (17 ecosystem daemons), `homed`/`willowd` access, and `sel=84 op=0x1a` SIDP, alongside `software_aes_fairplay_uid_erhai.patch` (`0x899/0x89c/0x89d/0x8a4`).

2. **`DeviceIdentity` / BAA Failure Is Explicitly Non-Blocking for Apple ID / GSA / Octagon / CKKS**:
   - In `com5_vg_triage_appleid.txt:7,13,19` and `com5_vg_triage3_appleid_2fa.txt:92,99`, `akd[1257]` logged `<sepk:* kid=0000000000000000>: unable to generate key (AKSError=-536870212)` followed within **1 ms** by:
     `Anisette succeeded, but BAA failed. This is not expected. Not blocking for error`
   - Confirmed in `AuthKit.tbd`: `_AKURLBagKeyDeviceBAADisabled`, `_AKURLBagKeyVMBAADisabled`, `_AKVMTypeHeaderKey`, `_AKRequestSigningHeaderBAAErrorKey`. Just as on **ARM64 `VirtualMac2,1`** and **Non-T2 Intel Hackintoshes**, Apple ID GSA + Anisette (`adid`/`fairplayd` UID1) + `secd` Octagon/CKKS run in pure software without hardware BAA UCRT certificates.

3. **Only One Kernel Branch Gap Remained Beyond Workers 1–3 — SoftAKS P-256 (`sel=43` `kt=4`) & `com.apple.setoken`**:
   - Live `$SRC/package/ARMPlatformStandIn/KeyStoreStandIn.cpp` only implements symmetric AEAD RefKeys (`oc`, `oe`, `ow`, `od`, `ouw`, `ocwe`, `ocww`, `odel`, `oskc`, `orwk`, `ovk`). It omitted `kt = 4` (`ecP256`), compact `"pub"` inside `"rk"`, `"osgn"`, `"ock"`, and `com.apple.setoken` admission.
   - `non_sep_branch_m3.patch` closes that gap with freestanding NIST P-256 + RFC 6979 ECDSA + ECDH + least-privilege `kCapRefKey` (`AksOpenedSeToken`), while leaving `oa` (`attest`) strictly `kAksUnsupported` and introducing **zero** redundant spoofing for `kern.hv_vmm_present`, `SepManagerStandIn`, `/chosen/sep-booted`, or `IOCryptoAcceleratorFamily`.

---

## 2. Clean Tier Split: Hardware-SEP-Exclusive vs Pure-Software Achievable

### Tier A — Hardware-SEP-Exclusive (Truly Blocked on SM8750)
Requires fused Apple silicon secrets (`GID0`/`UID0`, hardware `UCRT`/`SCRT`/`DCIK` chains in Secure Enclave ROM/NVRAM) that cannot and must not be fabricated:
- **Apple Pay / Secure Element Wallet (`passd` / `nfcd` / Apple Card / Express Transit)**: requires hardware SE applet provisioning & chip-fused SE keys.
- **Hardware BAA Device Attestation (`DeviceIdentity` UCRT / `DCIK` / `DeviceCheck` / `App Attest`)**: `akd` / `DeviceIdentityIssueClientCertificateWithCompletion` / `oa` (`___der_key_op_attest`) cannot mint Apple-signed UCRT certificates without Apple's factory-provisioned SEP UCRT key (`oa` deliberately returns `kAksUnsupported` in `non_sep_branch_m3.patch`).
- **Hardware-Attested Advanced Data Protection (ADP) Recovery & Activation Lock (`findmydeviced` hardware escrow / `akd` FMM Activation Lock)**: hardware-bound escrow/recovery verification and activation-lock signing against Apple servers require real SEP/Apple-T2/Apple-Silicon attestation.
- **AirPlay 2 FairPlay Hardware DRM (`fp-setup` / HomeKit MFi hardware auth chip)**: Apple-provisioned FairPlay hardware certificate / MFi SAP authentication streams fail hardware attestation (`fairplayd` server-validated `0x8a1`/`GID`/`MFi` challenges).

### Tier B — Pure-Software Achievable (Non-SEP / `VirtualMac2,1` / Hackintosh + SoftAKS P-256 Path)
Operates fully without hardware SEP once **Workers 1–3 + M3 SoftAKS P-256 + per-unit `DRID v2`** are in place:
- **Apple ID / GSA / 2FA (`akd`, `adid`, `fairplayd`)**: UID1 FairPlay selectors `0x899/0x89c/0x89d/0x8a4` derived from `/chosen/unique-chip-id` (`SoftwareAES`), Anisette provisioning (`adid`), `UKB2` keychain storage (`secd`) for `com.apple.gs.idms.hb`/`pet` & `last knownMID`, APNs `com.apple.idmsauth` push (`apsd` `command: 700` already observed in `com5_vg_triage2_appleid.txt`), and graceful non-blocking BAA fallback (`Not blocking for error`).
- **Standard iCloud Drive & CloudKit (`cloudd`, `bird`, `accountsd`, `cdpd`)**: `AksOpenedEco` read-only AKS admission + `secd` `UKB2` Data Protection keychain (stores `cloudd` device ID & CloudKit/Manatee software keys).
- **iCloud Keychain, Octagon & CKKS (`secd`, `TrustedPeersHelper`)**: `TrustedPeers` (`TPPeerPermanentInfo._signingPubKey`, `_encryptionPubKey`) uses software ECDSA/ECDH keys sealed in the Data Protection keychain (`secd` `wrapKey`/`unwrapKey` + symmetric `sel=43` backed by `UKB2`), **not** hardware UCRT (`OTSecureElementPeerIdentity` is optional unless SEP is attested). Fixed once `secd` has `UKB2` + Apple ID session tokens + per-unit serial/UUID.
- **HomeKit (`homed`, `willowd`, `Home.app`)**: `homed`/`willowd` already keep `sel=43` RefKey + keybag access in `KeyStoreStandIn.cpp`, plus Worker 2 fixes (`FrameworkCaches/CloudKit` pre-created `0755 piano:staff`, `necp.c`, `CONFIG_VOLFS`), plus `UKB2` unblocking `cloudd`/`Manatee` sync.
- **iMessage & FaceTime (`identityservicesd`, `imagent`, `apsd`)**: Non-T2 Hackintoshes prove `identityservicesd`/`apsd` authenticate with Apple IDS/APNs using valid per-unit **`DRID v2`** (`Serial` 10/11/12-char, `MLB` 17-char, 6-byte `ROM` in NVRAM `4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14`, built-in `en0` matching `mac-address-wifi0`, `udid-version = 2`, `sub-product-type = "Mac17,11"`), `UKB2` keychain cert storage (`APS` client cert), and FairPlay UID1 (`Validation Data` diagnostics). Note: remaining Apple Validation Data / IDS server-side account reputation gates are **server-policy checks** (diagnosable via `com.apple.ids` logs once per-unit identity lands), **not** hardware SEP locks.
- **Continuity & Local `<sepk:*>` Token Operations (`sharingd`, `rapportd`, `com.apple.setoken`, `ctkd`)**: Worker 3 BLE/AWDL fixes enable Handoff, Universal Clipboard, Universal Control, AirDrop, Continuity Camera, and unencrypted/LAN AirPlay; `non_sep_branch_m3.patch` adds local `<sepk:*>` P-256 (`oc`/`pub`/`osgn`/`ock`) via `com.apple.setoken` (`sel=43` `kt=4`).

---

## 3. Forensic Verification of Kernel / Kext / SDK Branches (`kc273-mac17j.bin` & `$SRC`)

| Component | Binary / Source Symbol Verified | Behavior on `piano` `v13.20` | Extra Patch Needed? |
|---|---|---|---|
| `Sandbox.kext` (`com.apple.security.sandbox`) | `_hook_policy_init` (`0xfffffe000b5923b0`), GOT slot `0xfffffe0008a7d540` -> `_k27_sandbox_sysctlbyname` (`$XNU/bsd/kern/k27_compat.c:251`) | Queries `"kern.hv_vmm_present"`; GOT rebind ALREADY returns `1` (`virtual-device` `[x9, #643]`) in every build `v13.8`..`v13.20-erhai` (`kc-k27-native-v13.20-erhai.log:2`) | **No** (already active) |
| `IOCryptoAcceleratorFamily` | `__ZN16IOAESAccelerator5startEP9IOService` (`0xfffffe000a9d4b2c`) | Queries `"kern.hv_vmm_present"`; ADT `configs/k273-adt.toml:86` `"vmm-present" = 0` keeps native AES path (`[x19, #274]` != `0x101`) so `SoftwareAES` UID1 works | **No** (`vmm-present=0` must stay `0`) |
| `AppleMobileFileIntegrity` | `__Z25configurationSettingsInitv` (`0xfffffe00098383c8`) | Queries `"kern.hv_vmm_present"` (`0`); keeps native non-VMM AMFI path | **No** |
| `AppleCredentialManager` | `ACMKernelUtils::isFastSimTarget()` (`0xfffffe0009050b10`), `isSEPAvailable()` (`0xfffffe0009050bf4`), `getSEPEndpoint()` (`0xfffffe000904ed0c`) | Boot-arg `acm_fastsim=1` forces `useSEPDevice() == false`; `SepManagerStandIn.cpp` `AppleSEPDeviceService::getEndpoint()` returns `nullptr` cleanly without `/chosen/sep-booted` | **No** (no redundant SEP spoofing) |
| `AppleSEPKeyStore` (`kc273` reference) | `_aks_ref_key_get_public_key` (`0xfffffe0009a751d4..0x9a75388`), `_aks_ref_key_sign` (`0xfffffe0009aa4920`), `_aks_ref_key_compute_key` (`0xfffffe0009aa4dd4`), `___der_key_*` | Confirmed `ecP256` is `kt = 4`; `"pub"` inside `"rk"` SET is a **32-byte compact point** (`X` with even `Y`) expanded via `_ccec_compact_import_pub` -> `_ccec_export_pub` (`65B`); `"ock"` takes `"pub"`; `"osgn"` takes `"d"` digest | **Yes — `non_sep_branch_m3.patch`** on `KeyStoreStandIn.cpp` |
| `CryptoTokenKit` / `DeviceIdentity` / `AuthKit` (SDK `.tbd`) | `AppleKeyStore.tbd` (`AKSRefKeyType.ecP256`), `DeviceIdentity.tbd` (`_DeviceIdentityIsSupported`, `_DeviceIdentityUCRTAttestationSupported`), `AuthKit.tbd` (`_AKURLBagKeyVMBAADisabled`, `_AKRequestSigningHeaderBAAErrorKey`), `TrustedPeers.tbd` | Confirms `ecP256` RefKey type, explicit VM BAA disable/fallback path in `AuthKit`, and software `TPPeerPermanentInfo` vs optional `TPPBSecureElementIdentity` | Covered by `non_sep_branch_m3.patch` + `ADR-002` |

---

## 4. 4-Profile Daemon Branch Comparison Matrix

| Daemon / Subsystem | Profile 1: Real Apple Silicon SEP | Profile 2: ARM64 `VirtualMac2,1` (`Virtualization.framework`) | Profile 3: Non-T2 Intel Hackintosh (No SEP) | Profile 4: `piano` SM8750 (`v13.20` + SoftAKS P-256 + `DRID v2`) |
|---|---|---|---|---|
| **Platform / Sysctl / SEP State** | `hv_vmm_present=0`; real `AppleSEPManager` + `/chosen/sep-booted` + hardware `AppleSEPKeyStore`; fused UID/GID/UCRT | `hv_vmm_present=1` globally (Sandbox `virtual-device=1`, `IOAESAccelerator` special keys disabled); no physical SEP (`acm_fastsim`/VM BAA disabled) | `hv_vmm_present=0`; no `AppleSEPManager` / no `AppleSEPKeyStore` SEP hardware; software `AppleKeyStore`/keybag; valid OpenCore SMBIOS Serial/MLB/ROM + built-in `en0` | `hv_vmm_present=0` globally (`IOAESAccelerator`/`AMFI` native) + `_k27_sandbox_sysctlbyname`=`1` to Sandbox; `SepManagerStandIn`=`nullptr`, `acm_fastsim=1`; `UKB2` + UID1 FairPlay + `DRID v2` + `SoftAKS P-256` |
| **`secd` & `TrustedPeersHelper` (`Octagon` / `CKKS`)** | Hardware-backed user keybag + `<sepk:*>` P-256 + `OTSecureElementPeerIdentity` + ADP hardware escrow (`Tier A`) | Software Data Protection keychain + `Octagon`/`CKKS` software P-256/P-384 keys; `OTSecureElementPeerIdentity` & ADP unavailable (`AKURLBagKeyVMBAADisabled`) | Full iCloud Keychain / `Octagon` / `CKKS` via software `SecKeyCreateRandomKey` in Data Protection keychain (`secd`); `<sepk:*>` fails | `UKB2` (`UserBagStore`, `-uid`/`-2`) unblocks `secd` class 10 `ks_crypt` (`-26275` gone); `Octagon`/`CKKS` run on software keychain + `otctl`; `SoftAKS P-256` also supports `<sepk:*>` locally (`oa` still unsupported) |
| **`akd` / `adid` / `fairplayd` (Apple ID + GSA + Anisette)** | Hardware `FairPlayIOKit` UID1 + `DeviceIdentity` BAA (`ucrt`) succeeds | `adid`/Anisette works; `akd` sets `_AKVMTypeHeaderKey` (`VM`) / skips or ignores BAA failure (`Not blocking`); GSA SRP + 2FA work | Software/machined `adid`/Anisette works (`FairPlay` UID1 on Intel/APFS); `DeviceIdentity` BAA fails non-fatally; GSA + 2FA + iCloud sign-in succeed | `SoftwareAES` UID1 (`0x899/0x89c/0x89d/0x8a4`) runs `adid`/Anisette; `akd` (`AksOpenedEco`) skips failed BAA (`Not blocking for error`) and persists Grandslam tokens (`hb`/`pet`/`MID`) into `UKB2`-backed `secd` |
| **`identityservicesd` / `imagent` / `apsd` (IDS + APNs)** | Full hardware FairPlay/APNs client cert (`Mac17,11` `sub-product-type`) + Validation Data + iMessage/FT | APNs push + `Mac17,11` or `VirtualMac2,1` cert; IDS registration depends on valid host/VM Apple-issued identifiers & Validation Data | iMessage/FT succeed when unique valid Serial, 17B `MLB`, 6B `ROM`, and built-in `en0` are present + `NVRAM 4D1EDE05-...` + valid APNs cert | `AksOpenedEco` unblocks `apsd`/`identityservicesd`/`imagent`; `sub-product-type="Mac17,11"` already in `k273-adt.toml:101`; **`DRID v2`** replaces `DVMPIANO001`/`025049414e01` with per-unit Serial/MLB/ROM/built-in `en0` + `udid-version=2`; APNs prefs sandbox warnings & Contacts lookup remain non-fatal / inspectable via `v13.20` probe |
| **`homed` / `willowd` (`HomeKit` / `Home.app`)** | Full hardware HAP pairing + CloudKit Manatee + SEP-backed keys | Sandbox `virtual-device=1`; `HMDMainDriver` + CloudKit `homed` sync work when iCloud signed in | `homed` / `Home.app` UI & CloudKit Home sync work using software `secd` Manatee keys | `KeyStoreStandIn` preserves `homed`/`willowd` `kCapKeys`; Worker 2 resolves `Sandbox deny(1)` on `willowd/FrameworkCaches/CloudKit`, `CONFIG_VOLFS`, and `necp.c`; `UKB2` unblocks `cloudd`/`Manatee`; `process-info-listpids` SBPL denial stays logged/non-fatal unless container/process check impacts pairing |
| **`CryptoTokenKit` (`com.apple.setoken` `<sepk:*>` P-256)** | Native `com.apple.setoken` -> `AppleSEPKeyStore` `sel=43` (`kt=4`, `osgn`, `ock`, `oa`) | Absent/disabled (`kSecAttrTokenIDSecureEnclave` unavailable -> `-26275` / unsupported) | Absent (`kSecAttrTokenIDSecureEnclave` unavailable; software keychain used instead) | **`non_sep_branch_m3.patch`** admits `com.apple.setoken`/`com.apple.setok` with scoped `kCapState \| kCapRefKey` (`AksOpenedSeToken`) and implements `sel=43 kt=4` compact 32B `pub`, RFC 6979 `osgn`, ECDH `ock` (`oa` -> `kAksUnsupported`) |

---

## 5. `v13.19` Telemetry Failure Signatures -> Fixes -> `v13.20` Probe Expectations

| Observed `v13.19` Failure Signature (Exact File:Line) | Exact Root Cause | Layer / Fix Owner | Expected Outcome on `v13.20` (`tablet_nonsep_octagon_probe.pl`) |
|---|---|---|---|
| `secd[1003]: ks_crypt: e00002bc failed to 'oe' item (class 10, bag: -3)` (`com5_vg_triage_appleid.txt:11-26`); `akd` `PersistGrandslamTokens` `-26275` (`triage17_akd_all.txt`); `cloudd` `Failed to save device ID ... -26275` (`triage9_2fa.txt:70,79`) | Pre-`UKB2` `KeyStoreStandIn` lacked `UserBagStore` (`-501`/`-2`/`-3` class keys) & refused `UID >= 500` `secd` | **Worker 1** (`keystore_standin_ecosystem.patch` — landed in `$SRC/KeyStoreStandIn.cpp`) | `AksOpenedUserSecd >= 1`; zero `-26275` / `e00002bc` in `secd`/`akd`/`cloudd`; `SecKeyCreateRandomKey` software P-256 + `SecItemCopyMatching` PASS |
| `akd[1257]: SecKeyCreateRandomKey_ios failed: -26275 ... <sepk:* kid=0000000000000000>: unable to generate key ... AKSError=-536870212` (`com5_vg_triage_appleid.txt:7,13`) | `DeviceIdentity` requested `<sepk:*>` EC P-256 RefKey (`kt=4`); `KeyStoreStandIn` lacked `com.apple.setoken` + `kt=4`/`pub`/`osgn`/`ock`, and BAA UCRT cannot run without SEP | **Worker 4** (`non_sep_branch_m3.patch` for local `<sepk:*>` P-256) + **Tier A BAA fallback** (`Not blocking for error`) | With `non_sep_branch_m3.patch`: `AksOpenedSeToken >= 1`, local `<sepk:*>` `kSecAttrTokenIDSecureEnclave` P-256 generate/sign PASS; `DeviceIdentity` BAA still stops cleanly at UCRT/`oa` (`kAksUnsupported`) without blocking GSA |
| `akd[1257]: Anisette succeeded, but BAA failed. This is not expected. Not blocking for error` (`com5_vg_triage_appleid.txt:19`); `last_unsup=0x89c` (`com5_vg_triage_appleid.txt:1`) | Missing `SoftwareAES` `0x89c` / `0x89d` selectors and Tier A BAA absence | **Worker 1** (`software_aes_fairplay_uid_erhai.patch`) | `machdep.piano_fairplay_diag` shows `aes_reg=1`, `0x899/0x89c/0x89d/0x8a4` counters advancing, `last_unsup` only for shared `0x8a1`/`GID`; `akd` GSA succeeds once signed in |
| `secd[1003]: octagon-user-controllable-views Code=25 "User is not signed into iCloud."` (`com5_vg_triage_appleid.txt:67-109`) | Apple ID tokens could not be saved while `secd` failed `-26275` | **Worker 1** (`UKB2`) + `DRID v2` (`platform-identity`) | `otctl status` reports valid clique/state (non-`error`, initialized after sign-in) without `-26275` keychain errors |
| `Sandbox: homed(1515) deny(1) file-write-create .../com.apple.willowd/.../FrameworkCaches/CloudKit` (`vg7_step5_health_diag.log:9`); `HMDMainDriver start` blocked (`vg7_live_fixes.log`); `Manatee ... ENOENT/EPERM` (`vg8_homed_wifi.log`) | CloudKit `willowd` cache dir ACL + `cloudd -26275` + `CONFIG_VOLFS` + `necp.c` (`_k27_sandbox_sysctlbyname` was ALREADY `1`) | **Worker 2** (`homekit-vfs-necp`) + **Worker 1** (`UKB2`) | `homed` runs without `FrameworkCaches/CloudKit` `EPERM` or `HMDMainDriver` hang; `Home.app` populates container (`process-info-listpids` SBPL log only) |
| `identityservicesd[1068]: new client path [en0] missing account_id` (`com5_vg_triage3_appleid_2fa.txt:79`); `apsd[141]: Couldn't write values for keys ... CFPrefsPlistSource (Domain: com.apple.apsd ...)` (`com5_vg_fairplay_bt.txt:15-24`); `imagent` `ContactsAccountsService` deny (`vg7_step5_health_diag.log:11`) | Shared `DVMPIANO001` / `025049414e01` placeholder, missing per-unit `MLB`/`ROM`/built-in `en0`, and un-signed-in Apple ID | **Worker 2** (`platform-identity` `DRID v2`) + **Worker 1** (`AksOpenedEco`) + **APNs `com.apple.apsd` prefs triage** | `IOPlatformSerialNumber` != `DVMPIANO001`, valid `4D1EDE05-...:{MLB,ROM}` in NVRAM, `udid-version=2`, `sub-product-type="Mac17,11"`; `apsd` delivers push (`command: 700`), IDS client path obtains account/cert |

---

## 6. Design & Verification of `non_sep_branch_m3.patch`

- **Target**: `package/ARMPlatformStandIn/KeyStoreStandIn.cpp` (on top of `$SRC` + Worker 1's `UKB2`/`ADR-002`/`AksOpenedEco` baseline).
- **Capabilities & Security**:
  - Adds `kCapRefKey = 1u << 3` and `isSeTokenProcess(who)` matching `"com.apple.setoken"` and XNU `MAXCOMLEN=16` truncated `"com.apple.setok"` (`who[15] == '\0' || strcmp(who + 15, "en") == 0`).
  - Admits `com.apple.setoken` with `kCapState | kCapRefKey` (`AksOpenedSeToken`), strictly barring `wrapKey`/`unwrapKey` (`sel=10/11` -> `kIOReturnNotPermitted`) and `UserBagStore` (`kCapBags` -> `kIOReturnNotPermitted`), while permitting `sel=43` and state selectors (`sel=7/14/17/23/31/35/40/84`).
- **SoftAKS NIST P-256 (`kt = 4`) RefKey Protocol**:
  - `oc` (`kt=4`): generates random scalar `d in [1, n-1]` with **even-`Y`** canonicalization (`d = n - d` if `Q.y` odd), seals `d` under `deviceKey` AEAD (`"WK" || bc || kt || kid`), and embeds the 32-byte compact `pub` (`Q.x`) in `"rk"` so Apple's userspace `_aks_ref_key_get_public_key` expands it into `0x04 || X || Y` via `_ccec_compact_import_pub`.
  - `osgn`: unseals `d`, verifies `kt == 4` and `(d * G).x == pub`, computes RFC 6979 deterministic ECDSA P-256 signature `(r, s)` with low-`S` normalization, and returns ASN.1 DER `SEQUENCE { INTEGER r, INTEGER s }`.
  - `ock`: parses 65-byte uncompressed (`0x04`), 33-byte compressed (`0x02`/`0x03`), or 32-byte compact peer point from `"pub"` (fallback `"d"`), verifies on-curve `y^2 == x^3 - 3x + b (mod p)`, computes `d * Q_peer`, and returns 32-byte `S.x`.
  - `oskc` / `orwk` / `ovk`: preserve and verify `"pub"` integrity. `oa` returns `kAksUnsupported`.
- **Verified Gates**:
  - `patch -d "$SRC" --dry-run -p1`: clean pass (`KeyStoreStandIn.cpp`).
  - `build-native-kext.py` (`arm64e-apple-ios`, `-Wall -Wextra -Werror`): 0 errors, 0 warnings.
  - `llvm-objdump -d` kernel stack gate: max frame **`816` B (`0x330` B)** in `feMul` (`<= 2048 B` limit).
  - Worker 1 `keystore_test.cpp` (ASan+UBSan): PASS.
  - `test_p256_m3_openssl.cpp` (ASan+UBSan + OpenSSL 3.6.5 `EVP_PKEY_verify` / `EVP_PKEY_derive`): 8/8 full randomized trials PASS.

---

## 7. Live `v13.20-erhai-r4-120hz` Desktop Telemetry RCA & `r5` `KeyStoreStandIn.cpp` Spec

Full desktop telemetry captured in `D:\piano-macos\local\telemetry\v13.20-erhai-r4\` confirms:

### 7.1 What Passed on Live `r4` Desktop (`WindowServer`/`Finder`/`Dock`/`homed`/`ctkd`/`secd`/`cloudd`)
- **Software P-256 & Keychain Persistence** (`r4_nonsep_octagon_v2.log:344-345`): `sw_ephem` (`create/copyPub/sign(bytes=71)/verify: PASS`) and `sw_perm_keychain` (`create/copyPub/sign(bytes=71)/verify/secItemCopyMatching: PASS`) both succeeded in interactive UID 501 session, backed by `AksOpenedUserSecd=1` (`com4_postboot.log:3398`).
- **SoftwareAES UID1, `DRID v2` & `'NVV3'` NVRAM** (`r4_iservices_v2.log:5-48`): `NativeAESSoftwareKeysOnly=Yes`, `machdep.piano_fairplay_diag` (`fp_0x899=1 fp_0x89c=2 fp_0x89d=0 fp_total=3 nonce_0x8a4=10`), `AppleKeyStore KeyOperationsAvailable=Yes`, `AksOpenedEco=21`, `machdep.piano_aks_auth=1`, `/product/udid-version=2`, `IOPlatformSerialNumber=<YOUR_SERIAL>`, `MLB=<YOUR_MLB>`, `ROM=<YOUR_WIFI_MAC_BYTES>` all passed (`Summary: failures=0 warnings=1`).

### 7.2 Root Cause of `AKSError=-536870201` (`0xe00002c7` = `kAksUnsupported`) & `AksOpenedSeToken=0`
1. **macOS 27.3 routes `<sepk:*>` `SecKeyCreateRandomKey` through `ctkd`, NOT a standalone `"com.apple.setoken"` client**:
   - In `r4`, zero processes named `com.apple.setoken` opened `AppleKeyStore`. Instead, `com4_postboot.log:2999,3001,4120` captured three **`ctkd`** opens carrying `com.apple.keystore.access-keychain-keys` (`keys=1`):
     - `pid=956 who=ctkd admin=1 keys=1` (root/system `ctkd`),
     - `pid=959 who=ctkd admin=0 keys=1` (`_ctkd` UID 279),
     - `pid=1088 who=ctkd admin=0 keys=1` (user UID 501 `ctkd`).
2. **`isEcosystemServiceProcess("ctkd")` trapped `ctkd` in read-only state**:
   - Because `KeyStoreStandIn.cpp` listed `ctkd` inside `isEcosystemServiceProcess()` and checked `isEcosystemServiceProcess(who)` **before** `isSeTokenProcess(who)` and `isAdmin`, every `ctkd` open matched `caps = kCapState`, `readOnlyState = true` (`AksOpenedEco`), leaving **`AksOpenedSeToken = 0`**.
3. **Why `0xe00002c7` (`-536870201` = `kAksUnsupported`) fired**:
   - Under `readOnlyState = true`, `AppleKeyStoreUserClient` refuses `kSelRefKeyOp` (`sel=43`) with **`kAksUnsupported`** (`0xe00002c7`), causing `CryptoTokenKit Code=-3 "<sepk:* kid=0000000000000000>: unable to generate key" (AKSError=-536870201)` in `identityservicesd[1051]` (`r4_iservices_v2.log:53,60`) and NULL `SecKeyRef` in JXA `sepk_softaks` (`r4_nonsep_octagon_v2.log:346`).

### 7.3 Exact 4-Point `r5` `KeyStoreStandIn.cpp` Fix Blueprint (Generate Exact Patch on Debian When Online)
*(Note: Do not edit `non_sep_branch_m3.patch` blind without live Debian `$SRC/package/ARMPlatformStandIn/KeyStoreStandIn.cpp`; generate & `--dry-run` verify on Debian `$SRC` in `r5`.)*
1. **Promote `ctkd` & `setoken` to SoftAKS Token Classifiers**:
   - Update `isSeTokenProcess(who)` to match `strcmp(who, "ctkd") == 0 || strcmp(who, "setoken") == 0 || (strncmp(who, "com.apple.setok", 15) == 0 && (who[15] == '\0' || strcmp(who + 15, "en") == 0))`.
   - Remove `strcmp(who, "ctkd") == 0` from `isEcosystemServiceProcess(who)`.
2. **Admit `isSeTokenProcess(who)` BEFORE `isEcosystemServiceProcess` and `isAdmin`**:
   - For `"ctkd"`, require `canAccessKeys` (`keys=1`); assign `caps = kCapState | kCapRefKey`, `readOnlyState = false`, `allowUidState = false`, `seTokenClient = true` (incrementing **`AksOpenedSeToken`** and logging `AppleKeyStore[setoken]: opened SoftAKS RefKey pid=%d who=%s keys=%d`). Unentitled admin `ctkd` (`admin=1 keys=0`) is refused `kIOReturnNotReady`; unentitled non-admin `ctkd` falls back to `fUiReadOnly` RO state without `kCapRefKey`.
   - For `"com.apple.setoken"`/`"com.apple.setok"`/`"setoken"`, keep `canAccessKeys || fUiReadOnly` -> `kCapState | kCapRefKey`.
3. **Preserve Non-Crypto Bag State Reads for Root/`_ctkd` (`fUid < 500`)**:
   - In `resolveUser()`, `bagUuid()`, and `kSelGetSystem`, compute `const bool stateQueryAllUids = (fReadOnlyState && role == 0) || (role == 0 && hasCap(kCapRefKey));` so `ctkd` running as root (`uid=0`) or `_ctkd` (`uid=279`) can query session `-2`, UID `-501`, and system bag UUID/state without gating `forCrypto=true` (`resolveCryptoKey` and `kSelWrapKey`/`kSelUnwrapKey`/`UserBagStore` remain untouched).
4. **Support Both `kt = 4` (`ecP256`) and `kt = 5` (`pkaP256`) + Bounded Diagnostics**:
   - Define `constexpr int64_t kRefKeyTypePkaP256 = 5;` and treat `isEcP256KeyType(kt)` (`kt == 4 || kt == 5`) uniformly in `oc`, `osgn`, `ock`, `parseAndUnsealRefKeyBlob`, plus bounded `IOLog` on `sel=43` failures for `hasCap(kCapRefKey)` callers.

### 7.4 Additional `r4` Observations (`homed` `listpids`, `Code=513`, `secd[1542]` `4099`, `en1`)
- **`Sandbox: homed(1180) deny(1) process-info-listpids` & `CloudKit` (`r4_homed_sandbox.log`)**: In `r3`/`r4`, `xnu_macf_homed_sandbox_m3.patch` filtered *after* calling `mpo_proc_check_proc_info` / `mpo_vnode_check_*`, so `Sandbox.kext` still emitted its 15s internal denial report before the kernel flipped `EPERM -> 0`. Upgrading `xnu_macf_homed_sandbox_m3.patch` to a **pre-filter** (`continue` before `Sandbox`'s hook) plus widening `mac_vnode_check_open` from `O_CREAT` to `(O_CREAT | FWRITE)` prevents both Sandbox telemetry spam and existing-file write `EPERM`.
- **Genuine `cloudkit_code_513=1` Masked in `r4_homeapp_diag.log`**: `tablet_homeapp_diag_and_fix.pl` set `cloudkit_code_513=1` solely from `log show` matching `/account info cache.*Code=513/i` (`L331`), not from `dmesg` `dbv=513`; 35 `nesessionmanager` Clash lines pushed it off the 40-line tail. `tablet_homeapp_diag_and_fix.pl` now isolates CloudKit faults from `nesessionmanager` and drops `Piano.*error` `dmesg` noise.
- **`secd[1542]` `CKError 4099` vs GUI `secd[1005]` + `cloudd[1071]` `Code=2011`**: Console user `user/501/com.apple.secd` is pid `1005` (`r4_nonsep_octagon_v2.log:206`), whereas pid `1542` is a separate `secd` instance lacking UID-501 `com.apple.cloudd` Mach bootstrap access. Meanwhile `cloudd[1071]` (`Code=2011`) and `akd` SRP (`Code=2`) reflect stale pre-`DRID v2` Apple ID auth tokens on Data while `preferences.plist` still holds an older `en0` service mapping (`en1` holds active Wi-Fi `02:00:00:00:00:01`).

---

## 8. Live `v13.20-erhai-r5-120hz` Telemetry & `r6` Spec (`AksOpenedSeToken=3`, `op=oc`/`osgn` Live PASS, `op=oskc2` Boundary & Hex-Dump Spec)

Live `v13.20-erhai-r5-120hz` desktop telemetry (`D:\piano-macos\local\telemetry\v13.20-erhai-r5\`) confirmed every `r5` kernel & MACF change under interactive macOS 27.3 (`26C5035r`):

### 8.1 Verified Live `r5` Breakthroughs
1. **`ctkd` SoftAKS SeToken + Live `op=oc` & `op=osgn` Execution (`com4_boot.log`, `r5_iservices_v2.log`)**:
   - `AppleKeyStore`: `KeyOperationsAvailable=Yes`, **`AksOpenedSeToken = 3`** (`ctkd` pids `1030`, `1038`, `1185`), `AksOpenedUserSecd = 1`, `AksOpenedEco = 20`, `AksOpenedAuth = 2`, `AksOpenedSys = 7`, `AksOpenedUi = 160` (`r5_iservices_v2.log:13-20`, `com4_boot.log:2928,2932,3464`).
   - `com4_boot.log:3465-4213` captured **`20+` live `op=oc`** (`bh=-3 in=132/91 out=245/163 rc=0x0`) key generations and **`9` live `op=osgn`** (`bh=-3 in=340 out=72/73 rc=0x0`) P-256 ECDSA signatures through `KeyStoreStandIn` returning `0x0`.
2. **Home.app & CloudKit Pre-Filter MACF Clean Sweep (`r5_homeapp_diag.log`, `r5_homed_sandbox.log`)**:
   - `sandbox_willowd_deny = 0`, **`sandbox_listpids_deny = 0`**, **`cloudkit_code_513 = 0`**, `opendir_invalid = 0`, `cloudd_26275 = 0`, `volfs_enoent = 0`, `kernel_nullfs_ok = 1`, `security.mac.piano_ck_sandbox_allow = 1`; `r5_homed_sandbox.log` (`log show --last 3m` for `homed deny` / `513` / `WebKit.GPU deny`) returned **0 hits**.

### 8.2 GitHub-Verified Root Cause of `op=oskc2` (`bh=-1 in=34 out=0 rc=0xe00002c7`)
- `com4_boot.log:3953-3956` (`pid=1185`) and `7383-7384` (`pid=1038`) each logged **two consecutive calls**: `AppleKeyStore[setoken-err]: op=oskc2 bh=-1 in=34 out=0 rc=0xe00002c7`.
- **Verified Wire & Caller Facts (Clean-Room GitHub Audit)**:
  1. **Exact 34 B DER Frame (`alberrboyyy/J314-sep` `docs/applekeystored_identity.md` §10.2 & `docs/sks_protocol.md` §2.3, *Spec-Only*)**: `_aks_system_key_collection` encodes `SET (0x31) { ("o", "oskc2") [12 B], ("skt", INTEGER) [10 B], ("skg", INTEGER) [10 B] }` (**34 B exact**, `bh = -1`, zero `rk`, zero `acmh`).
  2. **Official Signature (`apple-oss-distributions/Security` `mockaks.m`, `theos/sdks` `AppleKeyStore.tbd`, `apple/security-pcc` `AKS-Bridging.m`)**: `aks_system_key_collection(aks_system_key_type_t type, aks_system_key_generation_t generation, const uint8_t *der_params, size_t der_params_len, uint8_t **out_der, size_t *out_der_len)`.
  3. **Exact Caller & Pair-Call Probe Mechanism (`CryptoTokenKit` `+[TKLocalSEPSystemKey hasSystemKey:ACMHandle:]`, *Spec-Only*)**:
     - `skt` enum table: `1=sik`, `2=uik`, `3=gid`, `6=oik`, `7=haven`, `9=dak`, `10=sdak`, `14=dcik`; `skg`: `1=fixed`, `2=committed`, `3=proposed`.
     - For `skt` matching bitmask `0x4684` (`{2=UIK, 7=Haven, 9=DAK, 10=SDAK, 14=DCIK}`), `hasSystemKey:` probes `aks_system_key_collection` (`oskc2`) with `skg=2` (committed), and if `skt != 14` and non-zero return, retries once with `skg=3` (proposed) — explaining **100%** why `pid=1185` and `pid=1038` each emitted **exactly 2 back-to-back `op=oskc2 bh=-1 in=34`** calls and immediately stopped (caching `-1` in `hasSystemKey_ACMHandle__supported[skt]`).
     - `hasSystemKey:` immediately `free()`s the output buffer and never uses `oskc2` payload directly; returning `kAksUnsupported` (`0xe00002c7`) causes `TKLocalSEPSystemKey` to return `CryptoTokenKit code=-1 ("Requested system key not supported by the platform")` cleanly onto the non-SEP software path. **NEVER fake `oskc2 -> 0`** (doing so causes `TKLocalSEPSystemKey` to cache `+1` and fail harder downstream in `attestKey` / `oska`).
  4. **`TKLocalSEPRefKey` `sel=43` Surface & Non-Blocking Verdict**: User/token RefKey ops are `oc` (create), `osgn` (sign), `ock` (compute_key/ECDH), `odel` (delete) — already working in `r5` (`com4_boot.log:3465-4213` 20+ `op=oc` + 9 `op=osgn` `rc=0x0`) — plus `oect` (`recryptData`, M3b `soft_aks_crypto.h`), `okd` (`decapsulateKey`, ML-KEM future), and `oa` (`attestKey`, strictly `kAksUnsupported`). In `r5`, `op=oskc2` returning `0xe00002c7` at `3953-3956` did **NOT** block subsequent `op=oc`/`op=osgn` calls (`3959-4213`, all `rc=0x0`).

### 8.3 `r6` `KeyStoreStandIn.cpp` Two-Track Spec
1. **Track A (`r6` Minimal — Recommended)**:
   - Keep `oa`, `oska`, **`oskc2`**, `etk` returning `kAksUnsupported` (`0xe00002c7` — verified intended behavior; do NOT fake `oskc2 -> 0`), and optionally add a rate-limited input DER hex dump inside `AppleKeyStore[setoken-err]` (first `8` errors, capped `<= 64 B`) solely to observe the exact `skt` integer (`2=UIK` vs `9=DAK`) on macOS `27.3`.
2. **Track B (Optional M3b Full Upgrade — `soft_aks_crypto.h` Freestanding Ready)**:
   - Only needed if live apps require AES-256-GCM RefKey `kv=2` (retaining `kv=1` backwards decode compat), ECIES (`oece`/`oecd`/`oect`), or non-attestation System Key ops (`oskgp`/`osks`/`osko` with `bh=-1` allowed via `derive_system_p256_key`), plus `p256DecompressX` (32B/33B/65B peer points), 1..64B digest normalization around `p256_ecdsa_sign_der`, and `NOINLINE` per-op helpers (`llvm-objdump -d < 2048 B`). Maintain strict `kAksUnsupported` on `oa`/`oska`/`oskc2`/`etk`.

### 8.4 `tablet_nonsep_octagon_probe.pl` v3 -> v4 Fix (`JXA NULL Ref()`)
- In `r5_nonsep_octagon_v3.log:348-350`, all three JXA `SecKeyCreateRandomKey` probes printed `"create":"FAIL: [object Ref]"` even though `r4` v2 succeeded on `sw_ephem`/`sw_perm_keychain` and `r5` `AksOpenedSeToken=3` succeeded in kernel.
- **Root cause** (`tablet_nonsep_octagon_probe.pl:188`): in JXA, an unwritten `var errRef = Ref()` remains a non-null `[object Ref]` C pointer wrapper (`typeof errRef[0].isNil !== "function"`), so `isNilOrUndef(errRef[0])` returned `false`, causing `isNullSecRef(privKey, errRef)` to misclassify successful returns as failures.
- **v4 Fix**: Introduce `refToObj(x)` (`ObjC.castRefToObject(x)` before `.isNil()`), make `isNullSecRef(r)` check only `r`, fix `errDesc(errRef)`, add non-fatal ECDH (`SecKeyCopyKeyExchangeResult`), query `gui/501/com.apple.{identityservicesd,homed}` with `user/501` fallback, exclude `ctkd` `LAContext` log spam, and dump bounded `dmesg` `AppleKeyStore[` lines.
