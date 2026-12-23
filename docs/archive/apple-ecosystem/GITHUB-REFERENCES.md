# GitHub Open-Source References & License Audit — Apple Ecosystem & Continuity on `piano`

> **Target platform**: Xiaomi Pad 8 Pro (`piano`, SM8750, WCN7860/7861 Wi-Fi+BT, macOS 27.3 `26C5035r`, `Mac17,11` / `K114cAP` ADT identity, `arm64e`, EL1 XNU `k27`).  
> **Host repository license**: `BSD-2-Clause-Patent` ([`LICENSE`](../../LICENSE)).  
> **External Reference Governance**: Per locked project policy, **`https://github.com/yzddmr6/onepluspad-2pro-macos` (`erhai v0.7.1`, commit `70bcdae`, local read-only checkout at `reference/onepluspad-2pro-macos`)** is the **SOLE** external SM8750 / macOS upstream engineering reference. External commits from any third-party Xiaomi Pad 8 Pro forks are strictly excluded.  
> **Copyleft Clean-Room Rule**: Clean-room specification borrowing ONLY from copyleft (`GPL-*`, `AGPL-*`, `LGPL-*`, `SSPL-*`) or unlicensed repositories; zero GPL/copyleft source code, headers, or proprietary binaries may enter `piano-macos`.

---

## 1. License Compatibility Matrix (Quick Gate)

| Category | SPDX / License | Policy for `piano-macos` (`BSD-2-Clause-Patent`) |
|---|---|---|
| **Compatible (Direct / Attribution)** | `BSD-2-Clause-Patent`, `BSD-3-Clause`, `BSD-4-Clause`, `MIT`, `Apache-2.0` | May study architecture and port compatible patterns/drivers with attribution (`onepluspad-2pro-macos`, `UniXNU`, `UniXNU-sheng`, `tethercam` non-OBS dirs), adapted strictly to `piano` board hardware (`PianoWcnRails`, `WifiHw`, `PianoTouch.o`). |
| **Incompatible (Spec-Only / Clean-Room)** | `GPL-2.0`, `GPL-2.0-or-later`, `GPL-3.0`, `LGPL-2.0`, `AGPL-3.0`, `SSPL-1.0`, `MPL-2.0`, Unspecified/Custom | **NEVER copy code.** Inspect solely for wire formats, protocol state machines, daemon names, and empirical failure modes; re-implement cleanly from scratch. |

---

## 2. Sole External SM8750/macOS Engineering Reference

### `yzddmr6/onepluspad-2pro-macos` (`erhai v0.7.1`, commit `70bcdae`)
- **URL**: `https://github.com/yzddmr6/onepluspad-2pro-macos` (`reference/onepluspad-2pro-macos`)
- **Board / Hardware Relevance**: OnePlus Pad 2 Pro (`erhai`), identical **Snapdragon 8 Elite (SM8750) + Qualcomm WCN785x/WCN786x Wi-Fi/BT**, running macOS 27.3 on `UniXNU` `k27`.
- **Key Verified Solutions Integrated/Rebased into `M1–M2` (`piano`)**:
  1. **`drivers/common/crypto/fairplay-uid-selectors.patch`**: Derives FairPlay UID1 AES selectors **`0x899, 0x89c, 0x89d, 0x8a4`** via domain-separated SHA-256 over `/chosen/unique-chip-id`, eliminating `FairPlayCryptoUtilities.cpp:233` `status == -22` assertions (`0x8a1`/`0xbb8`/`0xc1c`/`0xc1e` remain cleanly unsupported). Rebased in `software_aes_fairplay_uid_erhai.patch`.
  2. **`drivers/common/platform/KeyStoreStandIn.cpp`**: Implements per-UID authenticated **`UKB2`** (`24-byte` MAC-verified blob `UserBagStore`, `sel 2/3/4/5/6/12/13`, handles `-uid`, `-2`, `1`), `applekeystored` (`domain.select` + `config.set.user_uuid` -> `kCapBags`), and **`com.apple.BluetoothServices`** (`kCapState`), unblocking `cloudd -26275` / `secd` / `bluetoothd` user-bag lookups. Combined with `piano` `ADR-002`, `RefKey`, `GetConfig`, `SIDP`, and `AksOpenedEco` in `keystore_standin_ecosystem.patch`.
  3. **`drivers/common/platform/DiagnosticDataReadOnly.cpp` & `tests/collection/test_syscfg.py`**: Publishes `AppleDiagnosticDataSysCfg` from `/chosen/syscfg-v2-data` (`24x0xff`). Audited against `piano` `DiagnosticDataStandIn.cpp` (`0` functional gap confirmed).
  4. **`drivers/soc/bluetooth/{ErhaiBtHciShim.h,Sm8750Bluetooth.cpp}`**: POSIX UART `transport-encoding = 3` HCI shim enabling **stock `bluetoothd`**, BCM4355 `0x85` VSC emulation (`0xfc79/0xfc5a/0xfc01/0xfc1c/0xfc1e/0xfc7e`), **`0x2003` feature learning + `0x2001` BT 5.4 PAwR bit 40 (`params[5] &= ~0x01`) filter** (fixes WCN7860 silent LE ACL RX drops), LE ACL `PB=0b10 -> 0b00`, `0x3e/0x04 -> 0x07/0x0c` injection, and SCO/corrupt ACL recovery. Rebased in `bt_erhai_hci_shim_pawr.patch`.
  5. **`kernel/patches/xnu-12377.121.6/local/`**:
     - `libkern-support-signed-macos-block-descriptors.patch`: Supports `ptrauth_key_asda` signed Block descriptors from macOS `IOHIDFamily.kext` (fixes BT mouse/keyboard pairing panic). Audited already active via hybrid PACDA in `v13.20` `$XNU`.
     - `necp-evaluate-SIGNING_IDENTIFIER-independently-of-APP_ID.patch`: Fixes `bsd/net/necp.c` so `NECP_KERNEL_CONDITION_SIGNING_IDENTIFIER` evaluates independently of `APP_ID`, stopping `nesessionmanager` local-network privacy blocks on platform daemons (`homed`, `rapportd`, `AirPlayXPCHelper`). Rebased in `xnu_necp_signing_id_erhai.patch` (now merged identically in `v13.20` `$XNU`).
     - `vfs-enable-CONFIG_VOLFS-and-traverse-union-mounts-in-volfs.patch` & `config-enable-nullfs-in-FILESYS_BASE-for-macOS-App-Transloca.patch`: Enables `config_volfs` + `MNT_UNION -> mnt_vnodecovered` `unionget:` fallback in `vfs_lookup.c` + `nullfs`. Rebased in `xnu_volfs_nullfs_erhai.patch`.
  6. **`drivers/soc/wifi/erhai-wifi.patch` & `userland/wifi-services/erhai-interface.patch`**: Per-unit `/chosen/mac-address-wifi0`, **`IFCAP_SKYWALK` `dlil` RX/TX packet stats**, **`SET 51` `COUNTRY_CODE_CHANGED`**, and userland `copyWifiBSDName()`. Missing driver hunks rebased cleanly onto `piano` in `piano_wifi_erhai_identity_skywalk.patch` (preserving `PianoWcnRails`/`WifiHw`).
  7. **`tools/installer/identity.py` & `CHANGELOG.md` (`v0.4.0..v0.7.1`)**: 64-byte `"DRID"` v2 `IDENTITY.BIN` (`serial`, `MLB`, `ROM`, `CRC32`), `udid-version = 2`, and `Sm8750Video` `4K H.264/HEVC` VideoToolbox encode (`Eemt`) for Sidecar/AirPlay.

---

## 3. Ecosystem & Protocol Reference Catalog

### 3.1 Hackintosh / Binary Compatibility Ecosystem

#### 1. `acidanthera/FeatureUnlock` (`BSD-3-Clause`)
- **URL**: `https://github.com/acidanthera/FeatureUnlock`
- **Mechanism**: Lilu plugin (`SidecarCore`, `AirPlayXPCHelper`, `UniversalControl`, `ContinuityCapture`, `CoreBrightness`) bypassing model/SMBIOS/`kern.hv_vmm_present==1` blacklists.
- **`piano` (`Mac17,11`, `vmm-present=0`) Adaptation**: Lilu is incompatible with UniXNU's static KC, and `Mac17,11` + `vmm-present=0` already clears Intel legacy blacklists; remaining binary capability gates (if observed live on `26C5035r`) map cleanly to version-locked patchers + `sign_macho_4k.py` + TrustCache.

#### 2. `acidanthera/RestrictEvents` (`BSD-3-Clause`)
- **URL**: `https://github.com/acidanthera/RestrictEvents`
- **Mechanism**: `revpatch` flags (`sbvmm`, `asset`, `cpuname`, etc.).
- **`piano` Adaptation**: `vmm-present=0` + `/product/product-soc-name` already address system info checks; OTA software updates (`sbvmm`) remain permanently out-of-scope on custom `k27` kernels.

#### 3. `acidanthera/BrcmPatchRAM` (`BlueToolFixup`, `GPL-2.0` — Spec-Only)
- **URL**: `https://github.com/acidanthera/BrcmPatchRAM`
- **Mechanism**: Clarifies macOS 12+ relocation of HCI transport & BT policy into userspace `bluetoothd` + `bluetoothInternalControllerInfo` NVRAM checks.
- **`piano` Adaptation**: Zero GPL code borrowed; solved cleanly via `onepluspad-2pro-macos` `ErhaiBtHciShim`/`PianoBtHciShim` (`transport-encoding=3` POSIX UART + PAwR bit 40 filter + BCM4355 `0x85` VSCs + `BtHostConfig` `LeConfigCache`).

#### 4. `OpenIntelWireless/itlwm` & `AirportItlwm` (`GPL-2.0` — Spec-Only)
- **URL**: `https://github.com/OpenIntelWireless/itlwm`
- **Lessons**: Plain `IOEthernetController` breaks CoreWLAN/AirPlay/Location; even full `IO80211P2PInterface` stalls at `dequeueTxPackets` without Broadcom-style firmware multi-channel AWDL scheduling (`#292`, `#1062`), whereas `setLQM` & built-in `en0` state directly govern `apsd` / iServices reliability.

#### 5. `dortania/OpenCore-Legacy-Patcher` (`BSD-4-Clause`/mixed), `dhinakg/AMFIPass` (`BSD-3-Clause`), `acidanthera/CryptexFixup` (`BSD-3-Clause`)
- **URLs**: `https://github.com/dortania/OpenCore-Legacy-Patcher`, `https://github.com/dhinakg/AMFIPass`, `https://github.com/acidanthera/CryptexFixup`
- **Lessons**: Preserving AMFI + per-binary DER entitlements (`0xFADE7171`/`0xFADE7172`) + static TrustCache (`kernel.macho.trustcache`) keeps TCC/Keychain/ExtensionKit intact without disabling AMFI globally (`mac-amfi-launch-permissive=1` + `sign_macho_4k.py`).

### 3.2 Continuity, AWDL, Video & Apple Identity Research

#### 6. `seemoo-lab/owl` & `seemoo-lab/opendrop` (`GPL-3.0` — Spec-Only)
- **URLs**: `https://github.com/seemoo-lab/owl`, `https://github.com/seemoo-lab/opendrop`
- **Protocol Reference**: IEEE 802.11 `00:17:F2` `0x08` PSF/MIF Action frames (`00:25:00:ff:94:73`), ch 6/44/149 availability windows, master election, `_airdrop._tcp` HTTPS `/Discover`, `/Ask`, `/Upload`. Re-implemented from scratch (`BSD-2-Clause-Patent`) in `wifi-p2p-awdl/awdl_owl_proto.h`.

#### 7. `furiousMAC/continuity` (`GPL-2.0`) & `seemoo-lab/apple-continuity-tools` (`GPL-3.0`) — Spec-Only
- **URLs**: `https://github.com/furiousMAC/continuity`, `https://github.com/seemoo-lab/apple-continuity-tools`
- **Protocol Reference**: Apple Company ID `0x004C` Manufacturer Specific Data TLVs (`0x05` AirDrop, `0x06` HomeKit, `0x07` Proximity, `0x09`/`0x0A` AirPlay, `0x0C` Handoff, `0x0F` Nearby Action, `0x10` Nearby Info, `0x12` Find My). Re-implemented cleanly in `ble-continuity/apple_continuity_tlv.h`.

#### 8. `Kanevry/tethercam` (`MIT` excluding `obs-plugin/`) & `peetzweg/opendisplay` (`GPL-3.0` — Spec-Only)
- **URLs**: `https://github.com/Kanevry/tethercam`, `https://github.com/peetzweg/opendisplay`
- **Architecture**: `tethercam` pairs cleanly with `piano`'s `ADR-004` zero-cert `CMIOExtension` loader over `en0` LAN or `usbmuxd`; `opendisplay` models clean-room Sidecar over LAN/USB (`Sm8750Video` VT encode accelerates server TX).

#### 9. `FDH2/UxPlay` (`GPL-3.0` — Spec-Only) & `openairplay/airplay2-receiver` (Unlicensed — Research Only)
- **Protocol Reference**: Documents `_airplay._tcp` / `_raop._tcp`, HAP `pair-setup`/`pair-verify`, and FairPlay `fp-setup` / MFi DRM blocking encrypted AirPlay 2 on non-Apple silicon.

#### 10. `UniXNU/UniXNU` & `UniXNU/UniXNU-sheng` (`BSD-2-Clause-Patent`, local `reference/UniXNU-sheng`)
- **URLs**: `https://github.com/UniXNU/UniXNU`, `https://github.com/UniXNU/UniXNU-sheng`
- **Key Mechanisms**: Zero-Xcode glibc-Linux toolchain (`sign_macho_4k.py`, `trust-append-module.py`), `KeyStoreProbe.cpp`, `ShengEthernet.cpp` (`CARD_CAPABILITIES` bit 46), and shared SM8550/SM8750 bring-up standards (`sheng-linux-build`).

#### 11. `JJTech0130/pypush` (`SSPL-1.0`), `OpenBubbles` (`Apache-2.0`/`MPL-2.0`/`rustpush`), `Dadoum/Provision` (`LGPL-2.0`) & `malmeloo/FindMy.py` (`MIT`)
- **URLs**: `https://github.com/JJTech0130/pypush`, `https://github.com/OpenBubbles/openbubbles-app`, `https://github.com/Dadoum/Provision`, `https://github.com/malmeloo/FindMy.py`
- **Lessons**: Empirically separates Anisette/ADI (`Provision`), read-only Find My decryption (`FindMy.py`), and external Validation Relay (`OpenBubbles`) from SEP silicon trust (`BAA` `ucrt`/`dcik`, Octagon/CKKS) that SM8750 hardware lacks.

---

### 3.3 AppleKeyStore, CryptoTokenKit & Non-SEP Security Research (`Spec-Only` Clean-Room Verification)

12. **`apple-oss-distributions/Security` (`APSL-2.0`) & `apple-oss-distributions/configd` (`APSL-2.0`)**:
    - **URLs**: `https://github.com/apple-oss-distributions/Security` (`tests/secdmockaks/mockaks.m`, `OSX/sec/Security/SecCTKKey.m`), `https://github.com/apple-oss-distributions/configd`
    - **Key Facts**: Official Apple OSS function signatures for `aks_system_key_collection`, `aks_system_key_get_public`, `aks_system_key_operate`, `aks_system_key_attest`, and `aks_ref_key_*`; `configd` `NetworkInterfaces.plist` regeneration behavior when cleared prior to reboot.

13. **`theos/sdks` (`AppleKeyStore.tbd`)**:
    - **URL**: `https://github.com/theos/sdks`
    - **Key Facts**: Public symbol inventory for `_aks_ref_key_*` and `_aks_system_key_{attest,collection,get_public,operate,sign}` validating our SoftAKS selector surface.

14. **`alberrboyyy/J314-sep` (Unlicensed — `Spec-Only / Clean-Room`)**:
    - **URL**: `https://github.com/alberrboyyy/J314-sep` (`docs/sks_protocol.md`, `docs/applekeystored_identity.md` §10)
    - **Key Facts**: Documents macOS `27.2.1` `AppleSEPKeyStore` `sel=43` DER dictionary grammar and confirms `_aks_system_key_collection` encodes `SET (0x31) { ("o","oskc2") [12 B], ("skt",INTEGER) [10 B], ("skg",INTEGER) [10 B] }` (**34 B exact**, `bh = -1`, zero `rk`/`acmh`), proving the exact wire origin of `com4_boot.log` `op=oskc2 bh=-1 in=34`.

15. **`EthanArbuckle/iPhone17-1_18.2_22C152_Restore` (RE Framework Dump — `Spec-Only / Clean-Room`)**:
    - **URL**: `https://github.com/EthanArbuckle/iPhone17-1_18.2_22C152_Restore` (`CryptoTokenKit.framework/{TKLocalSEPSystemKey.m,TKLocalSEPRefKey.m}`)
    - **Key Facts**: Documents `+[TKLocalSEPSystemKey hasSystemKey:ACMHandle:]` bitmask `0x4684` (`{2=UIK, 7=Haven, 9=DAK, 10=SDAK, 14=DCIK}`), which calls `aks_system_key_collection` (`oskc2`) with `skg=2` (committed) and retries once with `skg=3` (proposed) if non-zero (`skt != 14`), caching `-1` (`CryptoTokenKit code=-1`) when `kAksUnsupported` (`0xe00002c7`) is returned, plus `TKLocalSEPRefKey` op mapping (`oc`/`osgn`/`ock`/`odel`/`oect`/`okd`/`oa`).

16. **`ByteV0rtex/CVE-2026-65343`, `0xjohnnydev/{SEP-Exhaustion-Kernel-Panic,AppleKeyStore-close-UAF}`, `pisanvs/applekeystore-kvm-patches`**:
    - **URLs**: `https://github.com/ByteV0rtex/CVE-2026-65343`, `https://github.com/0xjohnnydev/SEP-Exhaustion-Kernel-Panic`, `https://github.com/0xjohnnydev/AppleKeyStore-close-UAF`, `https://github.com/pisanvs/applekeystore-kvm-patches`
    - **Key Facts**: Confirms iOS/macOS `26.x+` `Security.framework -> ctkd` XPC routing for SE keys and non-SEP `AppleKeyStore` panic boundaries (`_REQUIRE_func` on KVM/QEMU without SEP).

17. **`apple/security-pcc` (`Apple PCC Internal License` — Reference Only / Zero Code Reuse)**:
    - **URL**: `https://github.com/apple/security-pcc` (`libsecureconfig/secureconfigd/AKS-Bridging.m`)
    - **Key Facts**: Confirms userspace usage pattern of `aks_ref_key_create(bad_keybag_handle, ...)` alongside `aks_system_key_dak` and `aks_system_key_generation_committed`.

18. **`darlinghq/darling` (`GPL-3.0` — `Spec-Only / Clean-Room`) & `dortania/OpenCore-Install-Guide` (`BSD-3-Clause`)**:
    - **URLs**: `https://github.com/darlinghq/darling`, `https://github.com/dortania/OpenCore-Install-Guide`
    - **Key Facts**: `libaks` open-source struct/signature references (`darling`) and macOS `NetworkInterfaces.plist` cleanup + `IOBuiltin=Yes` `en0` requirement for `iServices` (`Dortania`).

---

### 3.4 HomeKitDaemon (`HMDMainDriver`), `ath12k` WMI Service Bits & macOS 26/27 `awdl0` Research (`Spec-Only` Clean-Room Verification)

19. **`EthanArbuckle/iPhone18-3_26.1_23B85_Restore` (RE Framework Dump — `Spec-Only / Clean-Room`)**:
    - **URL**: `https://github.com/EthanArbuckle/iPhone18-3_26.1_23B85_Restore` (`HomeKitDaemon.framework/HomeKitDaemon/{HMDMainDriver.mm,HMDAppleAccountManager.mm,HomeKitDaemon.mm}`)
    - **Key Facts**: Pinpoints `-[HMDMainDriver start]` waiting indefinitely (`DBL_MAX = 1.79769313e308`) on `[appleAccountManager currentDeviceSettled]` immediately **after** `Did account settle: YES`, and proves `currentDeviceSettledPromise` fulfills only on sign-out or `__createCurrentDevice()` (`[self isServiceActive]`, non-zero `APSConnection` `pushToken`, and `[service hmd_preferredHandle]`).

20. **`torvalds/linux` (`GPL-2.0` — `Spec-Only / Clean-Room`, `drivers/net/wireless/ath/ath12k/wmi.h`)**:
    - **URL**: `https://github.com/torvalds/linux/blob/master/drivers/net/wireless/ath/ath12k/wmi.h`
    - **Key Facts**: Upstream `enum wmi_tlv_service` bit assignments for WCN7850/7860 capability probing (`52` `NAN`, `70` `DUAL_BAND_SIMULTANEOUS_SUPPORT`, `76` `MGMT_TX_WMI`, `106` `P2P_LISTEN_OFFLOAD_SUPPORT`, `120` `MULTIPLE_VDEV_RESTART`, `123` `OFFCHAN_TX_WMI`, `130` `VDEV_LIMIT_OFFCHAN`, `144` `OFFCHAN_DATA_TID`, `145` `RX_PROMISC_ENABLE`, `155` `SPOOF_MAC`, `159` `DUAL_BEACON_ON_SINGLE_MAC_MCC_SUPPORT`).

21. **`zus12873/unixnu-huanmeng` (Unlicensed — `Spec-Only / Clean-Room`)**:
    - **URL**: `https://github.com/zus12873/unixnu-huanmeng` (`docs/superpowers/plans/2026-12-03-ath12k-awdl0-airdrop-plan.md`)
    - **Key Facts**: Documents WCN7850 `num_vdevs=4` / `WMI_VDEV_TYPE_STA + SUBTYPE_P2P_DEVICE` / single-channel passive `WMI_START_SCAN_CMDID` ROC (`16..5000 ms`), `wifip2pd` 30-second sleep-timeout (`UniXNU#328`), BT LE scan duty cap during Ch 6 AW (`<= 10%/20%`), and collision-free locally-administered secondary MAC derivation.

22. **`akshaynexus/macos_helios300` (Unlicensed — `Spec-Only / Clean-Room`) & `t4t5/owly` (`MIT`)**:
    - **URLs**: `https://github.com/akshaynexus/macos_helios300` (`docs/WIFI-AWDL.md`), `https://github.com/t4t5/owly`
    - **Key Facts**: Clarifies macOS 26/27 `IO80211Family 1200.13.1` `IO80211AWDLProtocol` on `IO80211VirtualInterface` (role 6) + `nd6_alt_node_present/absent` vs legacy `IO80211P2PInterface`, and Shared (same social channel Ch 6/44/149, STA-ACKed) vs Exclusive radio placement.

23. **`Bananz0/AirportItlwm-Tahoe-AWDL` (`GPL-2.0+` — `Spec-Only / Clean-Room`)**:
    - **URL**: `https://github.com/Bananz0/AirportItlwm-Tahoe-AWDL` (`README.md`, `docs/QUALIFICATION.md`)
    - **Key Facts**: Demonstrates `awdl0` (`IO80211P2PInterface`, OCLP legacy wireless) achieving AirPlay/Screen Mirroring on Intel AX210/9560 while full AirDrop transfer still remains incomplete.
