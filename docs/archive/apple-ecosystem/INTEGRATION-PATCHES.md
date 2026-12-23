# Integration Patches, Signing Checksums & Live Tablet Runbook (`M1–M3` -> `v13.20-erhai-r3-120hz`)

> **Target**: Main Control Plane Thread (`cca1ddcf-7836-4496-9b7b-a05ab0df3be1`) `v13.20-erhai-r3-120hz` build & live `COM5` verification.  
> **Sole External Reference**: [`yzddmr6/onepluspad-2pro-macos`](https://github.com/yzddmr6/onepluspad-2pro-macos) (`erhai v0.7.1`, commit `70bcdae`). Zero external `UniXNU-xiaomipad8pro` upstream commits are cited or used.  
> **Environment Note (`v13.20-erhai-r3` Landed + Post-`r3` Debian Re-Verification Complete)**: Main Control Plane landed all 3 M3 patches + `piano_wifi_awdl_prep.patch` + v1 live probes into **`v13.20-erhai-r3-120hz`** (`boot-piano-macos-v13.20-erhai-r3-120hz.img`, `224698368 B`, `sha256=1c0efcacebbc0827c56516335c8372f77b907a6601cdb74450290d7ac58f6e1f`). Following live `r3` telemetry triage, all v2 probe fixes, the `$XNU/security/mac_process.c` line-73 patch alignment (`git apply -R --check` `RC=0`), rebuilt `arm64e` `piano-continuity-probe` (new CDHash `966048c30034c8f3dbe202160cd38cb71ed95b32`), M3b `soft_aks_p256_host` (`120/120 checks PASS`), and **45/45 Windows <-> Debian parity (`MISMATCHES=0`)** are verified on Debian `piano-debian` (`r4` ready).

---

## 1. M3 Integration Status (`v13.20-erhai-r3-120hz` Landed & Verified)

### 1.1 Bundled in `v13.20-erhai-r3-userland-bundle.tar.gz` (`COM5` Live Probes)
- `v13.20-erhai-r3-userland-bundle.tar.gz` (`18100028 B`, `sha256=c05d70aada9aec7f436fd620655e0e60e18464b11ec68398416157d996cdbcc3`, `stage_v1320_r2.sh` `0fc42935...`) staged `r3` probes:
  - `non-sep-daemons/tablet_nonsep_octagon_probe.pl` (v1 in `r3`: `9240fa4b...`; **post-`r3` v2 fix for `r4`**: `2895dca4...`, Windows + Debian `perl -cw` PASS)
  - `homekit-vfs-necp/tablet_homeapp_diag_and_fix.pl` (`db03eae8...`, `perl -cw` PASS; checks `security.mac.piano_ck_sandbox_allow`)
  - `icloud-keystore/tablet_iservices_diag.pl` (v1 in `r3`: `3c1227a7...`; **post-`r3` v2 fix for `r4`**: `fbd93980...`, Windows + Debian `perl -cw` PASS)
- Also verified (`r3` baseline + `r4`-ready v2 rebuild): `ble-continuity/tablet_ble_continuity_diag.pl` (`fcdb3d7e...`) and Debian-built `~/piano-macos-build/apple-ecosystem/wifi-p2p-awdl/piano-continuity-probe` (v1 `r3`: `54128 B`, CDHash `5b749d7cdf59f18901195ab6a492a56060b0738b`; **v2 rebuilt & 4K-signed on Debian**: `70688 B`, `sha256=7634421a16bf7d80dd4d82fadc1cae65842aac55b24eb10587ccc50d9bea010f`, **NEW CDHash `966048c30034c8f3dbe202160cd38cb71ed95b32`**, `pages=13`, ASan+UBSan `--self-test` PASS).

### 1.1a Live `v13.20-erhai-r3-120hz` Hardware Telemetry & Post-`r3` Probe Fixes (`r4` Ready)
- **Verified Live Hardware Outcomes (`local/telemetry/v13.20-erhai-r3/`)**:
  - **MACF / Kernel / FairPlay / Identity sysctls & IORegistry**: `security.mac.piano_ck_sandbox_allow = 1`, `kern.hv_vmm_present = 0`, `machdep.piano_aks_auth = 1`, `machdep.piano_fairplay_diag: aes_reg=1 completed=15 fp_0x899=0 fp_0x89c=2 fp_0x89d=0 fp_total=2 nonce_0x8a4=10 unsup=1 last_unsup=0x7d1`; `IOPlatformExpertDevice`: `model=Mac17,11`, `hw.target=K114cAP`, `IOPlatformSerialNumber=<YOUR_SERIAL>`, `mlb-serial-number=<"<YOUR_MLB>">`, `IOPlatformUUID=<YOUR_PLATFORM_UUID>`; `IODeviceTree`: `/chosen/{unique-chip-id=<01004841594e5547>, mac-address-wifi0=<020000000001>, mac-address-bluetooth0=<YOUR_BT_MAC>, nvram-raw=<00000000>}`, `/product/{udid-version=<02000000>, vmm-present=<00000000>}`.
  - **`'NVV3'` 65536 B NVRAM & SoftAKS**: `IONVRAMV3Handler` booted with zero panic (`nvram` returned `4D1EDE05-...:MLB = <YOUR_MLB>`, `ROM = <YOUR_WIFI_MAC_BYTES>`). `AppleKeyStore` (`com.unixnu.driver.ARMPlatformStandIn`, `KeyOperationsAvailable=Yes`): `AksOpenedEco=9`, `AksOpenedUserSecd=1`, `AksOpenedAuth=1`, `AksOpenedSys=6`, `AksOpenedUi=4`, `AksOpenedSeToken=0`, `AksRefused=124`.
  - **HomeKit / mDNS / `r3` Caveats**: `sandbox_willowd_deny=0`, `cloudkit_code_513=0`, `opendir_invalid=0`, `cloudd_26275=0`, `volfs_enoent=0`, `kernel_nullfs_ok=1`; `dns-sd -B _hap._tcp` saw 4 local bridges; `piano-continuity-probe` saw 2 `_companion-link._tcp` peers. Residual `r3` boot-arg `piano-gpu-idle=2 piano-gpu-idle-ddr=8` blocked GUI login (`PianoA830` `S10 DCVS 0xe00002c2`, explaining `user/501/com.apple.homed state=not-found` and `secd` `Code=4099`), and Main Thread cleared `/Library/Preferences/SystemConfiguration/NetworkInterfaces.plist` to restore `en0` in `r4`.
- **Post-`r3` Probe v2 Fixes (verified on Debian, ready for `v13.20-erhai-r4`)**:
  - `icloud-keystore/tablet_iservices_diag.pl` (`16145` B, `sha256=fbd93980...`, Windows + Debian `perl -cw` `syntax OK`): switched to `-rc AppleKeyStore`, displays `AksOpenedSeToken` + checks `KeyOperationsAvailable`/`AksOpenedUserSecd`, parses `machdep.piano_fairplay_diag`, reads `/product/udid-version` (`<02000000>` -> `2`, `/chosen` fallback), accepts `mlb-serial-number=<"...">` + queries NVRAM `MLB`/`ROM`, uses `-rc IOEthernetInterface` per-block `en0`/`en1..en9` detection.
  - `non-sep-daemons/tablet_nonsep_octagon_probe.pl` (`11965` B, `sha256=2895dca4...`, Windows + Debian `perl -cw` `syntax OK`): added `security.mac.piano_ck_sandbox_allow`, added `-r` to `IODeviceTree:/{chosen,product}` queries (dropping 85 KB root dump), checks multi-path `otctl`, fixed JXA `kSecAttrKeyTypeECSECPrimeRandom` typo + added `cfToObj`/`secConst`/`setKV` nil-guard eliminating `-2700`.
  - `wifi-p2p-awdl/piano_continuity_probe.c` (`25356` B, `sha256=2d0d9039...`): added Pass 2 Ethernet-backed Wi-Fi fallback (`0x100020` `PianoWifiEthernet`) + `wifi_transport` (`IEEE80211`/`ETHER-BACKED`/`NONE`) reporting & extended `run_self_test()`. Rebuilt on Debian: `piano_continuity_probe_host --self-test: ALL TESTS PASSED` (`e629e2a8...`) and `arm64e` `piano-continuity-probe` (`70688 B`, `7634421a...`, **NEW CDHash `966048c30034c8f3dbe202160cd38cb71ed95b32`**, `/tmp/` TrustCache append `18 -> 19 modules` PASS).

### 1.1b Live `v13.20-erhai-r4-120hz` Desktop Telemetry RCA & `r5` Verified Package (`Debian Parity & Host Gates Verified`)
- **Verified Live `r4` Desktop Outcomes (`local/telemetry/v13.20-erhai-r4/`)**:
  - **Software Keychain & P-256**: `r4_nonsep_octagon_v2.log` confirmed `sw_ephem` (`create/copyPub/sign(71B)/verify`) and `sw_perm_keychain` (`+ secItemCopyMatching`) **PASS** in live UID 501 session (`WindowServer`/`Finder`/`Dock`/`homed(1180)`/`ctkd`/`secd`/`cloudd`).
  - **`r4_iservices_v2.log`**: `Summary: failures=0 warnings=1` — `NativeAESSoftwareKeysOnly=Yes`, `machdep.piano_fairplay_diag` (`fp_0x899=1 fp_0x89c=2 nonce_0x8a4=10`), `AppleKeyStore KeyOperationsAvailable=Yes` (`AksOpenedEco=21 AksOpenedUserSecd=1`), `/product/udid-version=2`, `<YOUR_SERIAL>`, `MLB`, `ROM` all **`[PASS]`**. Only warning: Wi-Fi (`02:00:00:00:00:01`) mapped to `en1` because `preferences.plist` still holds old `en0`.
- **Root Cause & `r5` Fixes Verified on Debian (`PARITY_CHECKED=45 MISMATCHES=0`)**:
  1. **`AKSError=-536870201` (`0xe00002c7`) & `AksOpenedSeToken=0`**: `com4_postboot.log:2999,3001,4120` proved macOS 27.3 routes `<sepk:*>` `SecKeyCreateRandomKey` through `ctkd` (`pid=956/959/1088`, all `keys=1`), which was trapped in `isEcosystemServiceProcess("ctkd")` -> `readOnlyState=true` -> `kAksUnsupported`. Contract updated in `non_sep_branch_model.h` + `non_sep_branch_host.cpp` (`ctkd`/`setoken` + `kt=5 pkaP256` + `admin=1 keys=0` refusal), verified on Debian via ASan+UBSan (`PASS non_sep_branch_host: 116 assertions across 5 suites (4 profiles + SoftAKS P-256 + Tier A/B)`, binary `2028744` B `d9604341ffcc013772f441fb4ee24b6bf0c3a2fd9c1f46833c2eccf3325249c8`), paired with the 4-point `$SRC/package/ARMPlatformStandIn/KeyStoreStandIn.cpp` blueprint in `non-sep-daemons/NON-SEP-DAEMON-AUDIT.md` Section 7 (`non_sep_branch_m3.patch` carries the `r3`/`r4` diff; Main Thread owns `$SRC` live `r5` patch integration).
  2. **`Sandbox: homed(1180) deny(1) process-info-listpids` & CloudKit `Code=513`**: Upgraded `homekit-vfs-necp/xnu_macf_homed_sandbox_m3.patch` (`15289` B, `ec0ecb9b6569e3881bdf0c0e206bd35b64d4579dc8403dce1a2bcf83e4f84935`, `git apply --stat` `0`, `4 files changed, 332 insertions(+), 4 deletions(-)`) to a **pre-filter** (`__improbable(!piano_ck_sandbox_allow)` fast path + `continue` before `Sandbox`'s `mpo_proc_check_proc_info` & `mpo_vnode_check_{create,open}`) and widened `mac_vnode_check_open` from `O_CREAT` to `(O_CREAT | FWRITE)`. Clarified that `cloudkit_code_513=1` in `r4_homeapp_diag.log:324` was genuine (`log show` `/account info cache.*Code=513/i`, NOT `dmesg` `dbv=513`) masked by `nesessionmanager` Clash output. `homekit_cache_policy_host` verified on Debian (`PASS: homekit_cache_policy_host (6/6 suites, 0 failures)`).
  3. **Live Probes & `piano-continuity-probe` Verified on Debian**: `tablet_nonsep_octagon_probe.pl` v3 (`12348` B, `c3535a21...`), `tablet_homeapp_diag_and_fix.pl` v2 (`16321` B, `fc544a5c...`), `tablet_iservices_diag.pl` (`16145` B, `fbd93980...`), and `tablet_ble_continuity_diag.pl` (`5940` B, `fcdb3d7e...`) all passed Debian `perl -cw` (`syntax OK`). `piano-continuity-probe` (`70688` B, `7634421a...`) passed `sign_macho_4k.py --verify` (`cdhash=966048c30034c8f3dbe202160cd38cb71ed95b32`, `pages=13`), and `piano_continuity_probe_host --self-test` returned `piano_continuity_probe --self-test: ALL TESTS PASSED`.
  4. **Control-Plane Notes**: `secd[1542]` `CKError 4099` is a separate non-user `secd` (UID 501 `user/501/com.apple.secd` is pid `1005`); `cloudd[1071]` `Code=2011` and `akd` SRP `Code=2` reflect stale pre-`DRID v2` tokens while `preferences.plist` still holds `en0`.

### 1.1c Live `v13.20-erhai-r5-120hz` Hardware Verification, GitHub-Verified `oskc2` Verdict & `r6` Readiness (`Windows r6 Updated; Sync on Next Debian Window`)
- **Verified Windows `v13.20-erhai-r5` Release Artifacts (`out/releases/v13.20-erhai-r5/` + Main Thread TrustCache)**:
  - `boot-piano-macos-v13.20-erhai-r5-120hz.img` (`224698368` B, `sha256=d24a5999a6759a22a2d427611cc7dac8943770799a0a3e234c9fc63d2523bfe2`)
  - `build-A-bundled.json` (`10867` B, `sha256=2344051c1403d9472c6bdf1ac472c1c8bf12c5947f8d9c448caec3a9ebb2a09c`)
  - `v13.20-erhai-r5-userland-bundle.tar.gz` (`18357351` B, `sha256=6c4e22be07e4bf93ea9fc1593d9a66f321bea0184e98dc1373581bbc86575837`; bundles `piano-continuity-probe`, all 4 `.pl` probes, and `stage_v1320_r5.sh`)
  - `kernel.macho.trustcache` (Main Thread reported `453824` B, `19 modules`, `7f3c191a...`, containing `piano-continuity-probe` CDHash `966048c30034c8f3dbe202160cd38cb71ed95b32`).
- **Verified Live `r5` Desktop Telemetry (`local/telemetry/v13.20-erhai-r5/`)**:
  - **`ctkd` SoftAKS + Live `op=oc` / `op=osgn`**: `AksOpenedSeToken = 3` (`ctkd` pids `1030`/`1038`/`1185`), `KeyOperationsAvailable = Yes`; `com4_boot.log:3465-4213` captured **`20+` live `op=oc`** (`bh=-3 in=132/91 out=245/163 rc=0x0`) and **`9` live `op=osgn`** (`bh=-3 in=340 out=72/73 rc=0x0`) succeeding end-to-end.
  - **Home.app / CloudKit Pre-Filter MACF**: `r5_homeapp_diag.log` & `r5_homed_sandbox.log` confirmed `sandbox_willowd_deny = 0`, `sandbox_listpids_deny = 0`, `cloudkit_code_513 = 0`, `opendir_invalid = 0`, `cloudd_26275 = 0`, `volfs_enoent = 0`, `kernel_nullfs_ok = 1`, `piano_ck_sandbox_allow = 1`, and **0** `homed deny`/`513`/`WebKit.GPU deny` log lines.
  - **`iServices v2` / Continuity / BLE**: `r5_iservices_v2.log` passed with `failures=0 warnings=1`; `r5_continuity_probe.log` reported `wifi_if=en1 wifi_transport=ETHER-BACKED wifi_mac_status=UNIQUE-UNICAST mdns_socket=1 bonjour_seen=19`; `r5_gpu_video_bt_net.log` confirmed `gngbtnv20.b2e` (`0x2e`), `piano-bt-h4-oversized = 0`, `backpressure = 0`, `ibs = 0`, plus `NetworkInterfaces.plist` holding a stale `Ethernet` `en0` (`0x025049414e01`) ahead of `IEEE80211` `en1` (`02:00:00:00:00:01`).
  - **Probes Diagnosed**: `r5_nonsep_octagon_v3.log:348-350` hit a false `"create":"FAIL: [object Ref]"` because unwritten `var errRef = Ref()` stayed a non-null `[object Ref]` wrapper in JXA (`isNilOrUndef(errRef[0]) == false`), not a kernel failure.
- **GitHub-Verified `op=oskc2` Verdict & `r6` Two-Track Plan (`alberrboyyy/J314-sep` + `TKLocalSEPSystemKey.m` + `apple-oss-distributions/Security`)**:
  - `op=oskc2` (`bh=-1 in=34 out=0 rc=0xe00002c7` at `com4_boot.log:3953-3956, 7383-7384`) is `aks_system_key_collection(skt, skg)` called in pairs (`skg=2` committed, retry `skg=3` proposed) from `+[TKLocalSEPSystemKey hasSystemKey:ACMHandle:]` (bitmask `0x4684`: `UIK/Haven/DAK/SDAK/DCIK`) solely to test hardware System Key presence (34 B exact DER: `SET{ o="oskc2", skt=<int>, skg=<int> }`). Returning `kAksUnsupported` (`0xe00002c7`) IS intended non-SEP macOS behavior (`hasSystemKey:` caches `-1`, returns `CryptoTokenKit code=-1`, and did NOT block subsequent `op=oc`/`osgn`). **Do NOT fake `oskc2 -> 0`**.
  - **`r6` Track A (Minimal — Recommended)**: Keep `oa`/`oska`/`oskc2`/`etk` -> `kAksUnsupported` (`0xe00002c7`), optionally add rate-limited (`<= 8` calls, `<= 64 B`) DER hex logging in `AppleKeyStore[setoken-err]` to confirm exact runtime `skt` (`2=UIK` vs `9=DAK`). **Track B (Optional M3b)**: Wire `soft_aks_crypto.h` non-attestation System Key ops (`oskgp`/`osks`/`osko`) + ECIES (`oece`/`oecd`/`oect`) + AES-256-GCM RefKey `kv=2` only if required by live apps.
- **`r6` Probe Updates & Safe `NetworkInterfaces.plist` `en0` Remediation (`Windows r6 Ready`)**:
  - `non-sep-daemons/tablet_nonsep_octagon_probe.pl` v4 (`14379` B, `sha256=85c68f4bb6dc54db7777455564d935b6088dee1c6506251363b1dda9643df0a6`, Windows `perl -cw` `syntax OK`, `JXA_CHECK_PASS len=6759 lines=183`): `refToObj()` NULL-Ref fix, non-fatal `SecKeyCopyKeyExchangeResult` ECDH check, `gui/$uid/com.apple.{identityservicesd,homed}` with `user/$uid` fallback, `ctkd` `LAContext` filter, and bounded `dmesg` `AppleKeyStore[` capture.
  - `icloud-keystore/tablet_iservices_diag.pl` v3 (`17288` B, `sha256=e5ef29e8cba6a797142f0d1784b7a11e057433c629d58ff69f4c38cb3f6c4972`, Windows `perl -cw` `syntax OK`): inspects `/Library/Preferences/SystemConfiguration/NetworkInterfaces.plist` via `plutil -p` for stale `en0` (`SCNetworkInterfaceType`/`IOMACAddress`) when `en0` is absent from `IOEthernetInterface`.
  - **Stale `en0` (`02:50:49:41:4e:01` `Ethernet`) `NetworkInterfaces.plist` Remediation** (see Section 1.1d `stage_v1320_r6.sh` snippet; preserves `preferences.plist` Wi-Fi SSIDs/proxies).

### 1.1d `v13.20-erhai-r6` Isolated Deliverables Ready on Windows (`Debian Offline`)
1. **HomeKit MACF v3 APFS Firmlink + `512 B` Path Filter (`homekit-vfs-necp/`)**:
   - `xnu_macf_homed_sandbox_m3.patch` (`15620` B, `sha256=f2809e56f9bfb9ada30950acf3d49442eb7b0b0c4b7b3b7926fb330638952dcf`, Windows `git apply --stat` `EXIT=0`, `4 files changed, 338 insertions(+), 4 deletions(-)`): strips single-pass optional `"/System/Volumes/Data"` strictly before `"/Users/"` and expands `char pathbuf[256]` -> `char pathbuf[512]` in `piano_ck_sandbox_should_allow_{create,open}` (`noinline`, `~576 B` frame <= `1024 B`) so `230 B` firmlinked parent + `255 B` `AccountInfoCache.archive` (`+NUL=256 B`) / `274 B` atomic temps succeed without `ENOSPC` / `Code=513`.
   - Mirrored in `homekit_vfs_necp_model.h` (`35681` B, `c3c41c3e...`) & `homekit_cache_policy_host.cpp` (`33743` B, `ee67e005...`, adding `TestPrecisionMacfR6FirmlinkAndLongPaths` `7/7 suites` — `Windows r6 Ready`, sync & Debian `clang++` + `git -C "$XNU" apply --check` queued for next Debian online window).
2. **`homed[2297]` `HMDMainDriver + 21044` Infinite Wait RCA (`HOMEAPP-VFS-NECP-DESIGN.md` §4)**:
   - GitHub framework verification (`EthanArbuckle/iPhone18-3_26.1_23B85_Restore :: HomeKitDaemon.framework/{HMDMainDriver.mm,HMDAppleAccountManager.mm,HomeKitDaemon.mm}`, `Spec-Only`) proves `deviceAccountSettled` finished cleanly (`Did account settle: YES error: (null)` in `1 ms`, `diag_9:21`) and **`op=oskc2` (`0xe00002c7`) is NOT the blocker** (never fake `oskc2 -> 0`).
   - `homed[2297]` blocks forever in `[[appleAccountManager currentDeviceSettled] waitForResult:... withTimeout:DBL_MAX]` (`HMDMainDriver.mm:1502`), which resolves only upon sign-out or `__createCurrentDevice()` (`[self isServiceActive]`, non-zero `APSConnection` `pushToken`, `[service hmd_preferredHandle]`). Correlates directly with `diag_9:17-19` `No handles on account` + `diag_7:90-114` `IDS: Incoming account disabled` + stale `en0` (`02:50:49:41:4e:01`).
3. **`wifi-p2p-awdl` Phase 2a Clean-Room Foundation (`WIFI-P2P-AWDL-DESIGN.md` §7, `awdl_owl_proto.h`, `wifi_p2p_awdl_host.cpp`)**:
   - Explicitly rejects air-less stub `awdl0` (breaks working `en0`/`en1` Bonjour `SupportsAWDLSolo` + risks `wifip2pd` 30 s sleep hangs).
   - Scopes `r6` minimal Phase 2a to: (a) `PianoNullEthernet` `chosenAddress()` + `NetworkInterfaces.plist` reset promoting `02:00:00:00:00:01` to `en0` (plus `PianoWifiEthernet` `IFCAP_SKYWALK` counters), (b) fixing `grant_airplay=0` under `sheng mode 0` while keeping `VIRTUAL_IF_ROLE`/`CREATE` returning `EOPNOTSUPP`, and (c) one-shot `WMI_SERVICE_READY`/`0x4022` `wmi_tlv_service` capability dump + passive `<= 256 B` stack `classifyMgmtRxAwdlFrame` on `kWmiEvtMgmtRx` (zero TX, zero second VDEV, zero `awdl0`).
4. **Copy-Ready `stage_v1320_r6.sh` `NetworkInterfaces.plist` Stale-`en0` Cleanup Snippet** (zero CLT stubs; preserves `preferences.plist`):
   ```sh
   NI_PLIST="/Library/Preferences/SystemConfiguration/NetworkInterfaces.plist"
   if [ -f "$NI_PLIST" ]; then
     cp -p "$NI_PLIST" "${NI_PLIST}.bak.v1320r6"
     if /usr/bin/plutil -p "$NI_PLIST" | grep -qiE '02504941[[:space:]]*4e01|02:50:49:41:4e:01'; then
       rm -f "$NI_PLIST"
       echo "[r6] Cleared stale 02:50:49:41:4e:01 en0 from NetworkInterfaces.plist (backup preserved; preferences.plist untouched)"
     fi
   fi
   ```
   *(Pair with `PianoNullEthernet.cpp` `chosenAddress()` from `piano_wifi_erhai_identity_skywalk.patch` Hunk 1 so re-created `NetworkInterfaces.plist` on next boot binds `IOBuiltin=Yes` Wi-Fi `02:00:00:00:00:01` cleanly to `en0`.)*

### 1.2 Landed in `v13.20-erhai-r3-120hz` & Debian-Verified M3 Patches

1. **Precision CloudKit / `homed` MACF Sandbox (`homekit-vfs-necp/xnu_macf_homed_sandbox_m3.patch`)** — **`LANDED IN r3 & VERIFIED`**
   ```sh
   git -C ~/piano-macos-build/Snapdragon8Elite-Hackintosh/out/k273/k27-tree/out/k27/xnu apply --check \
     ~/piano-macos-build/apple-ecosystem/homekit-vfs-necp/xnu_macf_homed_sandbox_m3.patch
   ```
   - Adds runtime `SYSCTL_INT security.mac.piano_ck_sandbox_allow` (default `1`, **0 boot-arg bytes**), surgically allowing `Sandbox` `EPERM` **only** for UID `>= 500` CloudKit dir/file creation (`/Users/<user>/Library/Caches/CloudKit/com.apple.<dir>/.../FrameworkCaches/CloudKit` for `homed`->`willowd`, `willowd`, `suggestd`, `donotdisturbd`, `findmydevice-us`/`findmydevice-user-agent`) and `homed` `PROC_INFO_CALL_LISTPIDS` (`target == PROC_NULL`). Never enables `mac-sandbox-permissive`.
   - **Compile feedback & XNU alignment verified**: Replaced `#include <sys/proc_info_private.h>` (whose transitive `EXPORT_HDRS/bsd/net/if_var_private.h:671` failed in XNU `security/` due to missing unexported `sys/mcache.h`) with `#ifndef PROC_INFO_CALL_LISTPIDS / #define PROC_INFO_CALL_LISTPIDS 0x1 / #endif` placed at line 73 immediately after `#include <sys/proc_internal.h>` matching live `$XNU/security/mac_process.c` (`git -C "$XNU" apply -R --check` **`EXIT=0`**).
   - **Gates passed in `r3`**: `kernel-k273-v13.20-erhai-r3-native.macho` (`24242808 B`, `sha256=011de8e38df459f26edcdcd9d13786b114b9bc438e50a55a2be1103beeab283b`), `kc27-layout.py` exit `0`, `_piano_ck_sandbox_allow` + `_sysctl__security_mac_piano_ck_sandbox_allow` present in final KC `.nm`, stack frames `mac_vfs.o=352 B` / `mac_process.o=208 B` / `mac_base.o=496 B` (`<= 1024 B`), `homekit_cache_policy_host` `6/6` ASan+UBSan PASS.

2. **Per-Unit `DRID v2` + `udid-version = 2` + `'NVV3'` + `/chosen/nvram-raw` (`platform-identity/adt_per_unit_identity_m3.patch` + `piano_identity_gen.py`)** — **`LANDED IN r3 & VERIFIED`**
   ```sh
   python3 tooling/adt/make-piano-adt.py <out.adt> --unique-chip-id <ECID> --identity-bin private/IDENTITY.BIN \
     --identity configs/k273-adt.toml \
     --root-volume-uuid 54F9EA64-FF63-466F-B480-8406EF108E21 --systemos-uuid 00000000-0000-0000-0000-000000000000 \
     --data --trust
   ```
   - Adds `"udid-version" = 2` to `configs/k273-adt.toml` and extends `tooling/adt/make-piano-adt.py` (`--identity-bin`, `--serial-number`, `--mlb`, `--wifi-mac`, `--nvram-v3`) to emit root `/serial-number`, root `/mlb-serial-number`, `/chosen/unique-chip-id`, `/chosen/mac-address-wifi0`, and `65536 B` `'NVV3'` NVRAM (`4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:{MLB,ROM}`) paired atomically with **`/chosen/nvram-raw = <u32 0>`** (required by `IONVRAMV3Handler.cpp:314-340` to avoid panic). Verified `ArmDTPlatform::excludeList()` already returns `"('options')"`. Note `ROOT_PIANOSYSTEM` single-volume builds require explicit `--root-volume-uuid` + `--systemos-uuid`.
   - **Gates passed in `r3`**: generated `$SRC/private/IDENTITY.BIN` (`sha256=0d442f64...`) & `piano-k27-v13.20-erhai-r3.adt` (`74704 B`, `sha256=8ad74b58...`), `142` non-M3 props 100% aligned, `identity_v2_nvram_host` `392,058` / `522,953` C11 `DarwinBundle.c` checks (`cross=byte-identical`), `piano_identity_host.py` `122` checks + ADT smoke + `check-syscfg.py` PASS.

3. **KeyStore P-256 (`sel=43` `kt=4`) — Choose Strictly ONE Option (`M3a` Landed in `r3` vs `M3b` Future Superset)**:
   - **Option M3a (Landed in `v13.20-erhai-r3`): `non-sep-daemons/non_sep_branch_m3.patch`** — **`LANDED IN r3 & VERIFIED`**
     - Admits `com.apple.setoken`/`com.apple.setok` (`kCapState | kCapRefKey`, `AksOpenedSeToken`) + freestanding NIST P-256 (`oc` compact 32B even-`Y` `"pub"`, RFC 6979 `osgn`, ECDH `ock`, `oskc`/`orwk`/`ovk`; `oa` -> `kAksUnsupported`).
     - **Gates passed in `r3`**: `run-keystore-host.sh` + `non_sep_branch_host` (`93` assertions/5 suites) + `OpenSSL 3.6.5` `8/8` PASS, `check-kext-imports.py` `382` imports `0 unresolved`, `KeyStoreStandIn.o` `MAX_STACK=816 B <= 2048 B`, `AksOpenedSeToken count: 1` verified in KC.
   - **Option M3b (Extended SoftAKS Superset): `icloud-keystore/{soft_aks_crypto.h, soft_aks_p256_host.cpp, SOFT-AKS-P256-SPEC.md}`** — **`HOST CRYPTO & SPEC VERIFIED (FUTURE KEXT UPGRADE OPTION)`**
     - Extends P-256 RefKey with AES-256-GCM AEAD, ECIES (`oece`/`oecd`/`oect`), `oskc2`/`oska`/`oskgp`/`osko`/`osks`, ECID-persistent RefKey v2 (`SAKS2` AAD), and `UKB2` v2 Persona (`sel=16,96,97,98,117`). Verified on Debian: `soft_aks_crypto.h` passed `quick_crypto_check` & `build-native-kext.py test_softaks` (`arm64e`), and `soft_aks_p256_host` (`7e0bb954...`, OpenSSL + ASan+UBSan) **`PASSED (AES-256-GCM=53, SHA/HMAC/X9.63=8, P-256/ECDH/ECDSA=53, ECIES/RefKeyV2/UKB2=6, total=120 checks)`**.

### 1.3 Wi-Fi Status in `v13.20-erhai-r3`
- **Landed in `r3`**: `wifi-p2p-awdl/piano_wifi_awdl_prep.patch` (`AirPlayXPCHelper` sandbox grant + `VIRTUAL_IF_ROLE`) landed alongside `WMI_PDEV_PARAM_IDLE_PS_CONFIG` rollback (`PianoWifi` `22/22` host tests PASS).
- **Still pending future evaluation**: `wifi-p2p-awdl/piano_wifi_erhai_identity_skywalk.patch` (`IFCAP_SKYWALK` `dlil` RX/TX stats, `SET 51` country, `PianoWifi`/`make-piano-adt.py` per-unit `/chosen/mac-address-wifi0` default; note `adt_per_unit_identity_m3.patch` `--identity-bin` already overrides `/chosen/mac-address-wifi0` in `r3`).
- *(Already landed since `r2`: `bt_host_config_le.patch` + `KeyStoreStandIn` `homed`/`willowd`/`sel=84 op=0x1a`)*

---

## 2. Deliverable Inventory & Exact SHA-256 Digest Ledger

Zero binaries in `D:\piano-macos\docs\apple-ecosystem\`. Pure LF (`CR=0`) enforced across every file:

### 2.1 Top-Level Documents (`Windows Current; Sync Updated r6 Docs on Next Debian Window`)
| File | SHA-256 (Windows LF) | Parity & Gate Status |
|---|---|---|
| `ARCHITECTURE.md` | `4620f9a1d95c8931098797ad5d2e80171b144ad18cb4de2b0e32c41b73c3e3dd` | Mirrored & Verified (`45/45` at `r5`) |
| `FEASIBILITY-MATRIX.md` | `855260f4fcc5937f3eda285bcfffb6ba69daa441d6a6bebbe46eeb345eda92f7` | Mirrored & Verified (`45/45` at `r5`) |
| `GITHUB-REFERENCES.md` | `f6795af19806f9741d0d7308a207b98efb88ec0040ec9bd58db7af8de2c54f3b` | Updated for `r6` (`17467 B`, §3.3 AKS/Security + §3.4 `HMDMainDriver` / `ath12k` / `awdl0`; `Windows r6 Ready`, sync on next Debian window) |
| `INTEGRATION-PATCHES.md` | *(self — see Section 2 hygiene run)* | Updated for `r6` (§1.1d deliverables + `stage_v1320_r6.sh` cleanup snippet + updated digests; `Windows r6 Ready`, sync on next Debian window) |

### 2.2 M3 Subdirectories (Windows <-> Debian Parity Status)
| Path | Byte Size | SHA-256 | Parity & Gate Status |
|---|---:|---|---|
| `homekit-vfs-necp/HOMEAPP-VFS-NECP-DESIGN.md` | `26241` | `1826e68236b400d45b9454c04d811fce5023d0c3248047b1f78f55e242671f5f` | Updated §4 (`r5` `Code=513` + `HMDMainDriver + 21044` RCA; `Windows r6 Ready`, sync on next Debian window) |
| `homekit-vfs-necp/xnu_macf_homed_sandbox_m3.patch` | `15620` | `f2809e56f9bfb9ada30950acf3d49442eb7b0b0c4b7b3b7926fb330638952dcf` | `r6` v3 (`/System/Volumes/Data/Users/` + `pathbuf[512]`, `git apply --stat` `EXIT=0`, `4 files changed, 338 insertions(+), 4 deletions(-)`; `Windows r6 Ready`, sync & Debian `git apply --check` on next Debian window) |
| `homekit-vfs-necp/homekit_vfs_necp_model.h` | `35681` | `c3c41c3e2e9d30736088d3bbdc0daf91830b57398eb05c36bcca84cdc8fa6c4e` | `r6` firmlink prefix + `512 B` model (`Windows r6 Ready`, sync on next Debian window) |
| `homekit-vfs-necp/homekit_cache_policy_host.cpp` | `33743` | `ee67e005a57f592e471c89fb5afd35247243a9ea5f01d9fd3b20b803111d4cb3` | `r6` `7/7 suites` long-path & firmlink tests (`Windows r6 Ready`, sync & Debian `clang++` on next Debian window) |
| `homekit-vfs-necp/tablet_homeapp_diag_and_fix.pl` | `16321` | `fc544a5c4c5ddd6467695c94e20619f62b26d4aa1ee40b630ea7202faeb42fc6` | `r5` v2 fix (Debian `perl -cw` `syntax OK`, `45/45` synced) |
| `homekit-vfs-necp/xnu_necp_signing_id_erhai.patch` | `5039` | `e81c11d48dc17b049e5acb384ff6f38eac33181f1ab3dcabcfb24577db9842b6` | Mirrored (`M2`, merged in `v13.20`) |
| `homekit-vfs-necp/xnu_volfs_nullfs_erhai.patch` | `4745` | `4e42aeea94eeadab0165249d3559acd21308d4dc7ab9a07b2ab34642026ec1b7` | Mirrored (`M2`, merged in `v13.20`) |
| `platform-identity/PLATFORM-IDENTITY-DESIGN.md` | `11711` | `71b3b258ac06463476ba06656221c80fed84644d9ca912e4e0c3fc2cf89a0c3f` | Mirrored & Verified (`45/45` at `r3` post-sync) |
| `platform-identity/piano_identity_gen.py` | `39081` | `74a1bf7b9fd38236342d2ddeca080b30b9d01cb08d69fcbcda357be69720bbeb` | Mirrored & Verified (`py_compile` `0`) |
| `platform-identity/adt_per_unit_identity_m3.patch` | `13096` | `f0c5cc0058735ce1636afa58e822230f5101efe52ba0a2906b9854ef16983d16` | Mirrored & Verified (`dry-run` `0`) |
| `platform-identity/identity_v2_nvram_host.c` | `14756` | `66ea0385f4dd86753415e022c0d4bb46d8ad78aaaa1189df7992686d8c1719ee` | Mirrored & Verified (`392058` checks) |
| `platform-identity/piano_identity_host.py` | `19312` | `2424429c1fffdad6b6ae029a1cc07ded66bb4760aa12ac0cf6af18140353de56` | Mirrored & Verified (`122` checks / `522953` C11) |
| `non-sep-daemons/NON-SEP-DAEMON-AUDIT.md` | `33170` | `b06f909a959e23a1811dac5c815eeb0c291faf67c9dc16b673e3b686d12ba9f5` | Updated §8 (`r5` breakthroughs + GitHub `oskc2` proof + `r6` spec; `Windows r6 Ready`, sync on next Debian window) |
| `non-sep-daemons/non_sep_branch_m3.patch` | `38001` | `0dd7f9fbfb11556e83bd9725ea8221c7e42bf2a2b96c0440918b26e6c171d408` | `r5` live-verified (`ctkd` `AksOpenedSeToken=3`, `op=oc`/`osgn` `rc=0x0`) |
| `non-sep-daemons/non_sep_branch_model.h` | `14084` | `32afd5c8baf1a8650934e301c57fc8abc39acd55588647caea3fe36faebde050` | `r5` `ctkd` + `kt=5 pkaP256` model (`45/45` at `r5`) |
| `non-sep-daemons/non_sep_branch_host.cpp` | `14186` | `20a7d147e9d4db5b9d173f19ccb2a0b6b7e787e2b357310302c030f6caebac44` | Debian ASan+UBSan PASS (`116 assertions across 5 suites`, bin `d9604341...`) |
| `non-sep-daemons/tablet_nonsep_octagon_probe.pl` | `14379` | `85c68f4bb6dc54db7777455564d935b6088dee1c6506251363b1dda9643df0a6` | v4 fix (`refToObj` NULL-Ref + ECDH + `gui/501` + `dmesg` AKS; Windows `perl -cw` + JXA PASS; `Windows r6 Ready`, sync & Debian `perl -cw` on next Debian window) |
| `icloud-keystore/tablet_iservices_diag.pl` | `17288` | `e5ef29e8cba6a797142f0d1784b7a11e057433c629d58ff69f4c38cb3f6c4972` | v3 stale `NetworkInterfaces.plist` `en0` check (Windows `perl -cw` OK; `Windows r6 Ready`, sync & Debian `perl -cw` on next Debian window) |
| `wifi-p2p-awdl/awdl_owl_proto.h` | `36500` | `a295f19f2e8ac90ef03318f9f1edb66f23a4de0e6112eb9e167d43c059e5762c` | `r6` Phase 2a RX classifier + `wmi_tlv_service` bitmap parser + non-colliding P2P MAC + ROC FSM (`Windows r6 Ready`, sync on next Debian window) |
| `wifi-p2p-awdl/wifi_p2p_awdl_host.cpp` | `18447` | `034bce208315a8aba62725353612a093527c9dd6e1f4ddc4e8460d83add52f0d` | `r6` Phase 2a host unit tests (`Windows r6 Ready`, sync & Debian `clang++` on next Debian window) |
| `wifi-p2p-awdl/WIFI-P2P-AWDL-DESIGN.md` | `22820` | `907d3771faf53cf2eca3e48beaba885e1bc7bf6d16ca6c452fbc0f3adf853593` | Updated §7 (`r6` Phase 2a honest merge scope + no-stub-`awdl0` rule; `Windows r6 Ready`, sync on next Debian window) |
| `wifi-p2p-awdl/piano_continuity_probe.c` | `25356` | `2d0d90393c76f2e09c4b924debfa790211e50f6388d1ef792599f84cf1b05865` | Mirrored & Verified (v2 `--self-test` PASS, `arm64e` CDHash `966048c30034c8f3dbe202160cd38cb71ed95b32`, `45/45 parity`) |
| `wifi-p2p-awdl/SIGNING-MANIFEST.md` | `6417` | `594502ed8a19df297ec553bbc5392eaae88dc982f8a706ae123aaaf54af9abfe` | Mirrored & Verified (`45/45 parity`) |
| `icloud-keystore/soft_aks_crypto.h` | `58899` | `892eefdf429be628d28ff92b89cc71e3a395a39e806160c51bd3eb30eaac4d5d` | Mirrored & Verified (`quick_crypto_check` + `arm64e` `.o` PASS) |
| `icloud-keystore/soft_aks_p256_host.cpp` | `20468` | `35947a3f7ec6f1232a52dbd173c3aa3399753cee69dd8cef7abe7ed1b24e2df6` | Mirrored & Verified (`120/120 checks PASS` OpenSSL + ASan+UBSan, `45/45 parity`) |
| `icloud-keystore/SOFT-AKS-P256-SPEC.md` | `14502` | `9add84b61ada48c2b1b7bdf806eea293c2daaea52d2e556421629e4d126e986c` | Mirrored & Verified (`45/45 parity`) |
| `icloud-keystore/ICLOUD-KEYSTORE-DESIGN.md` | `13575` | `e38df3589c1d8152fd7ab8799d99ac1b5228e423eff40ac7ed0e1f9fe18fd07a` | Mirrored (`M2` baseline; update after M3b run) |
| `icloud-keystore/{keystore_ecosystem_policy.h,keystore_ecosystem_host.cpp,fairplay_uid_host.cpp,keystore_standin_ecosystem.patch,software_aes_fairplay_uid_erhai.patch}` | — | `7fa62e68...`, `d7e1c634...`, `5f9a8a40...`, `6157d41c...`, `5d48c71e...` | Mirrored & Verified (`M2`) |
| `ble-continuity/*` & remaining `wifi-p2p-awdl/*` (`piano_wifi_awdl_prep.patch`, `piano_wifi_erhai_identity_skywalk.patch`, `piano_continuity_probe.entitlements.plist`) | — | See M2/r5 digests (`CR=False`) | Mirrored & Verified (`45/45 at r5`) |

---

## 3. Boot-Arg Budget Check (`legacy_clip() < 1023`)

- **New boot args added by all M3 patches**: **0 bytes (`NONE`)**.
  - `xnu_macf_homed_sandbox_m3.patch` uses runtime `SYSCTL_INT` (`security.mac.piano_ck_sandbox_allow = 1`).
  - `non_sep_branch_m3.patch` & `adt_per_unit_identity_m3.patch` use `KeyStoreStandIn` / `ADT` / `'NVV3'` properties directly with zero boot-arg additions.

---

## 4. Live Tablet `COM5` Verification Runbook (`v13.20-erhai-r5-120hz`)

Execute **only** from Main Thread via `tools/windows/com5_run.ps1` (paced 32-byte writes, `alarm 12` guarded, zero CLT shims):

```sh
# 1. Run staged zero-CLT M3 Octagon / Non-SEP / P-256 live probe on v13.20-erhai-r5
/usr/bin/perl /usr/local/libexec/piano-ecosystem/tablet_nonsep_octagon_probe.pl

# 2. Run Home.app & Sandbox MACF probe (add --repair ONLY after inspecting --dry-run output)
/usr/bin/perl /usr/local/libexec/piano-ecosystem/tablet_homeapp_diag_and_fix.pl --dry-run

# 3. Verify FairPlay (0x899/0x89c/0x89d/0x8a4), UKB2/RefKey/ADR-002 & DRID v2 Identity
/usr/bin/perl /usr/local/libexec/piano-ecosystem/tablet_iservices_diag.pl

# 4. Inspect TrustCache / 4K-signed continuity probe (dynamic en0..en9 + MAC + Bonjour)
/usr/bin/codesign --verify --strict --verbose=4 /usr/local/bin/piano-continuity-probe
/usr/local/bin/piano-continuity-probe
```

---

## 5. `v13.20-erhai-r5` Verified Staging & `r6` Probe Readiness Confirmation Table

All Debian-mirrored binaries/scripts below passed Debian verification (`sign_macho_4k.py --verify` `OK` / `perl -cw` `syntax OK`); updated `r6` Windows scripts are verified (`Windows perl -cw syntax OK`) and queued for Debian sync & Debian `perl -cw` on the next Debian online window:

| Artifact | Debian Staged Path | Target macOS Path | Size (B) | SHA-256 | TrustCache / Verification |
|---|---|---|---:|---|---|
| `piano-continuity-probe` (`arm64e`) | `~/piano-macos-build/apple-ecosystem/wifi-p2p-awdl/piano-continuity-probe` | `/usr/local/bin/piano-continuity-probe` | `70688` | `7634421a16bf7d80dd4d82fadc1cae65842aac55b24eb10587ccc50d9bea010f` | **CDHash `966048c30034c8f3dbe202160cd38cb71ed95b32`** (`sign_macho_4k.py --verify` OK, `pages=13`, `--self-test: ALL TESTS PASSED`) |
| `tablet_iservices_diag.pl` (**v3**) | `~/piano-macos-build/apple-ecosystem/icloud-keystore/tablet_iservices_diag.pl` | `/usr/local/libexec/piano-ecosystem/tablet_iservices_diag.pl` *(r5 staged `/usr/local/bin/`)* | `17288` | `e5ef29e8cba6a797142f0d1784b7a11e057433c629d58ff69f4c38cb3f6c4972` | `Windows r6 Ready` (`Windows perl -cw syntax OK`; sync & Debian `perl -cw` on next Debian window) |
| `tablet_nonsep_octagon_probe.pl` (**v4**) | `~/piano-macos-build/apple-ecosystem/non-sep-daemons/tablet_nonsep_octagon_probe.pl` | `/usr/local/libexec/piano-ecosystem/tablet_nonsep_octagon_probe.pl` *(r5 staged `/usr/local/bin/`)* | `14379` | `85c68f4bb6dc54db7777455564d935b6088dee1c6506251363b1dda9643df0a6` | `Windows r6 Ready` (`Windows perl -cw syntax OK` + JXA check; sync & Debian `perl -cw` on next Debian window) |
| `tablet_homeapp_diag_and_fix.pl` | `~/piano-macos-build/apple-ecosystem/homekit-vfs-necp/tablet_homeapp_diag_and_fix.pl` | `/usr/local/libexec/piano-ecosystem/tablet_homeapp_diag_and_fix.pl` *(r5 staged `/usr/local/bin/`)* | `16321` | `fc544a5c4c5ddd6467695c94e20619f62b26d4aa1ee40b630ea7202faeb42fc6` | Script (`perl -cw` `syntax OK`, `45/45` synced at `r5`, `0` TrustCache entry needed) |
| `tablet_ble_continuity_diag.pl` | `~/piano-macos-build/apple-ecosystem/ble-continuity/tablet_ble_continuity_diag.pl` | `/usr/local/libexec/piano-ecosystem/tablet_ble_continuity_diag.pl` *(r5 staged `/usr/local/bin/`)* | `5940` | `fcdb3d7ebbd649d1a1278b1e7399b83a0d49c239d81940c625ec06fa024f8c0a` | Script (`perl -cw` `syntax OK`, `45/45` synced at `r5`, `0` TrustCache entry needed) |
