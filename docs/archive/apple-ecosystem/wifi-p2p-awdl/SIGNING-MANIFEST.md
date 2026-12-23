# Signing & Verification Manifest — Wi-Fi P2P / AWDL, Continuity Probe & Erhai Rebase

- **Build Host**: Debian (`piano@piano-debian`, Linux `aarch64` glibc)
- **Debian Working Directory**: `~/piano-macos-build/apple-ecosystem/wifi-p2p-awdl/`
- **Windows Docs Directory**: `D:\piano-macos\docs\apple-ecosystem\wifi-p2p-awdl\` (sources, patches & docs only; **zero compiled binaries stored in Windows repo**)
- **Target Runtime**: Xiaomi Pad 8 Pro (`piano`, SM8750, WCN7860, macOS 27.3 `26C5035r`, `arm64e`)

---

## 1. Cross-Compiled & 4 KiB Signed `arm64e` Mach-O Binary

### `piano-continuity-probe`
- **Debian Output Path**: `~/piano-macos-build/apple-ecosystem/wifi-p2p-awdl/piano-continuity-probe`
- **Target Install Path on Tablet (Staging)**: `/usr/local/bin/piano-continuity-probe` (`root:wheel`, `0755`, outside Git)
- **Signing Identifier**: `org.unixnu.piano.continuity-probe`
- **Binary Byte Size (`stat -c '%s'`)**: `70688` bytes
- **CDHash (SHA-256 truncated, 40 hex)**: `966048c30034c8f3dbe202160cd38cb71ed95b32`
- **Binary SHA-256 (`piano-continuity-probe`)**: `7634421a16bf7d80dd4d82fadc1cae65842aac55b24eb10587ccc50d9bea010f`
- **Entitlements SHA-256 (`piano_continuity_probe.entitlements.plist`)**: `2c7d5bbdca07b6cbf690abc107f84ddbb669c07dffd636f13e745b4ea318790e`
- **Mach-O Verification**:
  - `file piano-continuity-probe`: `Mach-O 64-bit arm64e (caps: PAC01) executable, flags:<NOUNDEFS|DYLDLINK|TWOLEVEL|PIE>`
  - `LC_BUILD_VERSION`: `platform=1` (`macOS`), `sdk=26.1.0`, `minos=27.0.0`
  - `sign_macho_4k.py --verify`: `OK id=org.unixnu.piano.continuity-probe cdhash=966048c30034c8f3dbe202160cd38cb71ed95b32 flags=0x2 plat=0 nSpec=7 pages=13 slots=['0x0', '0x2', '0x5', '0x7', '0x10000']`
  - Embedded slots: `0x0` (`CodeDirectory v0x20400`, `4096 B` pages), `0x2` (`Requirements`), `0x5` (`XML Entitlements 0xFADE7171`), `0x7` (`DER Entitlements 0xFADE7172`), `0x10000` (`CMS BlobWrapper`)
  - Entitlement keys verified (`plistlib`): `com.apple.developer.networking.multicast`, `com.apple.private.network.socket-delegate`, `com.apple.private.security.no-container`

### Exact Build & Sign Commands (Debian)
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

---

## 2. TrustCache Append Verification (Non-Destructive `/tmp/` Copy)

- **Baseline TrustCache Used**: `~/piano-macos-build/Snapdragon8Elite-Hackintosh/out/v13.20-erhai-r2-trustcache/kernel.macho.trustcache`
  - Baseline SHA-256: `2b18632a9d3e1921609a637ca78614cee71bc8553820f13dfc2bba915578656b`
- **Verification Output (`/tmp/test-v2-continuity.trustcache`)**:
  ```bash
  cp ~/piano-macos-build/Snapdragon8Elite-Hackintosh/out/v13.20-erhai-r2-trustcache/kernel.macho.trustcache /tmp/base-r2.trustcache
  python3 ~/piano-macos-build/unixnu-research/UniXNU/scripts/trust-append-module.py \
    /tmp/base-r2.trustcache \
    /tmp/test-v2-continuity.trustcache \
    966048c30034c8f3dbe202160cd38cb71ed95b32
  ```
  - Output: `/tmp/test-v2-continuity.trustcache: 18 -> 19 modules, last has 1 hashes`
  - Test TrustCache SHA-256: `e38c49ac87832889297e242f4cc0788c65896786c6c1a54d77561012216e6c5c`

*(For final image packaging, include CDHash `966048c30034c8f3dbe202160cd38cb71ed95b32` in `trust-append-module.py` alongside the other staged Apple Ecosystem userspace binaries.)*

---

## 3. Host Unit Tests, Patch Dry-Runs & Source Checksums

| File / Artifact | Location | SHA-256 | Verification Gate |
|---|---|---|---|
| `awdl_owl_proto.h` | Debian & Windows | `69bf5a4b0b3c98ac8cc837b634c6190f0f785f19fa72eced33346f9ab0015a41` | Tested via `wifi_p2p_awdl_host` |
| `wifi_p2p_awdl_host.cpp` | Debian & Windows | `7cfffdffb0a41432147593bbd557e3ecc5fc2c67956eef5abbf06bc36387a166` | `wifi_p2p_awdl_host: ALL TESTS PASSED` (ASan+UBSan) |
| `wifi_p2p_awdl_host` | Debian only | `8486e66205d3a9bb0f8fd0766a965636e64c15ec29313424cd22e25faa7e6b62` | Executed on Debian |
| `piano_continuity_probe.c` | Debian & Windows | `2d0d90393c76f2e09c4b924debfa790211e50f6388d1ef792599f84cf1b05865` | `--self-test` (ASan+UBSan) + `arm64e` compile |
| `piano_continuity_probe_host` | Debian only | `e629e2a855c46daf91950dbf19293382f6661440c233e01f8562b5833ad452bf` | `piano_continuity_probe --self-test: ALL TESTS PASSED` |
| `piano_wifi_awdl_prep.patch` | Debian & Windows | `a38a330fe5bf02dbbc9601e0ce538ed877d849fbcd66432967d2ce37f379c7d5` | `patch -p1 --dry-run` + `git apply --check` clean; ASan+UBSan `apple80211_host` + `wifi_apple80211_scan_stress_host` passed |
| `piano_wifi_erhai_identity_skywalk.patch` | Debian & Windows | `6fb3d9dc6c92f8a0fda681cc4e0ed08bc4ecf8e14a3ab748dcd4c461950972e6` | Standalone & stacked `patch -p1 --dry-run` / `git apply --check` clean; all 16 `PianoWifi/tests/*_host` ASan+UBSan tests + `derive_wifi_address()` + `build-native-kext.py` (`PianoNullEthernet`/`PianoWifi`/`PianoWifiEthernet`) + `check-kext-stack.py` + `check-kext-imports.py` (`kernel-k27-0066-native.macho`) passed (`0 unresolved`) |
| `WIFI-P2P-AWDL-DESIGN.md` | Debian & Windows | `7321c2feee803b1a2aab04d2cf26f3477738316c3752c7c9965d696c22329992` | Design & audit parity verified; zero old 8pro commit hashes |

### Exact Host & Patch Verification Commands
```bash
clang++ -std=c++17 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  wifi_p2p_awdl_host.cpp -o wifi_p2p_awdl_host && ASAN_OPTIONS=detect_leaks=0 ./wifi_p2p_awdl_host

clang -std=c11 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  piano_continuity_probe.c -o piano_continuity_probe_host && ASAN_OPTIONS=detect_leaks=0 ./piano_continuity_probe_host --self-test

SRC=~/piano-macos-build/Snapdragon8Elite-Hackintosh
DIR=~/piano-macos-build/apple-ecosystem/wifi-p2p-awdl
git -C "$SRC" apply --check "$DIR/piano_wifi_awdl_prep.patch"
git -C "$SRC" apply --check "$DIR/piano_wifi_erhai_identity_skywalk.patch"
```
