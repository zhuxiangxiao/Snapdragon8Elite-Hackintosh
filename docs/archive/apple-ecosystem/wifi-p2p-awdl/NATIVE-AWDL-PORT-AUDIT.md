# Native macOS 27.3 (`26C5035r`) Software AWDL (`awdl0` / AirDrop, WCN7860 HAL) Port Audit

- **Deliverable patch**: [`piano_wifi_native_awdl_v1.patch`](file:///Volumes/project/piano-macos/docs/apple-ecosystem/wifi-p2p-awdl/piano_wifi_native_awdl_v1.patch) (`8073` lines, `12` files, SHA-256 `d40ff9acc29115c0af38c2de8a30bfa51e4e200395b15354770f5756d7176e86`)
- **Upstream reference**: `reference/Snapdragon-Hackintosh` (BSD-2-Clause-Patent; zero `lenzhang/UniXNU-xiaomipad8pro` code referenced or used)
- **Target hardware & OS**: Xiaomi Pad 8 Pro (`piano`, WCN7860 / QCC2072), macOS 27.3 (`26C5035r`)
- **Isolation & default-OFF gating**: `Snapdragon8Elite-Hackintosh/` on this host was NOT modified; `piano-wifi-awdl=0` (default) preserves `en0`, `WifiAwdlProbe`, and `WifiApple80211` behavior unchanged, and zero `PianoTouch*` files or static `SYSCTL_*` macros are touched.

---

## 1. Deliverables & Patch Manifest (`12` Files)

| # | Path (`$SRC` relative) | Action | Lines / Delta | Baseline SHA-256 (`2026-12-13` `204` snapshot) | Result SHA-256 (`/tmp/w3_apply_verify`) |
|---|---|---|---|---|---|
| 1 | `package/PianoWifi/WifiAwdlIoucRing.h` | New | `+152` | `—` | `40715b374bed141f0b369c442efb7323cc7e45b17698cd232b791d48121a13a5` |
| 2 | `package/PianoWifi/WifiAwdlCore.h` | New | `+2183` | `—` | `9d1c2fadaaee4e8f972abcc317afd3f59c708e61ea957587fd52a8f30b298f3e` |
| 3 | `package/PianoWifi/WifiAwdlEngine.h` | New | `+2349` | `—` | `fae67d11da3cf0b226c7b86175f064c0b71159a84bcff4237924e887c295c93f` |
| 4 | `package/PianoWifi/PianoWifiAwdl.h` | New | `+1262` | `—` | `f38133ad1418a9308071125a51111b0327f015840c680b6498aaf85545af6947` |
| 5 | `package/PianoWifi/tests/awdl_host.cpp` | New | `+793` | `—` | `430cf9821b60cf1cd12fdc55879a7fdff2c9987ef1e4be0c2046294338e41df5` |
| 6 | `package/PianoWifi/PianoWifiNet.h` | Edit | `+100` | `b4460ea2d58a2111c08f3b8dd558ebbdaefdedbec1896f4929ed3e5531c9ebec` | `1cadb6d7540f2cdddbb4f9ff84bcb0563e69cc569403ad1b21e2178b71488af6` |
| 7 | `package/PianoWifi/PianoWifi.cpp` | Edit | `+839` | `fe6b1b054908f87eedd414295b1a1becf812dc9df94b32944fb4891b7a3cde74` | `4eddce63a0d8db1a1ca5af2a7576887ee2d26c426c297bd2a5cb9a48c8cea9cf` |
| 8 | `package/PianoWifi/WifiApple80211.h` | Edit | `+37` | `86b690d9ff449b9342f895cc47f68ff3167255a5bae133ee4777e956a05b526` | `a31d20b6bfce5eb70b300f7f2439ef63aa6ce5d601429b338a616b3cf8fd7dfe` |
| 9 | `package/PianoWifi/PianoWifi80211.h` | Edit | `+36` | `b9710e5966447520ff3743823d7755db43d36ed73e4c466ae5a39088f12cb12a` | `d05dd5fd4b1a73bc90e55d256ca2280ca74e0c80d92394b6801898895aba3cce` |
| 10 | `tooling/k27/kext/PianoWifiEthernet.json` | Edit | `+1` | `9cbceeea2db78458b5e640231e245e861f7a4c2740b92c07b36970693c0bbeac` | `6c54df36c046f1403aa62fe9fc70dbb15d0471a56be4999ef8dcbac8798a7eae` |
| 11 | `tooling/k27/build-native-piano-wifi.sh` | Edit | `+2` | `67d12decd63732c057a88ffd31a42786c7f892effc8ec664983704057cbcaf62` | `18938affdd70867a4c73a61729d799ef3b691d6ad7e1e0672c8266aaa4928f37` |
| 12 | `tooling/k27/build-native-piano-wifi-ethernet.sh` | Edit | `+4` | `913c8ee82fc6d88a7ecc83e3c8d6fc3c6e2f717590cbaab343468746c6cb688b` | `ba8b5beec777989dc8b6ee605d7affaa8fdeafbf9459908f6ff1c2b358f3c89c` |

> **Baseline note (`WifiHtt.h`)**: In the `2026-12-13` `piano-debian` snapshot (`package/PianoWifi/WifiHtt.h`, SHA-256 `5f266e288415b4ec6299000acfaa63ce39aaba9ab43d3d63df464362dc0fdd92`), `WifiHtt.h` already contains `bool errDstOwned = false;` (line 75) and `if (errors.announced && !rx.errDstOwned)` (line 440), so `WifiHtt.h` is intentionally unchanged by this patch. Before applying `piano_wifi_native_awdl_v1.patch` on `piano-debian`, verify live `$SRC/package/PianoWifi/PianoWifi.cpp` matches `fe6b1b054908...` and `WifiHtt.h` matches `5f266e288415...`.

---

## 2. Architecture & Design Audit

| Layer | Component(s) | Key Design Facts & macOS 27.3 Compatibility Guards |
|---|---|---|
| Boot-arg Gating | `PianoWifi.cpp` (`gArgs.awdl`), `WifiApple80211.h` (`State::awdlEnabled`), `PianoWifi80211.h` | Default `piano-wifi-awdl=0`: `gAwdlRt`/`gAwdlLadder` are not allocated, `en0` `kCardCapabilities` leaves bit 32 clear, `SET 94`/`95`/`450` continue returning `kErrUnsupported`, and `PianoWifiAwdlIf` is not created. `piano-wifi-awdl=1` enables bit 32 (keeps NAN bit 72 clear), permits `SET 94` (role `6` only), `95`, `450`, and spawns `awdl0`. |
| Interface & IOUserClient (`awdl0`) | `PianoWifiAwdl.h`, `PianoWifi80211.h`, `tooling/k27/kext/PianoWifiEthernet.json` | Avoids subclassing `IOEthernetInterface`/`IO80211Interface` (missing 27.3 vtable exports). `PianoWifiAwdlIf` (`IOService`) creates `awdl0` via `ifnet_allocate_extended` (`IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO`, `ep.framer = ether_frameout`, `IFEF` `0x003e0000u`), sets `NativeSandboxGrantProcess` including `rapportd,nearbyd,mDNSResponder`, exposes `PianoWifiAwdlUc` (selectors `0..7` + shared-memory ring `type 1`/`2` without `kIOMemoryPageable`), and declares `com.apple.kpi.private` for `ifnet_notice_node_{presence,absence}` & `ifnet_set_eflags`. |
| Userspace Control & D2D Codec | `WifiAwdlCore.h`, `WifiAwdlIoucRing.h` | Freestanding C/C++ handler implementing 27.3 Apple80211 AWDL IOCTLs (`VERSION`, `CAPS`, `SYNC_ENABLED`, `OPER_MODE`, `ELECTION_METRIC`, `CHANNEL_SEQUENCE`, `SERVICE_PARAMS`, `PEER_SVC_REQ`, `PEER_TRAFFIC`, `PEER_PRESENCE`, `AF_TX`), `Infra AirPlay` (`AirPlayXPCHelper`) suppression vs explicit AirDrop activation, `0x02`/`0x06`/`0x10` TLV codec, peer presence/absence tracker, and lock-free wrap-padding IOUC ring (`0x30` meta, `8 B` state, `65536 B` ring / `16384 B` state). |
| Hardware Engine (WCN7860) | `WifiAwdlEngine.h`, `PianoWifi.cpp`, `PianoWifiNet.h` | Exports 13 `piano_wifi_net_awdl_*` C APIs. Drives Monitor VDEV `2` (`HTT 0x0c` host/mon status filter, `SW2WBM` `0x44` link-return ring `kSw2WbmR0`/`kSw2WbmR2`, `drainMonitorErrDst`, 250 ms `ReinjectDedup`), P2P ROC VDEV `1` (channels `6`/`44`/`149`, fallback `5745` MHz), Eth<->802.11 LLC/SNAP encap/decap (`{0x03,0x04}`), clean-room `AwdlBaManager` (REO-before-Resp `0/37`, `400 ms` ADDBA expiry/deadline, backoff `300/1500/4000 ms`, DELBA reset), `AwdlCoexPolicy` (ICMPv6 `130..143` ignored vs `128/129`, TCP `8770`/SYN `>512 B` 8 s coex hold, `4.5 s / 250 ms` blind-channel breath pause), and urgent sleep/stop quiesce (`<= 45 ms`). |
| Sysctl & Stack Discipline | `PianoWifi.cpp`, `PianoWifiAwdl.h`, `WifiAwdlCore.h` | Zero static `SYSCTL_*` macros; runtime `sysctl_register_oid`/`unregister_oid` only (`machdep.piano_wifi_awdl_hw`, `_stats`, `_mtu`, `_dp_mode`) guarded by `IOSimpleLock`. Large state structs (`AwdlHwRuntime`, `AwdlLadderScratch`, `PianoWifiAwdlRuntime`, `piano_awdl_ioctl_state::hw_scratch`, `statsStatusScratch`) live on heap. |

### Issues Found & Fixed During Self-Review (`2026-12-13`)

| Severity | Location | Root Cause | Resolution | Verification |
|---|---|---|---|---|
| Memory safety (ASan hit) | `WifiAwdlEngine.h` (`AwdlBaManager::buildDelbaAction`, `enqueueRxFrame`) | Treated IEEE 802.11 DELBA as having a Dialog Token byte at `+26`, writing `putLe16(out + 29u, reason)` across end of 30 B `delba[30]` | Fixed to Table 9-363 layout (`+26` Parameter Set, `+28` Reason Code) in both builder and parser | `awdl_host` Suite 4 ASan+UBSan `0` errors |
| Kernel IPC corruption | `PianoWifiAwdl.h` (`PianoWifiAwdlUc::registerEventAsync`) | Called `setAsyncReference64` after `memcpy`, overwriting callout func & refcon with index constants `1`/`2` | Validated `asyncReference`, bounded copy via `asyncReferenceCount < kOSAsyncRef64Count`, removed `setAsyncReference64` | Matches upstream `X1EEthernet.cpp:240-269` |
| Sleeping-under-lock & memory type | `PianoWifiAwdl.h` (`PianoWifiAwdlUc::initEventPipe`) | Allocated `IOBufferMemoryDescriptor` while holding `IOLock` and included `kIOMemoryPageable` | Moved descriptor allocation outside `pipeLock()`, dropped `kIOMemoryPageable`, reset `fEventSeq` under lock | Matches upstream `X1EEthernet.cpp:190-239` |
| Sandbox / IOCTL limit / `freq=0` TX | `PianoWifiAwdl.h` (`start`, `handleRequest`, `postAwdlEvent`), `PianoWifi.cpp` (`baTxSend`) | Missing `NativeSandboxGrantProcess` on `PianoWifiAwdlIf`; `kernelBuf` capped at `0x3c00u` instead of `0x3c000u`; redundant inner `extern "C" piano_kev_post_msg`; `baFreqMhz = 0u` outside P2P ROC | Added `NativeSandboxGrantProcess` list; capped `kernelBuf` at `0x3c000u`; removed inner decl; fallback `mon.activeFreqMhz -> staFreqMhz -> 5745 MHz` | Verified across source diff & review |
| ARM64 stack overflow risk | `WifiAwdlCore.h` (`piano_awdl_handle_ioctl`), `PianoWifiAwdl.h` (`awdlStatsSysctl`) | Local 504 B `struct piano_awdl_status` expanded ARM64 frame of `piano_awdl_handle_ioctl` to `704 B` (`> 512 B` gate) | Moved scratch to `st->hw_scratch` and `fRt->statsStatusScratch` under lock | ARM64 frame reduced `704 B -> 192 B`; `ARM64_AWDL_STACK_EXIT=0` |

---

## 3. Verification Matrix (Cleanly Patched `/tmp/w3_apply_verify`)

All checks below ran AFTER the final edits (`piano_wifi_native_awdl_v1.patch` SHA-256 `d40ff9ac...`) on `/tmp/w3_apply_verify`.

### 3.1 Patch Apply, Sysctl Rule & Boundary Checks

| Check | Command | Exit Code | Result / Observed Output |
|---|---|---|---|
| Clean `git apply --check` | `git -C /tmp/w3_apply_verify apply --check piano_wifi_native_awdl_v1.patch` | `0` | Clean apply against `piano-debian` (`2026-12-13` snapshot), `12 files, 7752 insertions(+), 6 deletions(-)` |
| Clean `git apply -R --check` | `git -C /tmp/w3_apply_verify apply -R --check piano_wifi_native_awdl_v1.patch` | `0` | Reversible cleanly |
| `check-kext-sysctls.py` | `python3 /tmp/w3_apply_verify/tooling/k27/check-kext-sysctls.py /tmp/w3_apply_verify` | `0` | `kext sysctl rule: no permanent node macros in package sources` |
| Safety grep | `grep -n -E 'PianoTouch\|SYSCTL_STRING\|SYSCTL_INT\|SYSCTL_PROC\|SYSCTL_NODE\|lenzhang' piano_wifi_native_awdl_v1.patch` | `1` (no matches) | `BOUNDARY_GREP_CLEAN` (`0` forbidden symbols) |
| Live `piano-debian` SSH apply check | `ssh -T -o BatchMode=yes -o ConnectTimeout=6 piano@piano-debian ... git apply --check` | `255` | `ssh: connect to host piano-debian port 22: Operation timed out` (tablet in live macOS) |

### 3.2 Host Test Suite (`clang++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all`)

| Suite (`package/PianoWifi/tests/`) | Exit Code | Observed Output |
|---|---|---|
| `awdl_host.cpp` (new, 6 suites) | `0` | `awdl_host: ALL PASS (185 checks across 6 suites, 0 failures)` |
| `apple80211_host.cpp` | `0` | `boot power replay: DOWN/OFF twice, UP/ON twice, persisted OFF and drained OFF->ON passed` / `apple80211_host: all checks passed` |
| `iouc_host.cpp` | `0` | `iouc_host: all checks passed` |
| `user_control_host.cpp` | `0` | `user_control_host: all passed` |
| `wifi_host.cpp` | `0` | `wifi_host: all passed` |
| `bringup_host.cpp` | `0` | `bringup_host: all passed` |
| `qmi_host.cpp` (`+ WifiQrtr.o`) | `0` | `qmi_host: all passed` |
| `wmi_host.cpp` | `0` | `wmi_host: all passed` |
| `assoc_host.cpp` | `0` | `assoc_host: all passed` |
| `profile_host.cpp` | `0` | `profile_host: all passed` |
| `sta_host.cpp` | `0` | `sta_host: all passed` |
| `dp_host.cpp` | `0` | `dp_host: all checks passed` |
| `net_host.cpp` | `0` | `net_host: all checks passed` |
| `phy_host.cpp` | `0` | `phy_host: all passed` |
| `ba_host.cpp` | `0` | `ba_host: all checks passed` |
| `coex_host.cpp` | `0` | `coex_host: 1780 passed, 0 failed` |
| `wifi_apple80211_scan_stress_host.cpp` | `0` | `wifi_apple80211_scan_stress_host: all passed (320 BSS, 256 SET20 generations)` |
| `wifi_reo_wmi_stress_host.cpp` | `0` | `REO: 524224 buffers recycled, 131008 received, 393216 exception drops, 2048 burst drops` / `Rejoin: 64 recoveries...` |
| `rejoin_regdb_model_host.cpp` | `0` | `rejoin_regdb_model_host: all passed (offline; multi-AP roaming and menu-row click HOLD)` |

### 3.3 ARM64 Compiler Stack Frame Disassembly (`clang++ -arch arm64 -std=c++20 -O2 -Wall -Wextra -Werror -Wframe-larger-than=512 -fno-exceptions -fno-rtti`)

| Function | Gate Limit | Observed ARM64 Prologue / Frame | Status |
|---|---|---|---|
| `piano_awdl_handle_ioctl` (`WifiAwdlCore.h`) | `<= 512 B` | `sub sp, sp, #0xc0` (`192 B`) | PASS |
| `piano_awdl_push_service_tlvs` (`WifiAwdlCore.h`) | `<= 512 B` | `sub sp, sp, #0xd0` (`208 B`) | PASS |
| `piano_awdl_service_tlvs_apply` (`WifiAwdlCore.h`) | `<= 512 B` | `sub sp, sp, #0xa0` (`160 B`) | PASS |
| `piano_awdl_traffic_update` (`WifiAwdlCore.h`) | `<= 512 B` | `sub sp, sp, #0xb0` (`176 B`) | PASS |
| `piano_awdl_iouc_ring_write` (`WifiAwdlIoucRing.h`) | `<= 512 B` | `sub sp, sp, #0x80` (`128 B`) | PASS |
| `drainMonitorErrDst` (`WifiAwdlEngine.h`) | `<= 512 B` | `sub sp, sp, #0xe0` (`224 B`) | PASS |
| `P2pRocEngine::step` (`WifiAwdlEngine.h`) | `<= 512 B` | `stp x20, x19, [sp, #-0x20]!` (`32 B`) | PASS |
| `AwdlBaManager::buildAddbaAction` (`WifiAwdlEngine.h`) | `<= 512 B` | Leaf (no `sp` allocation, `0 B`) | PASS |
| `AwdlBaManager::buildDelbaAction` (`WifiAwdlEngine.h`) | `<= 512 B` | Leaf (no `sp` allocation, `0 B`) | PASS |
| `AwdlBaManager::drainRxEvents` (`WifiAwdlEngine.h`) | `<= 512 B` | `sub sp, sp, #0xd0` (`208 B`) | PASS |
| `encapEthToDot11Data` / `decapDot11DataToEth` (`WifiAwdlEngine.h`) | `<= 512 B` | `stp x26, x25, [sp, #-0x50]!` (`80 B` each) | PASS |
| `AwdlHwRuntime::pruneAndElect` (`WifiAwdlEngine.h`) | `<= 512 B` | `sub sp, sp, #0x80` (`128 B`) | PASS |
| `pianowifi::a80211::handle` (`WifiApple80211.h`) | `<= 1024 B` | `sub sp, sp, #0x110` (`272 B`) | PASS |
| `pianowifi::a80211::detail::parseAssociate` (`WifiApple80211.h`, pre-existing) | `<= 1024 B` | `sub sp, sp, #0x2d0` (`720 B` + saves = `816 B`) | PASS |

### 3.4 Honest Limitations (Unverified on Local Host)
1. **No macOS XNU/IOKit kernel SDK headers on host**: `PianoWifi.cpp`, `PianoWifiAwdl.h`, and `PianoWifi80211.h` could not be compiled into `arm64e` kernel `.o` objects locally. Their arm64e compilation, `check-kext-stack.py` (`<= 6144 B` on `PianoWifi.o`, `<= 3072 B` on `PianoWifiEthernet.o` including `awdlIfIoctl`/`awdlIfOutput`/`awdlStatsSysctl`), and `check-kext-imports.py` (including `_kev_post_msg` and `ifnet_notice_node_{presence,absence}` via `com.apple.kpi.private`) MUST run on `piano-debian` before building the KC.
2. **Debian `piano-debian` unreachable**: Port 22 timed out (`SSH_EXIT=255`) while the tablet remained in live macOS, so `git apply --check` ran against the local `2026-12-13 13:20` snapshot of `204` (`PianoWifi.cpp` `fe6b1b054908...`, `WifiHtt.h` `5f266e288415...`).

---

## 4. W1 Copy-Paste Integration, Build, Bring-Up & Rollback Commands (`piano-debian`)

### 4.1 Verify Live Baseline & Apply Patch on Debian (`piano-debian`)

```bash
SRC=~/piano-macos-build/Snapdragon8Elite-Hackintosh
PATCH=/tmp/piano_wifi_native_awdl_v1.patch

# 1. Verify expected baseline before applying (especially PianoWifi.cpp & WifiHtt.h)
sha256sum "$SRC/package/PianoWifi/PianoWifi.cpp" "$SRC/package/PianoWifi/WifiHtt.h"
# Expected:
# fe6b1b054908f87eedd414295b1a1becf812dc9df94b32944fb4891b7a3cde74  .../PianoWifi.cpp
# 5f266e288415b4ec6299000acfaa63ce39aaba9ab43d3d63df464362dc0fdd92  .../WifiHtt.h

# 2. Dry-run check & apply
git -C "$SRC" apply --check "$PATCH"
git -C "$SRC" apply "$PATCH"
git -C "$SRC" status --short -- package/PianoWifi tooling/k27
```

### 4.2 Run Sysctl Check, Host Tests, `arm64e` Kext Compile, Stack & Import Gates

```bash
SRC=~/piano-macos-build/Snapdragon8Elite-Hackintosh
cd "$SRC"

python3 tooling/k27/check-kext-sysctls.py "$SRC"
bash tooling/k27/build-native-piano-wifi.sh
bash tooling/k27/build-native-piano-wifi-ethernet.sh
```

> Both build scripts automatically execute the host test suites, `build-native-kext.py` (`arm64e`), `check-kext-stack.py` (`<= 6144 B` on `PianoWifi.o` and `<= 3072 B` on `PianoWifiEthernet.o` including `awdlIfIoctl`, `awdlIfOutput`, `awdlStatsSysctl`), and `check-kext-imports.py` (when `K27_KERNEL` is present or exported). Wait: in 27.3 flow set `PIANO_K27_TREE="$SRC/out/k273/k27-tree"` and `K27_KERNEL=$(ls -t "$PIANO_K27_TREE"/out/k27/kernel-k273-*-native.macho | head -1)` before running those two scripts if validating against the 27.3 kernel.

### 4.3 Rebuild 27.3 Image / KC & Boot With `piano-wifi-awdl=1` (`JOBS <= 2`, `fastboot boot` only)

```bash
cd ~/piano-macos-build/Snapdragon8Elite-Hackintosh
# Step A (baseline compatibility sanity check without changing default en0 behavior):
#   boot WITHOUT piano-wifi-awdl=1 -> confirm piano-wifi-awdl=0 leaves en0/STA unchanged.
# Step B (AWDL enable test, appending boot-arg cleanly via PIANO_EXTRA_ARGS):
PIANO_EXTRA_ARGS="${PIANO_EXTRA_ARGS:-} piano-wifi-awdl=1" \
  bash tooling/k273/build-k273-image.sh
```

### 4.4 Live Device Bring-Up Verification (COM5 / SSH on Tablet)

```sh
# 1. Confirm awdl0 interface & flags (expect IFEF AWDL/LOCALNET_PRIVATE/IPV6_ND6ALT & link-local fe80::)
ifconfig awdl0

# 2. Confirm native driver properties & sandbox grant on PianoWifiAwdlIf
ioreg -r -c PianoWifiAwdlIf -l | grep -E 'IOUserClientClass|NativeSandboxGrantProcess|BSD Name|awdl'

# 3. Confirm en0 Apple80211 AWDL gating and runtime sysctls (wait/trigger sharingd or wifip2pd)
sysctl machdep.piano_wifi_awdl_stats machdep.piano_wifi_awdl_hw machdep.piano_wifi_awdl_mtu machdep.piano_wifi_awdl_dp_mode

# 4. Inspect kernel bring-up log
dmesg | grep -E 'PianoWifi.*awdl|PianoWifiAwdl|PianoWifi80211.*awdl' | tail -n 50

# 5. Live AirDrop discoverability test (sharingd / rapportd / nearbyd)
log show --last 3m --predicate 'process == "sharingd" OR process == "wifip2pd"' --info | grep -iE 'awdl|airdrop|error|fault|den' | tail -n 60
```

### 4.5 Zero-Risk Rollback

- **Runtime / Boot-arg rollback (zero recompile)**: remove `piano-wifi-awdl=1` (or pass `piano-wifi-awdl=0`) — all AWDL runtime allocation, `PianoWifiAwdlIf` / `awdl0` attachment, `WifiApple80211` bit 32, Monitor VDEV, and P2P ROC paths become completely inert.
- **Source rollback**: `git -C "$SRC" apply -R /tmp/piano_wifi_native_awdl_v1.patch` (verified `REVERSE_CHECK_EXIT=0`).
