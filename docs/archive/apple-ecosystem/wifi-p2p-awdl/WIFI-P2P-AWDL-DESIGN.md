# Wi-Fi P2P, AWDL, Identity & Continuity Networking Design (`piano-macos` / WCN7860 / macOS 27.3 `26C5035r`)

> **Scope**: Worker D deliverable for Apple Ecosystem & Continuity Suite M1–M2 on Xiaomi Pad 8 Pro (`piano`, SM8750, Qualcomm WCN7860 Wi-Fi 7, macOS 27.3 `26C5035r`).
> **Policy Compliance**: Clean-room architecture & host/kernel-compile verified patches against clean Debian `$SRC` (`v13.18` baseline), referencing **sole external upstream** [`onepluspad-2pro-macos`](https://github.com/yzddmr6/onepluspad-2pro-macos) (`reference/onepluspad-2pro-macos`, `erhai v0.7.1`, `70bcdae`). Zero `Snapdragon8Elite-Hackintosh` modifications; zero tablet reboots.

---

## 1. Read-Only Audit: Clean Debian `$SRC` vs `onepluspad-2pro-macos` (`erhai`)

### 1.1 Clean Debian `$SRC` Baseline (`package/PianoWifi/`, `package/PianoNullEthernet/`, `tooling/`)
Inspection of `~/piano-macos-build/Snapdragon8Elite-Hackintosh` establishes what is already present vs missing compared against `reference/onepluspad-2pro-macos/{drivers/soc/wifi/erhai-wifi.patch,drivers/common/network/null-ethernet-address.patch,userland/wifi-services/erhai-interface.patch,CHANGELOG.md}`:

| Subsystem / Feature | Status on Clean Debian `$SRC` | Findings & Exact Symbols Inspected |
|---|---|---|
| **Sandbox grant list (`NativeSandboxGrantProcess`)** | **Mostly present** (1 process missing) | `PianoWifi80211.h:73-75` already exports comma-list `"airportd,sharingd,wifip2pd,wifivelocityd,ControlCenter,SystemUIServer,WiFiAgent,System Settings,configd,symptomsd,nesessionmanager,UserEventAgent"`. Missing `AirPlayXPCHelper`; `WifiApple80211.h:580-581` still holds outdated single-string comment; `kVirtualIfRole (96)` lacks query/answered counters (`State` padding slots). |
| **Per-unit Wi-Fi MAC (`/chosen/mac-address-wifi0`)** | **MISSING** | `PianoNullEthernet.cpp:24` hardcodes `02:50:49:41:4e:01`; `PianoWifi.cpp:2950` hardcodes `en0[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x01}`; `configs/k273-adt.toml:64` carries placeholder `"025049414e01"`; `tooling/adt/make-piano-adt.py` has `derive_bt_address()` but lacks `derive_wifi_address()` / `--wifi-address-file`. |
| **`IFCAP_SKYWALK` / `dlil` interface counters** | **MISSING** | `PianoWifiEthernet.cpp:199,268` calls `inputPacket()` and `piano_wifi_net_send()` without `ifnet_capabilities_supported(ifp) & IFCAP_SKYWALK` -> `ifnet_stat_increment_in(ifp, 1, length, 0)` / `ifnet_stat_increment_out(ifp, 1, 0, 0)` (`erhai` v0.6.3 Skywalk statistics fix). XNU KPI headers & `all-kpi.exp` export all three symbols. |
| **Dynamic Regulatory Country (`SET 51` / event `11`)** | **MISSING** (comment only) | `WifiApple80211.h:111` documents event `11` (`COUNTRY_CODE_CHANGED`), `1200-1212` returns `kErrUnsupported` on country change; `PianoWifi80211.h:1234` only reads static property once. Missing `kWmiCmdSetCurrentCountry (0x3a001)` (`0x25f`), `piano_wifi_country()`, `piano_wifi_set_country()`, `WifiLink.h::kLinkCountry`, and `kEvCountryCodeChanged = 11`. |
| **Current-join sysctl (`machdep.piano_wifi_join_current`)** | **PRESENT** | `WifiProfile.h:19-20`, `PianoWifi.cpp:4100`, `piano-wifi-join.m` already implement `PIANO_WIFI_CURRENT_JOIN_SYSCTL`. |
| **Dynamic Wi-Fi BSD name (`copyWifiBSDName()`)** | **MISSING in userland** | `erhai-interface.patch` introduces `userland/wifi-services/Interface.h` (`copyWifiBSDName()` via `IORegistry` lookup on `PianoWifi80211`) replacing hardcoded `"en0"`/`@"en0"` in `piano-wifi-controls`, `piano-wifi-join`, and `piano-airportd-kick.sh`. Currently `$SRC` still uses `"en0"` (`test_piano_wifi_join.py` asserts `raw_en0_associated()`). |
| **BT Coex MAC config (`clearAsyncSbs`) & `IFF_RUNNING` / `SET 19`** | **PRESENT** | `WifiLink.h:47,411` (`kLinkMacConfig`), `PianoWifiEthernet.cpp:234` (`syncRunning`), `WifiApple80211.h:833-848` (`powerEventRequired`, `powerOnScanCacheEventRequired`), `kShengAll (0x1..0x200)` already landed. |
| **802.11ax HE (`WifiHe.h`), BA 256 & `ErhaiWifiBoard.h` PMU** | **Deferred / Not Applicable** | HE PHY (`WifiHe.h`, `kPhy11ax`, `kMcs`/`kNss`/`kGuardInterval`) deferred post-M2. `PianoWcnRails.h` and `WifiHw.h` pin/rail/`bd_p81.elf`/`regdb_xiaomi.bin` bindings remain strictly `piano`-specific (never overwritten by `erhai` board constants). |
| **Multi-VDEV & Action Frame WMI Baseline** | **PRESENT** | `WifiHw.h:637` sets `kWmiCfgNumVdevs = 4` and `kWmiCfgNumPeers = 16`. `assocBuildMgmtTx()` (`WifiAssoc.h`) and `baEvent()` (`PianoWifi.cpp`) actively exchange IEEE 802.11 Action frames (`0xd0`) via `kWmiCmdMgmtTxSend (0x07008)` / `kWmiEvtMgmtRx (0x07001)` over 32-bit SMMU DMA. |

### 1.2 Darwin Linux Toolchain & 4 KiB Signer Audit
- `~/piano-macos-build/bin/darwin-a830-cc` wraps `/opt/unixnu-linux/llvm/bin/clang` with `-isysroot /opt/unixnu-linux/sdks/MacOSX26.1.sdk -fuse-ld=lld` (`-target arm64e-apple-macos27.0` overrideable).
- `MacOSX26.1.sdk` provides `<ifaddrs.h>`, `<net/if_media.h>` (`IFM_IEEE80211 = 0x80`, `IFM_NMASK = 0xe0`, `IFM_AVALID = 0x1`, `IFM_ACTIVE = 0x2`), `<net/if_dl.h>`, `<dns_sd.h>`, and `libSystem.tbd` (`_DNSServiceBrowse`, `_DNSServiceProcessResult`, `_DNSServiceRefSockFD`, `_DNSServiceRefDeallocate`).
- `~/piano-macos-build/bin/sign_macho_4k.py` signs Mach-O binaries with 4 KiB pages (`CodeDirectory v0x20400`, `PAGE_SHIFT=12`), embedding both CSSLOT 5 XML (`0xFADE7171`) and CSSLOT 7 DER (`0xFADE7172`) entitlements; linking with `-Wl,-headerpad_max_install_names` guarantees headroom for `LC_CODE_SIGNATURE`.

---

## 2. Two Stacked Rebased Patches (Clean `$SRC` Compatible)

1. **`piano_wifi_awdl_prep.patch`** (rebased onto clean `$SRC`):
   - Adds `AirPlayXPCHelper` to `PianoWifi80211::kNativeSandboxGrantProcesses`.
   - Updates `WifiApple80211.h::kShengGrant` comment accurately.
   - Places `uint16_t virtualIfRoleQueries` and `uint16_t virtualIfRoleAnswered` inside existing 3-byte alignment padding in `struct State` (keeping `sizeof(State) == 4816` and `sizeof(State) + kScratchBytes + sizeof(Seen) == 16376 < 16384`).
   - Increments telemetry in `kVirtualIfRole (96)` (preserving `kErrUnsupported` default) and logs `PianoWifiP2pPrepV1` in `PianoWifi80211::report()`.
2. **`piano_wifi_erhai_identity_skywalk.patch`** (rebased onto clean `$SRC`, stacks cleanly over Patch 1 with zero hunk collisions):
   - **Per-Unit MAC Identity**:
     - `package/PianoNullEthernet/PianoNullEthernet.cpp`: `chosenAddress()` reads 6-byte unicast `/chosen/mac-address-wifi0`, falling back to `02:50:49:41:4e:01`, never logging unit MAC bytes.
     - `package/PianoWifi/PianoWifi.cpp` & `WifiLink.h`: `boardMac()` reads `/chosen/mac-address-wifi0` (`kBoardMacOwn` vs `kBoardMacPlaceholder` vs `kBoardMacBuiltIn`) and propagates `LinkOptions::ownMacFrom` into `chooseVdevMac()`.
     - `tooling/adt/make-piano-adt.py`: Adds `wifi_address()` and `derive_wifi_address(unique_chip_id_hex)` (FNV-1a with `unixnu-wifi0`, locally administered unicast bit set, explicitly avoiding `02:50:49:41:4e:01`), injecting `/chosen/mac-address-wifi0` per unit so `configs/k273-adt.toml`'s placeholder is overridden.
   - **`IFCAP_SKYWALK` Interface Counters**:
     - `package/PianoWifi/PianoWifiEthernet.cpp`: Adds `ifnet_stat_increment_in(ifp, 1, length, 0)` in `netInput()` and `ifnet_stat_increment_out(ifp, 1, 0, 0)` in `outputPacket()` when `ifnet_capabilities_supported(ifp) & IFCAP_SKYWALK`.
   - **`SET 51` `COUNTRY_CODE` & BSD Event `11` (`COUNTRY_CODE_CHANGED`)**:
     - `WifiHw.h`, `WifiAssoc.h`, `WifiAssocSnapshot.h`, `WifiLink.h`, `PianoWifi.cpp`, `WifiApple80211.h`, `PianoWifi80211.h`, `tooling/k27/build-native-piano-wifi-ethernet.sh`, and unit tests (`apple80211_host.cpp`, `assoc_host.cpp`, `wmi_host.cpp`).
     - Supports `piano-wifi-country=XX` boot-arg and runtime `SET 51` via WMI `0x3a001`, waiting for `kWmiEvtRegChanListCc`/`Ext` confirmation before rebuilding `ChanList` and posting `kEvCountryCodeChanged (11)`.
   - **Future Follow-up (`copyWifiBSDName()`)**: When transitioning Wi-Fi away from primary `en0` (`piano-wifi-en0=0`) for multi-NIC Continuity setups, port `erhai-interface.patch`'s `Interface.h::copyWifiBSDName()` into `piano-wifi-controls`, `piano-wifi-join`, and `piano-airportd-kick.sh` alongside updating `test_piano_wifi_join.py`.

---

## 3. Three-Path AWDL & Continuity Networking Feasibility on WCN7860

| Dimension | **Path A: Native Kernel `awdl0`/`p2p0` + `wifip2pd` in `PianoWifi`** | **Path B: Userland `owl`-style AWDL Daemon + `opendrop` Bridge** | **Path C: Infrastructure Wi-Fi (`en*`) & Wired USB Continuity** |
|---|---|---|---|
| **Mechanism** | Implement `IO80211P2PInterface`, Apple80211 P2P/AWDL IOCTLs, `p2p0`/`awdl0` BSD netifs, and Broadcom AWDL engine in kernel. | Userland daemon owns `utun*` (`fe80::` + mDNS) and sends/receives raw `00:17:F2` `0x08` Action frames via WCN7860 `P2P_DEVICE`/`MONITOR` bridge; `opendrop` handles AirDrop HTTPS/`cpio`. | Use infrastructure Wi-Fi Bonjour (`_hap._tcp`, `_matter._tcp`, `_homekit._tcp`, `_airplay._tcp`, `_raop._tcp`, `_companion-link._tcp`, `_rdlink._tcp`) + BLE + iCloud + wired USB `usbmuxd`. |
| **WCN7860 Hardware Fit** | **Mismatch**: `peach/amss20.bin` has **zero** Apple AWDL firmware offload (no PSF/MIF scheduler, no hardware `phyTxTime` microsecond stamping, no Apple peer cache). | **Partial Fit**: `kWmiCfgNumVdevs = 4` leaves 3 free VDEVs alongside `vdev 0` STA; `kWmiCmdMgmtTxSend (0x07008)` / `kWmiEvtMgmtRx (0x07001)` already operate, though off-channel Ch 6/44/149 hopping competes with single-radio STA traffic. | **Full Fit**: Operates natively over `en0` / active `IFM_IEEE80211` Wi-Fi + `PianoBluetooth` BLE + `PianoUsbHost` / `PianoUsbcArbiter` without STA channel disruption. |
| **macOS 27.3 Risk & Licensing** | Very high fragility on `IO80211P2PInterface`; GPL `OpenIntelWireless` code is incompatible with `BSD-2-Clause-Patent`. | Clean-room C++17 `awdl_owl_proto.h` written strictly from IEEE 802.11 + public wire specs, isolated from `wifip2pd`. | Standard Darwin KPIs + RFC 6762 mDNS + clean-room `PianoWifi` / `PianoUsbHost`. |
| **Role** | **Defer** (keep only prep telemetry + sandbox grant in Patch 1). | **Experimental Phase 2** (AirDrop peer Action bridge after `WmiServiceReady` P2P/NAN bitmap check). | **Primary Immediate Track (M1–M2)** — fastest reliable Continuity & HomeKit/Matter value with zero STA regression risk. |

---

## 4. Video Continuity: `onepluspad-2pro-macos` `Sm8750Video` 4K H.264/HEVC Encode Path for Sidecar & AirPlay Receiver

A crucial ecosystem gap between `piano`'s local `v13.18` `PianoVideo` baseline and `onepluspad-2pro-macos` (`erhai v0.7.0`, `drivers/soc/video/`) directly determines **AirPlay Mirroring Sender**, **Sidecar Host**, and **Continuity Camera / AirPlay Receiver** capability:

1. **Local `piano` `v13.18` Baseline (`PianoVideo`)**:
   - `PianoVideoVTHost.cpp` advertises hardware VT decode (`avc1`, `hvc1`; plus `vp09`) and leaves `encs` **empty** (`encoders0`), forcing CPU software encoding for **Sidecar Host** and **AirPlay Mirroring Sender**.
2. **`onepluspad-2pro-macos` `v0.7.0` `Sm8750Video` Encode Architecture**:
   - `drivers/soc/video/vt/Sm8750VideoVTHost.cpp` (`968-970`, `1006`, `1020-1026`) populates `encs` via `sm8750_video_vtenc_inventory()`, dispatches VT paravirtualized encoder fourccs (`+enc`, `-enc`, `esup`, `ecop`, `eset`, `emul`, `esta`, `epfr`, `efrm`, `ecfr`, `einv`, `Epba`, `Efds`, `Eemt`, `ebps`, `eeps`, `ests`, `etil`, `epti`, `ecti`, `emif` via `sm8750video::vtenc::isEncoderMessage()`) into `sm8750_video_vtenc_message()`, and frees on client close via `sm8750_video_vtenc_destroy()`.
   - `drivers/soc/video/vt/Sm8750VideoVTEncHost.h/.cpp` + `Sm8750VideoVTEncoder.h` expose **zero-copy IOSurface input** hardware encoders:
     - `org.erhai.sm8750video.encoder.avc` (`avc1`, 8-bit NV12 -> Annex-B -> `avcC` / ISO BMFF)
     - `org.erhai.sm8750video.encoder.hevc` (`hvc1`, 8-bit NV12 and 10-bit `P010` Main10 -> `hvcC` / ISO BMFF)
     - Automatically fragments large encoded `=sbf` sample buffers into `<= 16 KiB` (`kEemtChunkLimit = 0x4000u`) `Eemt` chunks matching macOS 27.3 `VTParavirtualizationHostEncoderSession`.
   - `drivers/soc/video/VideoEncGeometry.h` (`EncGeometry::configure()`) sizes 4-pipe SM8750 Iris VPU 3.5 HFI encoder buffers (`BITSTREAM`, `BIN`, `COMV`, `NON_COMV` with `kHdr10LutBytes = 8192`, `LINE`, `DPB`, `ARP`) cleanly up to **`kMaxWidth = 3840`, `kMaxHeight = 2160` (4K)**.
3. **Ecosystem Integration Matrix**:
   - **AirPlay Receiver** (`_airplay._tcp` / `_raop._tcp` over Wi-Fi): Already benefits from existing SM8750 hardware VT **decode** (`avc1`/`hvc1` 8/10-bit) once per-unit MAC, `IFCAP_SKYWALK` counters, and Bonjour multicast are active (subject to FairPlay DRM policy for non-PIN/AirPlay 1 vs DRM streams).
   - **Sidecar Host & AirPlay Mirroring Sender (`piano` -> iPad/Apple TV)** & **Continuity Camera**: Porting `Sm8750VideoVTEncHost` + `Sm8750VideoVTEncoder` + `VideoEncGeometry` from `reference/onepluspad-2pro-macos/drivers/soc/video/` unlocks hardware **4K H.264/HEVC (`avc1`/`hvc1`/`P010`) VideoToolbox encode**, eliminating high CPU/thermal load when streaming 60 Hz desktop frames over `en0` Wi-Fi or wired USB-C (`usbmuxd` via `PianoUsbHost` / `PianoUsbcArbiter`).

---

## 5. Clean-Room Implementation Summary (`awdl_owl_proto.h`, `piano_continuity_probe.c`)

1. **`awdl_owl_proto.h` (`BSD-2-Clause-Patent`, C++17)**:
   - IEEE 802.11 Vendor Action Frame header (`Category=127`, `OUI=00:17:F2`, `Type=0x08`, `AWDL 1.0`, `PSF=0x00`, `MIF=0x03`, `phyTxTimeUs`, `targetTxTimeUs`), bounds-checked TLV codec (`SyncParams`, `ElectionParams V1/V2`, `DataPathState`, `ARPA`, `ChannelSeq`, `SyncTree`, `Version`), deterministic election comparator & AW channel lookup, plus `wmi::buildVdevCreateTyped()` / `wmi::buildMgmtTxAction()` matching `WifiWmi.h`/`WifiHw.h`.
2. **`piano_continuity_probe.c` (Upgraded Pure-C11 Diagnostic Probe)**:
   - Dynamically enumerates `en0..en9` via `getifaddrs()`, queries `SIOCGIFMEDIA` across every discovered `en0..en9` + `awdl0`, selects the active `IFM_IEEE80211` interface via `piano_select_active_wifi_en()` instead of hardcoding `en0`.
   - Verifies whether the active Wi-Fi MAC is fallback placeholder `02:50:49:41:4e:01` (`PLACEHOLDER-02:50:49:41:4e:01`) vs a per-unit unique unicast MAC (`UNIQUE-UNICAST`, masking middle bytes in logs).
   - Executes bounded non-blocking `DNSServiceBrowse` (`150 ms` `poll()`) + multicast `224.0.0.251:5353` UDP readiness across HomeKit, Matter, AirPlay, Companion Link, and Continuity services: `_hap._tcp`, `_matter._tcp`, `_homekit._tcp`, `_airplay._tcp`, `_raop._tcp`, `_companion-link._tcp`, `_rdlink._tcp`, `_airdrop._tcp`.
   - Provides deterministic Linux ASan+UBSan `--self-test` validating `en0..en9` selection, placeholder vs unique MAC checks, IEEE 802.11 media decoding, and DNS-SD PTR packet encoding for all 8 service types.

---

## 6. Linux 4 KiB Mach-O Signing, Entitlements & TrustCache Plan

```bash
cd ~/piano-macos-build/apple-ecosystem/wifi-p2p-awdl

~/piano-macos-build/bin/darwin-a830-cc \
  -target arm64e-apple-macos27.0 -std=c11 -O2 -Wall -Wextra -Werror \
  -Wl,-headerpad_max_install_names \
  piano_continuity_probe.c -o piano-continuity-probe

python3 ~/piano-macos-build/bin/sign_macho_4k.py \
  --identifier org.unixnu.piano.continuity-probe \
  --entitlements piano_continuity_probe.entitlements.plist \
  piano-continuity-probe

python3 ~/piano-macos-build/bin/sign_macho_4k.py --verify piano-continuity-probe
```

See [SIGNING-MANIFEST.md](SIGNING-MANIFEST.md) for current SHA-256 checksums, byte size, 40-hex CDHash, and non-destructive `trust-append-module.py` test output.

---

## 7. `v13.20-erhai-r6` Phase 2a: Live `r5` Telemetry, GitHub Prior-Art Synthesis & Honest Minimal Merge Path

### 7.1 Verified `v13.20-erhai-r5` Live AirDrop & Wi-Fi Stack Telemetry
Live measurements in `local/telemetry/v13.20-erhai-r5/` confirm the following boundaries:
1. **BLE Type 5 & Peer Discovery Already Work (`diag_5_targeted_pids.log:196-231`)**:
   - `sharingd[1130]` starts AirDrop BLE Type 5 advertising and receives nearby Apple `NearbyInfo` / `NearbyAction` packets (`WiFiP2P`, `DF 0xB0 < PeerMe Ranging AirDrop >`, `RSSI -45`, `Distance changed: Unknown -> Near`).
   - Infrastructure `en1` (`mac=02:00:00:00:00:01`, `UNIQUE-UNICAST`, `224.0.0.251:5353 tx=READY`) discovers 19 Bonjour records (`_hap._tcp=4`, `_airplay._tcp=5`, `_raop._tcp=5`, `_companion-link._tcp=5`), while `_airdrop._tcp=0` and `awdl0` returns `errno=6 (Device not configured)` (`r5_continuity_probe.log`).
2. **Kernel Registry Gap (`r5_gpu_video_bt_net.log:215`, `wifi_check.log:47`, `dmesg_poststage.log:152-154`)**:
   - `IOKitDiagnostics` confirms macOS `IO80211Interface`, `IO80211VirtualInterface`, `IO80211P2PInterface`, and active `IOSkywalk*` network instances are **0** in `piano`'s KernelCollection; `PianoWifi80211` overrides `IOClass` via `IOEthernetController`/`IO80211Controller` (`PianoWifiEthernet`) on `en1`.
   - `PianoWifi80211` logged `PianoWifiP2pPrepV1 grant_airplay=0 virtual_if_role_queries=65 answered=0 (en0 STA primary)` (`dmesg_poststage.log:154`, because `piano_wifi_awdl_prep.patch` gated `grant_airplay` on `sheng & kShengGrant` with `sheng mode 0`). All 65 `GET 96` (`VIRTUAL_IF_ROLE`) calls properly returned `EOPNOTSUPP` (`0x66`), and `SET 94` (`VIRTUAL_IF_CREATE`) was never issued.
3. **Stale `en0` Blocking Clean Built-In Wi-Fi Promotion (`r5_gpu_video_bt_net.log:77-92`)**:
   - `/Library/Preferences/SystemConfiguration/NetworkInterfaces.plist` still holds a stale `Ethernet` `en0` (`IOMACAddress = 0x025049414e01`), forcing `IOBuiltin=Yes` `IEEE80211` (`02:00:00:00:00:01`) onto `en1`.

### 7.2 Clean-Room GitHub Prior-Art Synthesis (`Spec-Only`, Zero Code Copied)
1. **`akshaynexus/macos_helios300` (`docs/WIFI-AWDL.md`, `Spec-Only`) & `t4t5/owly` (`MIT`)**:
   - Native macOS 26/27 `IO80211Family 1200.13.1` uses `IO80211AWDLProtocol` on `IO80211VirtualInterface` (role 6, 63 pure-virtual methods), `IO80211AWDLPeerManager`, and kernel `nd6_alt_node_present/absent` rather than Ventura's legacy `IO80211P2PInterface`.
   - Adopts `owly`'s Shared vs Exclusive radio placement model: when the STA is already on an AWDL social channel (Ch 6, 44, or 149), Shared placement operates on the STA channel with **zero off-channel switching** and relies on the STA MAC so firmware ACKs unicast frames natively.
2. **`zus12873/unixnu-huanmeng` (`docs/superpowers/plans/2026-12-03-ath12k-awdl0-airdrop-plan.md`, `sheng` SM8550/WCN7850, `Spec-Only`)**:
   - WCN7850/7860 firmware (`num_vdevs=4`, `num_peers=16`) supports `WMI_VDEV_TYPE_STA + WMI_VDEV_SUBTYPE_P2P_DEVICE`, single-channel passive `WMI_START_SCAN_CMDID` ROC (`16..5000 ms`), `WMI_MGMT_TX_SEND_CMDID (0x07008)`, and `WMI_MGMT_RX_EVENTID (0x07001)`.
   - Critical runtime hazards verified: (a) `/usr/libexec/wifip2pd` hooks `powerd` sleep and triggers a **30-second sleep timeout** (`UniXNU#328`) if `awdl0` does not acknowledge `kIOMessageSystemWillSleep` synchronously (`< 50 ms`) and decline NAN WoW cleanly; (b) BT LE scan duty must be capped (`<= 10%` passive / `<= 20%` active) while AWDL dwells on 2.4 GHz Ch 6; (c) secondary P2P/AWDL MAC derivation must toggle higher unicast bits (`bits 2..3`) so it never collides with an already locally-administered `en0` MAC (`(mac[0] & 0x02) != 0`).
3. **`Bananz0/AirportItlwm-Tahoe-AWDL` (`GPL-2.0+`, `Spec-Only`)**:
   - Confirms that even OCLP-restored Ventura legacy `IO80211P2PInterface` + `wifip2pd` + `awdl0` on Intel AX210/9560 enables AirPlay/Screen Mirroring, while full over-the-air AirDrop transfers remain incomplete without complete AWDL data/schedule firmware coordination.

### 7.3 Hard Prohibition on Fake / Stub `awdl0`
A fake or stub `awdl0` without real over-the-air `00:17:F2` PSF/MIF Action frames and `fe80::` 802.11 Data TX/RX **must NOT** be merged:
- Nearby iPhone/Mac peers expect air-level AWDL Action/Data frames on Ch 6/44/149 after BLE Type 5; a stub transmits nothing, so AirDrop fails 100%.
- Publishing `IFEF_AWDL` `awdl0` causes `mDNSResponder` and `AirPlayXPCHelper` (`SupportsAWDLSolo`) to blackhole Bonjour/AirPlay discovery onto the dead `awdl0` link instead of working `en0`/`en1`, breaking existing working Continuity/AirPlay services and risking `wifip2pd` 30-second sleep timeouts (`sharingd` IOCTL spin).

### 7.4 Phased Roadmap: `v13.20-erhai-r6` Minimal Phase 2a vs Phase 2b / Phase 3
1. **Phase 2a (`v13.20-erhai-r6` Minimal Mergeable — Zero Stub `awdl0`, Zero STA Regression)**:
   - **Identity & `en0` Cleanup**: Merge `PianoNullEthernet.cpp` `chosenAddress()` (`piano_wifi_erhai_identity_skywalk.patch` Hunk 1) + `NetworkInterfaces.plist` reset in `stage_v1320_r6.sh` so `IOBuiltin=Yes` `02:00:00:00:00:01` promotes to `en0` (also verify `PianoWifiEthernet.cpp` `IFCAP_SKYWALK` `ifnet_stat_increment_in/out` is live).
   - **Grant Audit & Read-Only P2P IOCTL Telemetry**: Clarify/fix `grant_airplay=0` under `sheng mode 0` in `PianoWifi80211.h` (`kNativeSandboxGrantProcesses` is already exported unambiguously, whereas `report()` checked `kShengGrant`), and keep `kVirtualIfRole (96)` / `VIRTUAL_IF_CREATE (94)` strictly returning `kErrUnsupported (102)` until a real radio path exists.
   - **WCN7860 Firmware Capability & Passive AWDL Action-Frame Observer (Zero TX, Zero 2nd VDEV)**:
     - One-shot dump of `WMI_SERVICE_READY` + `WMI_SERVICE_AVAILABLE (0x4022)` service bits (`ath12k` `wmi_tlv_service`: bit `52` `NAN`, bit `70` `DBS`, bit `76` `MGMT_TX_WMI`, bit `106` `P2P_LISTEN_OFFLOAD`, bit `123` `OFFCHAN_TX_WMI`, bit `144` `OFFCHAN_DATA_TID`, bit `145` `RX_PROMISC_ENABLE`, bit `155` `SPOOF_MAC`, bit `159` `MCC`).
     - Zero-heap, `<= 256 B` stack O(1) classifier (`awdl_owl_proto.h::classifyMgmtRxAwdlFrame()`) hooked read-only into `kWmiEvtMgmtRx (0x07001)` to count/log nearby `00:17:F2` `0x08` PSF/MIF Action frames without altering `en0` STA behavior.
   - **Mandatory Kext Gate Before Merging Into `$SRC`**: `PianoWifi.o` stack frame check (`check-kext-stack.py` / `llvm-objdump`, `<= 2048 B` on `16 KiB` ladder thread) + `check-kext-imports.py` (`0 unresolved`) + `PianoWifi/tests/*_host` + `wifi_p2p_awdl_host` (`ASan+UBSan`).
2. **Phase 2b (Post-`r6`, gated on live `amss20.bin` capability & passive RX results)**:
   - Second WCN7860 VDEV (`vdev 1` `WMI_VDEV_TYPE_STA + P2P_DEVICE` / `MONITOR`) + `RocController` (`16..5000 ms` with STA preemption) + `00:17:F2` LLC/SNAP Data TX/RX bridged to a clean-room userspace `utun*` (`fe80::` + `opendrop`/Bonjour) daemon — bypassing missing `IO80211P2PInterface`.
3. **Phase 3 (Native macOS `awdl0` / AirDrop UI)**:
   - Hybrid BSD `awdl0` (`IFEF_AWDL`, `nd6_alt_node_present/absent`, synchronous `< 50 ms` `wifip2pd` sleep-ack, BT LE scan cap `<= 10%/20%` on Ch 6, runtime `awdl=0` kill switch).

---

## 8. `r10` Phase 2b (`vdev 1` + Time-Sliced ROC) Architecture & Phase 3 Blueprint

### 8.1 `r9.1` Live Hardware Evidence Driving Phase 2b
Live `r9.1` telemetry (`local/telemetry/r9.1-live/dbg1.log:2502`) resolved the WCN7860 firmware capability question:
- `nan=1 dbs=1 mgmt_tx=1 p2p_lo=1 offchan_tx=1 offchan_tid=1 promisc=0 spoof_mac=1 mcc=1`.
- Because `promisc=0` (`WMI_TLV_SERVICE_RX_PROMISC_ENABLE=0`), generic monitor-promiscuous RX on `vdev 0` cannot receive neighbor AWDL Action frames while associated or idle. Conversely, `kWmiCfgNumVdevs=4` (`WifiHw.h:635`), `spoof_mac=1`, `mgmt_tx=1`, `p2p_lo=1`, `offchan_tx=1`, `offchan_tid=1`, `dbs=1`, and `mcc=1` are all supported by `amss20.bin`.
- Consequently, `r10` implements **Phase 2b** (`piano_wifi_awdl_phase2b.patch` stacked cleanly atop `piano_wifi_awdl_phase2a.patch`):
  1. **Second VDEV (`vdev 1`, `WMI_VDEV_TYPE_STA + WMI_VDEV_SUBTYPE_P2P_DEVICE`)** with collision-free derived unicast MAC (`deriveP2pMac`, toggling bit `2` on top of an already locally-administered `en0` MAC such as `02:00:00:00:00:01` -> `8a:c7:df:b9:38:51`).
  2. **STA-Preemptible Time-Sliced Social ROC**: single-channel passive `WMI_START_SCAN_CMDID` slices (`16..5000 ms`, default `128 ms`) cycling Ch `6` (`2437 MHz`) / Ch `44` (`5220 MHz`) / Ch `149` (`5745 MHz`), using disjoint `scanId` (`0xa030`/`0xa031`) and `descId` (`0x0ad00000` prefix), yielding immediately via `WMI_STOP_SCAN_CMDID` on STA TX/RX activity, STA scan, join/roam, or stop.
  3. **Dynamic `sysctl` Gate (Default OFF, Zero Boot-Arg Bytes)**: `machdep.piano_wifi_awdl_p2b` registered via dynamic `sysctl_register_oid` (`0` = completely inert; `1` = `vdev 1` passive ROC RX counting peer `00:17:F2` PSF/MIF frames in `rx_vdev1` + social channel buckets; `2` = passive RX + rate-limited clean-room `120 B` PSF TX via `WMI_MGMT_TX_SEND 0x07008` when `regChannel` permits active radiation).
  4. **Synchronous `< 50 ms` Sleep / Teardown Quiesce**: `awdlP2bQuiesce()` drains `WMI_STOP_SCAN` + `WMI_VDEV_DELETE` (`0x05002` / `0x05006`) within a `45 ms` hard bound prior to STA teardown, suspend, or `linkTeardown()`.
  5. **No Stub `awdl0`**: `kVirtualIfRole (96)` and `VIRTUAL_IF_CREATE (94)` continue returning `kErrUnsupported`.

### 8.2 Phase 3 Blueprint (Unlocked After Phase 2b Air PSF Verification)
**Mandatory Phase 3 Entry Gate**: Live `r10` testing with `machdep.piano_wifi_awdl_p2b=1` and `=2` must first confirm (1) non-zero `rx_vdev1` `00:17:F2` PSF/MIF captures from nearby Apple devices, (2) `WMI_EVT_MGMT_TX_COMPLETION` `status=0` for `vdev 1` PSF TX and peer detection, (3) zero `en0` STA ping/throughput/rejoin regression, and (4) `awdlP2bQuiesce` `< 50 ms` across sleep/wake cycles.

1. **Track 3A — Userspace `utun*` + Clean-Room `owl`/`opendrop` Data-Plane Bridge (First Target)**:
   - **Kernel Boundary (`PianoWifi` -> `PF_SYSTEM` Control Socket)**: Extend the existing `PianoWifiNet` control channel (or dedicated control tag alongside EAPOL) to multiplex (a) received `00:17:F2` `0x08` Action & LLC/SNAP Data (`aa:aa:03:00:17:f2:08:00`) frames tagged with channel/RSSI/timestamps, and (b) TX requests from userspace routed via `WMI_MGMT_TX_SEND_CMDID (0x07008)` for PSF/MIF and `WMI_OFFCHAN_DATA_TX_SEND_CMDID (0x07009)` / peer-mapped vdev1 frames (`offchan_tx=1`, `offchan_tid=1`, `spoof_mac=1`).
   - **Userspace `owl`-Style Engine (`BSD-2-Clause-Patent`)**: Clean-room daemon (built on [`awdl_owl_proto.h`](awdl_owl_proto.h), signed with `sign_macho_4k.py` + TrustCached) creates `utun*` with derived EUI-64 `fe80::` IPv6 address, runs Election V1/V2 (`ElectionParams` + `MasterIndicationFrame`), drives 16-slot AW/ETW channel sequence aligned with `vdev 1` ROC grants, maintains peer ARP/neighbor table (`DataPathState` / `ARPA`), and runs `mDNSResponder`/Bonjour `_airdrop._tcp` + `opendrop` HTTPS/`cpio` transfer without requiring private `IO80211AWDLProtocol` KPIs.

2. **Track 3B — Native macOS `awdl0` / `IO80211AWDLProtocol` Integration (System AirDrop UI)**:
   - Once Track 3A proves stable peer-to-peer bulk data transfer over `vdev 1` off-channel TX/RX, expose native `awdl0` (`IFEF_AWDL`, `nd6_alt_node_present/absent`, role-6 `IO80211VirtualInterface` / `IO80211AWDLProtocol` shim in `PianoWifi80211` alongside `NativeSandboxGrantProcess` including `sharingd`, `wifip2pd`, `AirPlayXPCHelper`), flipping `kVirtualIfRole (96)` and `VIRTUAL_IF_CREATE (94)` to bind `vdev 1`.
   - Enforce three stability invariants before enabling `awdl0`: (a) synchronous `< 50 ms` `wifip2pd` sleep ACK (`UniXNU#328` prevention) + explicit NAN WoW decline; (b) BT LE scan duty throttle (`<= 10%` passive / `<= 20%` active) coordinated via `PianoBluetooth` while `vdev 1` dwells on 2.4 GHz Ch 6; and (c) runtime `sysctl` kill switch forcing immediate `awdl0` down if link health degrades so `AirPlayXPCHelper` / `mDNSResponder` falls back cleanly to `en0`.

3. **Video Continuity Pair: Sidecar & AirPlay Mirroring Sender (`Sm8750Video` HW Encode)**:
   - AirDrop & Continuity discovery/control over `vdev 1` P2P (`Track 3A/3B`) pairs directly with porting `onepluspad-2pro-macos` (`erhai v0.7.0`) `Sm8750VideoVTEncHost` + `Sm8750VideoVTEncoder` + `VideoEncGeometry` into `PianoVideo` (Section 4):
     - Advertises hardware `avc1` (`8-bit NV12`) and `hvc1` (`8-bit NV12` & `10-bit P010`) encoders in `PianoVideoVTHost` (`encs` inventory), consuming zero-copy `IOSurface` frames into SM8750 Iris VPU 3.5 HFI and fragmenting output bitstreams into `<= 16 KiB` (`kEemtChunkLimit = 0x4000u`) `Eemt` chunks.
     - **Immediate Infrastructure Synergy**: Sidecar Host (`_rdlink._tcp` over `en0` Wi-Fi or wired USB-C `usbmuxd`) and AirPlay Mirroring Sender (`_airplay._tcp` over `en0` with `IFCAP_SKYWALK` live) gain full 4K 60 Hz hardware encode independently over infrastructure links, and inherit direct peer-to-peer link capability once Track 3A/3B enables wireless P2P data transport.

---

## 9. `r11` Phase 3A: Live `rx_vdev1=0` / `txAcked=0` Root-Cause Fix & Clean-Room `owl`/`utun*`/`opendrop` Bridge

### 9.1 Root-Cause Forensics From `r10` Live Capture (`dbg1.clean.log` & `awdl_live_apple_peer.log`)
Live testing on `v13.21-r10-120hz` (`local/telemetry/r10-live/awdl_live_apple_peer.log` and `dbg1.clean.log`) proved `vdev 1` (`8a:c7:df:**:**:**`) creation, `81/81` ROC completions, `< 10 ms` synchronous quiesce, and `0%` `en0` ping loss, while exposing two concrete firmware/driver defects behind `rx_vdev1=0` and `tx=0/29/0`:

1. **`tx=0/29/0` (`txAcked=0`) — WCN7860 `desc_id` 16-bit Truncation**:
   - In `WMI_MGMT_TX_SEND_CMDID (0x07008)`, `PianoWifi` submitted 32-bit tagged descriptor IDs (`kTxDescBase = 0x0ad00000u | seq` for `awdlp2b`, `0x0ba00000u | seq` for `baTurn`).
   - `dbg1.clean.log` proves `amss20.bin` echoes only the low bits in `WMI_MGMT_TX_COMPLETION_EVENTID (0x07006)`: `baTurn` (`0x0ba00001/2`) echoed as `desc_id = 1, 2` at lines `6355-6356`, and `awdlp2b` PSF transmissions (`+183221 ms`, `+185613 ms`, lines `8656`, `8666`) completed with `status = 0` (`acknowledged`) as `desc_id = 1, 2`. Because `WifiSta` checked `0 < descId <= s.descId` (`s.descId == 2` after assoc), `staOnEvent` misclassified `awdlp2b` completions as `"level 7: frame 1/2: acknowledged"`, leaving `awdlp2b.txAcked = 0` and timing out all 29 transmissions at `500 ms`.
   - **Fix (`piano_wifi_awdl_phase3a.patch`)**: Replace `0x0ad00000u` with compact 9-bit descriptor IDs **`kTxDescBase = 0x180u`..`0x1ffu` (`384..511`)**, strictly `< 512` (so 16-bit/12-bit truncation never alters them) and disjoint from `WifiSta`/`baTurn` small counters, processed in `awdlP2bEvent()` before `baEvent()`/`staOnEvent()`. Note broadcast `DA=ff:ff:ff:ff:ff:ff` frames have no 802.11 ACK; firmware still reports `status=0` when the frame hits the air (`8656`, `8666`).

2. **`rx_vdev1=0` & `pre=11/17` (`65%`) Over-Preemption**:
   - **Missing ROC RX Filter Flags & AWDL BSSID**: `r10` `buildRocStartScan()` sent only `WMI_SCAN_FLAG_PASSIVE | WMI_SCAN_CHAN_STAT_EVENT` (`0x0011`) and 1 broadcast BSSID (`ff:ff:ff:ff:ff:ff`). Because WCN7860 has `WMI_TLV_SERVICE_RX_PROMISC_ENABLE=0`, firmware dropped peer AWDL Action frames during ROC. Phase 3A adds **`kRocProfileFull` (`0x6111u` = `PASSIVE | CHAN_STAT | PROMISCUOS 0x0100 | OFFCHAN_MGMT_TX 0x2000 | OFFCHAN_DATA_TX 0x4000`, `word 34 = 0u`, `2` BSSIDs `{ff:ff:ff:ff:ff:ff, 00:25:00:ff:94:73}`)** with automatic step-down fallback (`Full -> Offchan 0x2011 -> Legacy 0x0011`) after `2` consecutive `kWmiScanEvStartFailed` events.
   - **Single-Packet STA Data Preemption**: `r10` triggered a `300 ms` busy hold on any single STA TX frame (`gDp.st.txFrames != gAwdlLastDpTx`), preempting `11/17` (`65%`) ROC windows under light background noise. Phase 3A raises the threshold to a genuine data burst (`txDelta >= 4 || rxDelta >= 12` per `1000 ms` window -> `150 ms` hold), extends default dwell to `150 ms`, and lowers assoc gap to `200 ms` while keeping `STA Scan` / `STA Join` / `< 50 ms` `awdlP2bQuiesce` preemption instantaneous.
   - **Per-ROC Mgmt-RX Diagnostics & Post-ROC RX Window**: `P2pRocEngine::onMgmtRx()` now records per-ROC counters (`rocMgmtAll`, `rocMgmtBeacon`, `rocMgmtProbe`, `rocMgmtAction`, `rocMgmtVendorAction`, `rocMgmtOther`, `rocMgmtCh[4]`, `lastActCat/Oui/Freq/Bytes`) strictly while `isRocActive()` so `r11` proves air reception cleanly, while classifying/forwarding matching Apple `00:17:F2` frames across `isActive()` (closing the post-ROC / home-channel capture gap without touching STA/BA/scan traffic).
   - **BLE Continuity `0x05` Wake**: Adjacent Apple peers burst `00:17:F2` PSF/MIF frames when Share Sheet opens (`ContinuityType::AirDrop = 0x05`). Passive Ch 6/44/149 scanning alone misses short Share Sheet bursts without `piano_ble_airdrop_wake` steering `vdev 1` ROC.

### 9.2 Phase 3A Kernel Control Bridge (`com.unixnu.driver.PianoWifi.awdl`) & `__DATA` Constraints
- [`piano_wifi_awdl_phase3a.patch`](piano_wifi_awdl_phase3a.patch) stacks cleanly atop `phase2a` + `phase2b` without touching `WifiProfileFile.c` (preserving `204`'s `IOMallocData` `4096 B` `__DATA` fix).
- **Zero static buffer bloat**: `AwdlCtlBuffers` (`9,548 B`, holding `rxMsg[1664]`, `txMsg[1664]`, and 4 TX slots) is dynamically allocated via `IOMallocData()` in `awdlCtlRegister()`; static `__DATA`/`__bss` increase in `PianoWifi` is strictly `< 512 B`, **0 new KPIs**, **0 permanent `SYSCTL_*` macros**, **0 boot-arg bytes**, and **`kVirtualIfRole (96)` / `VIRTUAL_IF_CREATE (94)` remain `kErrUnsupported`** (no stub `awdl0`).
- Adding `mode=3` (`machdep.piano_wifi_awdl_p2b=3`, `user-bridge`) enables `PianoWifi.awdl` kernel control RX/TX multiplexing: validated `120+ B` `00:17:F2` Management Action frames and `aa:aa:03:00:17:f2:08:00` LLC/SNAP Data frames (`validateUserTxFrame()`). **Phase 3A vs 3B Scope Note**: Phase 3A routes userland TX via `WMI_MGMT_TX_SEND_CMDID (0x07008)` (`buildAwdlMgmtTx`); if `amss20.bin` rejects 802.11 Data frames on `0x07008` during `r11` live tests while admitting PSF/MIF Action frames cleanly, Phase 3B will add `WMI_OFFCHAN_DATA_TX_SEND_CMDID (0x07009)` / `WMI_PEER_CREATE` off-channel data path cleanly without changing the userland wire protocol.

### 9.3 Clean-Room Userland Stack (`piano_awdl_bridge` + `piano_ble_airdrop_wake`)
- **[`piano_awdl_bridge.cpp`](piano_awdl_bridge.cpp)** (built on [`awdl_owl_proto.h`](awdl_owl_proto.h)):
  - Connects `PF_SYSTEM`/`SYSPROTO_CONTROL` to `com.unixnu.driver.PianoWifi.awdl`, brings up real macOS `utun*` (`MTU 1484`, RFC 4291 EUI-64 `fe80::` from `vdev 1` `p2p_mac`), runs deterministic `OwlSession` master election + 16-slot social PSF/MIF + IPv6 <-> 802.11 LLC/SNAP `0x86dd` encapsulation, speaks `_airdrop._tcp.local` mDNS + HTTP `bplist00` + `070707` `cpio` `/Discover`, `/Ask`, `/Upload` (rejecting path traversal / `O_NOFOLLOW` safe writes), and accepts `BleWakePacket` (`PAWDLWK1`) over local UDP `127.0.0.1:48770` to issue `MSG_SET_ROC_CFG` channel steers. (Apple `sharingd` HTTPS TLS mutual-identity proxy stays decoupled in userland over `%utunN`.)
- **[`piano_ble_airdrop_wake.mm`](piano_ble_airdrop_wake.mm)** (reusing [`apple_continuity_tlv.h`](../ble-continuity/apple_continuity_tlv.h)):
  - Uses macOS `CoreBluetooth` (`CBCentralManager`) with a hard `<= 10%` passive scan duty cap (`200 ms on / 2000 ms off` = `9.09%`) over `PianoBluetooth` (`piano-bt=5`) to decode `0x004C` Continuity TLVs (`0x05` AirDrop, `0x0F` NearbyAction, `0x10` NearbyInfo) and trigger immediate `piano_awdl_bridge` ROC steers (`public CBPeripheralManager` blocks arbitrary `0x004C` outbound MSD; outbound Continuity `0x05` remains native/HCI).
- **`r11.1` On-Device Verification Sequence (after W1 builds/boots new KC + TrustCache)**:
  1. `sudo sysctl -w machdep.piano_wifi_awdl_p2b=1` -> confirm `awdl-p2b mon:` reaches `st=active`, `mrx=... (b=.../p=N(rq/rs)/a=.../v=...)` shows non-zero `a=` / `mon=raw/act/awdl/data`, `reinj=ok/dup` reinjects `en0` STA packets with `0%` ping loss, and `rx_vdev1 > 0` near active MacBook `awdl0`.
  2. `sudo sysctl -w machdep.piano_wifi_awdl_p2b=2` -> confirm `tx_acked == tx_sent` (`st=0`), emitted PSF carries `0x15` Version `0xa2/0x01` + `{chan, opclass}` ChannelSeq, and nearby Mac sees valid PSF frames without `reason=1` or legacy `0x10` rejection.
  3. `sudo sysctl -w machdep.piano_wifi_awdl_p2b=3`, run `sudo piano_awdl_bridge --bridge --receive /tmp/airdrop-inbox --duration-sec 30 > /tmp/bridge.log 2>&1` alongside `piano_ble_airdrop_wake --scan --duration-sec 30 > /tmp/ble.log 2>&1`, verify real-time flushed stdout (`status`, `rx`, `Apple 0x004C`, `Apple AirDrop 0x05`) and `bridge summary:` / `ble summary:` on exit, then `sudo sysctl -w machdep.piano_wifi_awdl_p2b=0` cleanly returns both `vdev 1` and `vdev 2` to off in `< 45 ms`.

---

## 10. `r11.1` Action-RX Root-Cause Fix (`Monitor` VDEV + `kHttErrDst`/`SW2WBM`), AWDL Wire Fixes & Stdio Flush Fix

### 10.1 Root-Cause Forensics: Why `r11` Got `mrx=453 (b=399/p=54/a=0/v=0)` & Upstream GitHub Evidence
`v13.21-r11-120hz` (`local/telemetry/r11-live/track_b_phase3a.log`) proved 100% TX completion (`tx=57/57/0`, `0` `"level 7: frame 1/2"` crosstalk) and full Beacon/ProbeResp ROC RX (`453` frames across Ch 6/44/149), yet `a=0/v=0` even with an adjacent MacBook running `awdl0: status: active`:

1. **Firmware Drops Foreign-BSSID (`MO`) Action/Data Frames From `WMI_MGMT_RX_EVENTID`**:
   - Per `torvalds/linux` `ath12k` (`dp_rx.c`, `dp_htt.h`, `wifi7/dp_mon.c`, `wifi7/hal_wcn7850.c`) and `zus12873/Ath12kWifi` (`tools/patches/ath12k-awdl-monitor-vdev.patch`, `ath12k-awdl-mon-diag.patch`), WCN7850/WCN7860 (`promisc=0`) only delivers Beacons/ProbeResps/own-BSSID management frames on `WMI_MGMT_RX_EVENTID (0x07001)` during `P2P_DEVICE` ROC scans (`WMI_START_SCAN_CMDID`).
   - Foreign-BSSID (`00:25:00:ff:94:73`) Public/Vendor Action frames and AWDL Data frames are classified by hardware as **`MO` (Monitor Other)** and only DMA into `HTT_RXDMA_NON_MONITOR_DEST_RING` (`ring_id=7`, already planned in `WifiHtt.h` as `gHtt.ring[kHttErrDst]`) when **BOTH**:
     - A standalone `WMI_VDEV_TYPE_MONITOR (4)` VDEV (`vdev 2`, `subtype=0`) is created, started (trying `staFreq`, falling back once to `5745 MHz` if DFS Ch 52 rejects it), and brought `UP`; AND
     - `HTT_H2T_MSG_TYPE_RX_RING_SELECTION_CFG (0x0c)` configures **both** `HTT_RXDMA_HOST_BUF_RING (0)` and `HTT_RXDMA_MONITOR_STATUS_RING (1)` (`conf_len_mgmt=7`, `conf_len_data=7`, `flags1 = 0x7e00` `FP|MD|MO ACTION|ACTION_NOACK`, `flags3 = 0x00900000` `MO MCAST|UCAST` only — **never** `MD` data so AP->STA traffic isn't hijacked unnecessarily, plus `MON_STATUS` TLVs `0x1f01` & `info3 = 0x3` packet TLV offset `1`).

2. **Monitor-Active `en0` Coexistence (`SW2WBM_RELEASE_RING` + Reinjection/Dedup + Refill Recycle)**:
   - While `WMI_VDEV_TYPE_MONITOR` is `UP`, WCN7860 also routes some `en0` STA Ethernet MSDUs (`decap=2`) and errored MPDUs through `kHttErrDst` (`hal_reo_entrance_ring`, consuming `dp.linkVa` MSDU link descriptors from `WBM_IDLE_LINK`).
   - [`piano_wifi_awdl_phase3a_r11_1.patch`](piano_wifi_awdl_phase3a_r11_1.patch) (stacked cleanly atop [`piano_wifi_awdl_phase3a.patch`](piano_wifi_awdl_phase3a.patch)):
     - Adds `HttRx::errDstOwned` in `WifiHtt.h` so `httTurn()` stops discarding `kHttErrDst` entries while Monitor VDEV owns them.
     - Plans/programs `SW2WBM_RELEASE_RING` (`R0 = 0x00a3437c`, `R2 = 0x00a37010`, `entry_words = 8`, action `0x44` = `SRC_SW(4) | PUT_IN_IDLE(0)<<3 | MSDU_LINK(1)<<6`) inside heap-allocated `AwdlCtlBuffers` (`0 B` static `__DATA` delta).
     - Implements `MonitorVdevEngine` + `drainMonitorErrDst()` + `ReinjectDedup` (64 slots, `250 ms` `(peerId, tid, mpduSeq)` window) in `WifiAwdlP2b.h` & `PianoWifi.cpp`:
       - `decap=2` (`Ethernet`) frames -> unicast dedup -> reinjected into `level8Deliver()`.
       - `decap=0/1` (`Raw`/`NativeWifi`) frames without FCS error (`4 B` FCS stripped when `Raw`) -> forwarded to `P2pRocEngine::onMgmtRx(..., kMonRxFlag)` -> classified & pushed over `PianoWifi.awdl` kctl to `piano_awdl_bridge` / `utun*`.
       - Every consumed refill buffer returns via `httRefillPost()` and every MSDU link descriptor returns via `sw2wbmReturnLinkDesc()`.
     - Adds ProbeReq (`0x40`) / ProbeResp (`0x50`) split (`p=N(rq/rs)`), monitor counters (`mon=raw/act/awdl/data` and `awdl-p2b mon: ...`), and restores stock HTT `0x0c` + tears down `vdev 2` cleanly within `< 45 ms` quiesce.

### 10.2 Upstream-Verified AWDL Wire Protocol Fixes (`awdl_owl_proto.h`, `WifiAwdlP2b.h`)
- **Version TLV (`0x15`)**: Updated from `{3, 4}` (`0x34`) / `kDevClassMacOs=2` to **`0xa2` (`major=10, minor=2`) + `devclass=1` (`macOS`)**, eliminating macOS `26C5035r` `isLegacyPeerNotRoutable` drops (`<= 0x1f` requires `0x199a us` sync) and aligning `AwdlDeviceClass` with `seemoo-lab/owl` (`AWDL_DEVCLASS_MACOS = 1, IOS = 2, TVOS = 8`).
- **ChannelSeq (`0x12`, `enc=3` opclass)**: Fixed wire entry byte order to **`{channel, opclass}`** (previously swapped as `{opclass, channel}`), updated UNII-3 Ch 149 opclass from `124` to **`125`**, and added `sanitizeChannelSeqSlot0()` to guarantee `slot 0 != 0` (`IO80211AWDLPeer::updateAwdlChanSeq` `reason=1` prevention).

### 10.3 Bug #2 Fix: Real-Time Redirected Stdio Flushing & Clean `SIGALRM`/Duration Exit
- Fixed empty `0`-byte redirected capture logs under `alarm <N>` (`RC=142`) in both [`piano_awdl_bridge.cpp`](piano_awdl_bridge.cpp) and [`piano_ble_airdrop_wake.mm`](piano_ble_airdrop_wake.mm):
  - `std::setvbuf(stdout, nullptr, _IOLBF, 0); std::setvbuf(stderr, nullptr, _IOLBF, 0);` at process start.
  - Replaced `signal()` with `sigaction` (`sa_flags = 0`, no `SA_RESTART`) for `SIGINT`, `SIGTERM`, and `SIGALRM`, plus new `--duration-sec <N>` clean self-termination flag.
  - Explicit `std::fflush(stdout)` / `std::fflush(stderr)` after startup banners, every `status`/`rx`/`tx_comp`/`ble-wake`/`ble state:`/`Apple AirDrop 0x05`/`Apple 0x004C` line, and guaranteed exit summaries (`bridge summary:` and `ble summary:`).

### 10.4 Upstream GitHub Verification Matrix (Zero Guesswork Policy)

| GitHub Repo | Verified Files & Symbols | Verified Technical Fact |
|---|---|---|
| `torvalds/linux` (`master`) | `drivers/net/wireless/ath/ath12k/wmi.h:4811,4815`; `mac.c:1347-1412` (`ath12k_mac_monitor_vdev_start`) | `WMI_VDEV_TYPE_MONITOR = 4`, `WMI_VDEV_SUBTYPE_NONE = 0`, HT20 start + `VDEV_UP` sequence |
| `torvalds/linux` (`master`) | `drivers/net/wireless/ath/ath12k/dp_htt.h:82-89,434-445,517-522,567-570,739-745,785-805`; `dp_htt.c:722-777,985-1095` | `struct htt_rx_ring_selection_cfg_cmd` word layout (`info2`=word 11, `info3`=word 16), `HOST_BUF(0)`/`MON_STATUS(1)`/`NON_MON_DST(7)`, `ACTION` `0x7e00`, `MO_DATA` `0x00900000`, `MON_STATUS` TLVs `0x1f01`, `DMA_LEN=7`, `PKT_TLV_OFFSET=1` |
| `torvalds/linux` (`master`) | `wifi7/hal_qcc2072.c:40,438`; `wifi7/hal_wcn7850.c:117-124,716-720`; `wifi7/hal.h:39,232`; `hal.h:990,1014,1266` | QCC2072 `SW2WBM_RELEASE_RING` `R0=0x00a3437c`, `R2=0x00a37010`, `WBM_REL_SRC_SW=4`, `PUT_IN_IDLE=0`, `DESC_TYPE_MSDU_LINK=1` -> `0x44` |
| `torvalds/linux` (`master`) | `wifi7/hal_desc.h:527-531,874-901,916-933,1709-1749`; `hal.h:411-423`; `wifi7/hal_rx.c:487-520`; `wifi7/dp_mon.c:2645-2860` | `hal_reo_entrance_ring` (`+24` `info1`: `pushReason 1:0`, `rxdmaErr 6:2`, `mpduSeq 30:19`), `hal_rx_msdu_link` (`+4` next link, `+32 + m*16` MSDUs), `RXDMA_ECODE` drop codes `{0, 1, 13}`, `ath12k_wifi7_dp_rx_mon_mpdu_pop` |
| `zus12873/Ath12kWifi` (`feat/awdl-airdrop-wifi-perf`) | `tools/patches/ath12k-awdl-monitor-vdev.patch`; `ath12k-awdl-mon-diag.patch`; `ath12k-awdl-reinject-dedup-and-mon-drain.patch`; `include/nw_awdl_proto.h:58,63`; `src/nw_awdl_proto.c:66,749-753,1293-1295,1456` | Monitor VDEV required for WCN7850 MO Action/Data DMA; `MO` vs `MD` filter safety for `en0`; 64-slot `250 ms` `(peer_id, tid, seq_ctrl)` reinject dedup; `0xa2/0x01`, UNII-3 `opclass=125`, `{chan, opclass}` |
| `zus12873/unixnu-huanmeng` (`main`) | `docs/issues/2026-12-05-awdl-af-parse-error-reason1.md`; `docs/superpowers/plans/2026-12-05-airdrop-awdl-presence-plan.md`; `docs/superpowers/plans/2026-12-03-ath12k-awdl0-airdrop-plan.md:41,80-101,146-150` | `26C5035r` `IO80211AWDLPeer::updateAwdlChanSeq` `slot 0 == 0` -> `-3`/`reason=1`; `isLegacyPeerNotRoutable` `<= 0x1f` vs Mac `0xa2`; `wifip2pd` / `airportd` (`proc=wifip2pd intf=(null)`, `"because there is no Wi-Fi"`): `PianoWifi80211` 仅注册 `IO80211InterfaceRole=Infrastructure` 且 `NativeSandboxGrantProcess` 不含 `wifip2pd`、无 `IO80211P2PInterface`/`IO80211VirtualInterfaceRole=AWDL`、`GET 96`/`SET 94` 维持 `EOPNOTSUPP`——Track 3A 刻意保持关闭，以防 `wifip2pd` 30 s 休眠超时（`UniXNU#328`）和 Bonjour 流量黑洞，待空口 RX/TX 与 `< 50 ms` sleep-ack 实测通过后再解锁 Track 3B |
| `seemoo-lab/owl` (`master`) | `src/version.h:35-38`, `src/version.c`, `src/tx.c:286-295`, `src/channel.h:25-53` | `AWDL_DEVCLASS_MACOS=1`, `IOS=2`, `TVOS=8`; `awdl_chan.opclass` `{chan_num, opclass}` byte order |
| `seemoo-lab/opendrop` (`master`) | `opendrop/client.py:69,133-218`; `opendrop/server.py:79-81,165,224,245,325-329` | `_airdrop._tcp.local.` mDNS browse/register，`send_discover`/`handle_discover` (`/Discover`), `send_ask`/`handle_ask` (`/Ask`), `send_upload`/`handle_upload` (`/Upload`) |
| `OpenIntelWireless/itlwm` (`master`) | `AirportItlwm/AirportSTAIOCTL.cpp:144-148,1454-1502`; `AirportItlwm/AirportVirtualIOCTL.cpp:62-117`; `AirportItlwm/AirportAWDL.cpp:14-40` | `APPLE80211_IOC_VIRTUAL_IF_CREATE (94)` / `setVIRTUAL_IF_CREATE` 为 `APPLE80211_VIF_AWDL` / `P2P_DEVICE` / `P2P_GO` 实例化 `IO80211P2PInterface`，以及 `APPLE80211_IOC_AWDL_*` IOCTL 契约（印证 Track 3A `utun*` 桥必须坚持无假 `awdl0`） |

---

## 11. `r11.2` Userland Bring-Up Fixes: OpenDrop Port Fallback, Link-Local `utun` Bind, Peer Discovery & CoreBluetooth TCC

### 11.1 `v13.21-r11.1` Live Validation & Remaining Userland Blockers (`local/telemetry/r11.1-live/track_b_phase3a.log`)
`v13.21-r11.1-120hz` proved the `PianoWifi` kernel path end-to-end (`rx_vdev1=171` Apple Action/Data frames from peer `76:f0:5d:**:**:**`, `tx=26/26/0`, `reinj=1230/0`, `sw2wbm=127/5730`, `21.09 ms` teardown, `0.0%` `en0` ping loss, zero crashes), requiring **zero kernel changes** for `r11.2`. Two userland issues blocked end-to-end `piano_awdl_bridge` / `piano_ble_airdrop_wake` live execution:
1. **`OpenDrop listen failed: Address already in use` (`BRC=1`)**: `sharingd[1102]` already binds wildcard `*:8770` (`TCP *:8770 (LISTEN)`), while `piano_awdl_bridge.cpp` opened its `utun*` only after receiving `kMsgStatus` inside the poll loop and blindly bound `in6addr_any` (`::`) port `8770`, hitting `EADDRINUSE` (`in6_pcbbind`, `apple-oss-distributions/xnu` `bsd/netinet6/in6_pcb.c:398-474`) before ever entering the bridge/peer-discovery loop.
2. **`ble state: Unauthorized` (`piano_ble_airdrop_wake`)**: Raw CLI binary lacked an embedded `__TEXT,__info_plist` (`CFBundleIdentifier` + `NSBluetoothAlwaysUsageDescription`) and ran from a headless root/SSH/serial shell without GUI session `kTCCServiceBluetoothAlways` attribution.

### 11.2 Upstream-Verified Userland Fixes (`piano_awdl_bridge.cpp`, `piano_ble_airdrop_wake.mm`, `piano_ble_airdrop_wake_Info.plist`, `build_userland.sh`)
1. **Early `utun` Setup, Specific Link-Local Bind & Automatic Ephemeral Port Fallback + mDNS SRV Sync (`piano_awdl_bridge.cpp`)**:
   - `UtunDevice::openAndConfigure()` passes `IN6_IFF_NODAD` (`bsd/netinet6/in6_var.h:464`, with `EINVAL -> 0` fallback) to `SIOCAIFADDR_IN6` so `fe80::...%utunN` is immediately bindable without `IN6_IFF_TENTATIVE` (`IN6_IFF_NOTREADY -> EADDRNOTAVAIL`, `in6_pcb.c:291-300`).
   - `runLive()` polls up to `1000 ms` for the initial `kMsgStatus` (`p2p_mac`), configures `utun*` first, logs `utun=<name> ll=<fe80::...>%<name> scope=<idx> mtu=1484` immediately (`fflush`), and then binds `OpenDropServer` specifically to `fe80::...%utunN` (`sin6_scope_id = if_nametoindex(utun)`, `IPV6_V6ONLY=1`, `SO_REUSEADDR`, `SO_REUSEPORT`).
   - Following `seemoo-lab/opendrop` (`opendrop/server.py:97-104`, `opendrop/config.py:60`), if `bind()` returns `EADDRINUSE` and `--strict-port` is not set, `OpenDropServer` automatically retries ephemeral port `0` on the same address/scope, logs `OpenDrop port <req> busy (sharingd?); bound ephemeral port <actual>`, and encodes `<actual>` in outbound `_airdrop._tcp.local.` mDNS SRV records (`buildAirDropMdnsIpv6UdpPacket()`, announced over `utun`/AWDL every `4 s`).
   - **Peer Table Observability (`OwlPeer` / `OwlSession`)**: Decodes `kTlvVersion (0x15)` (`seemoo-lab/owl` `src/version.h:33-37`, `src/rx.c:196-206`) and incoming IPv6 UDP `5353` mDNS records (`tryExtractAirDropMdnsFromIpv6()`), keeps discovered peers in `peers_` across the 10 s election expiration window, immediately logs `peer discovered:` on first frame plus rate-limited 5 s `peer status:` / `peer mDNS:` updates, and prints per-peer `peer summary[i]:` rows before exit.
2. **Embedded `__TEXT,__info_plist`, `CBManager.authorization` Diagnostics & GUI `.app` TCC Flow**:
   - Added [`piano_ble_airdrop_wake_Info.plist`](piano_ble_airdrop_wake_Info.plist) (`CFBundleIdentifier = com.unixnu.piano.ble.airdrop.wake`, `NSBluetoothAlwaysUsageDescription`, `NSBluetoothPeripheralUsageDescription`) embedded via `-Wl,-sectcreate,__TEXT,__info_plist,...` (supported natively by macOS `ld` and LLVM `ld64.lld` `OPT_sectcreate` at `llvm/llvm-project` `lld/MachO/Driver.cpp:2557-2564`).
   - [`piano_ble_airdrop_wake.mm`](piano_ble_airdrop_wake.mm) inspects `[NSBundle mainBundle].infoDictionary` (`--verify-plist` / `bt_plist=0|1`) and `CBManager.authorization` (`hbldh/bleak` `CentralManagerDelegate.py:235-247`; macOS SDK `CoreBluetooth/CBManager.h:62-86`), printing actionable `ble tcc hint:` guidance when `CBManagerStateUnauthorized` while preserving `RC=0` on `--scan` and flushed `ble summary:`.
   - Added [`build_userland.sh`](build_userland.sh) supporting `--host` (macOS `ASan+UBSan` + self-tests + `plutil -lint` + `otool -P`), `piano-debian` `darwin-a830-cxx` 4K-signed binaries, and `--make-app-bundle` (`PianoBleAirDropWake.app`) for GUI session execution via `launchctl asuser 501 sudo -u piano open /Applications/PianoBleAirDropWake.app` when granting `kTCCServiceBluetoothAlways` interactively on-device.

| Upstream Repo / Source | Verified File & Symbols | Verified Technical Basis |
|---|---|---|
| `seemoo-lab/opendrop` (`master`) | `opendrop/server.py:47-104`; `opendrop/config.py:60` | Dynamic `ServiceInfo` `_airdrop._tcp.local.` SRV `port` announcement + port-conflict fallback (`EADDRINUSE` / default `8771` avoiding `sharingd` `8770`) |
| `apple-oss-distributions/xnu` (`main`) | `bsd/netinet6/in6_pcb.c:188-210,258-260,274-300,398-474`; `in6_var.h:815,821,838`; `if_utun.c:1967-1973` | Wildcard `::` vs specific `fe80::%utunN` (`sin6_scope_id`) `in6_pcbbind` rules, `SO_REUSEPORT`, `IN6_IFF_NODAD` avoiding `IN6_IFF_NOTREADY` `EADDRNOTAVAIL` |
| `seemoo-lab/owl` (`master`) | `src/peers.h:38-52`; `src/peers.c:145-168`; `src/rx.c:196-231`; `src/version.h:33-37`; `src/version.c:45-56` | `awdl_handle_version_tlv`, `awdl_devclass_to_str` (`macOS=1, iOS=2, tvOS=8`), peer table fields & diagnostics |
| `hbldh/bleak` (`develop`) + macOS SDK | `CentralManagerDelegate.py:23-34,229-248`; `CoreBluetooth/CBManager.h:62-86` | `CBManager.authorization` (`0..3`) inspection upon `CBManagerStateUnauthorized` |
| `llvm/llvm-project` (`main`) | `lld/MachO/Driver.cpp:2557-2564` | `ld64.lld` `OPT_sectcreate` native `__TEXT,__info_plist` section embedding for cross-compiled CLI tools |
