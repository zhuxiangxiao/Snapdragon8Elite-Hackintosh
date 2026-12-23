# Per-Unit Platform Identity, `DRID` v2 & Apple Silicon V3 NVRAM (`piano-macos` M3)

> **Milestone**: Apple Ecosystem **M3** — Pure-Software Non-SEP Per-Unit Identity (`piano`, SM8750, macOS 27.3 `26C5035r`, `Mac17,11` / `K114cAP`).  
> **Sole External Reference**: [`yzddmr6/onepluspad-2pro-macos`](https://github.com/yzddmr6/onepluspad-2pro-macos) (`erhai v0.7.1`, commit `70bcdae`, local read-only `reference/onepluspad-2pro-macos`).  
> **License**: `BSD-2-Clause-Patent`. Zero proprietary blobs, zero private device identifiers, and zero compiled binaries are stored in Windows Git.

---

## 1. Debian Live Audit (`ArmDTPlatform`, `IONVRAM`, `IOPlatformExpert`, M2 Stacking)

Direct read-only inspection of live Debian (`piano-debian`) build sources established five exact architectural facts:

### 1.1 `ArmDTPlatform` Already Excludes `/options`
- Audited `$SRC/out/k273/armdt-patched/ArmDTPlatform.cpp` against `ArmDTPlatform.cpp.orig` (`diff -u`):
  - Lines `145-148`: `ArmDTPlatform::excludeList()` **already returns `"('options')"`**, matching `reference/onepluspad-2pro-macos/kernel/patches/xnu-12377.121.6/platform/armdt-options.patch`.
  - Lines `150-162`: `ArmDTPlatform::hasNVRAMProxy()` checks only `/chosen/nvram-bank-size` (`4` bytes) and `/chosen/nvram-proxy-data` (`length != 0`). Despite the historical `"CHRP NVRAM proxy"` log string at line `231`, `ArmDTPlatform` accepts both CHRP and Apple Silicon V3 (`'NVV3'`) proxy payloads.
  - Because `/options` is excluded from generic DT nub deletion, `IOPlatformExpertDevice::createNVRAM()` reliably publishes `IODTNVRAM` on `/options` (`gIOOptionsEntry`).

### 1.2 `IODTNVRAM`: Critical Difference Between CHRP (`devicetree.py`) and V3 (`'NVV3'`)
Audited `$XNU/iokit/Kernel/{IONVRAM.cpp,IONVRAMV3Handler.cpp,IONVRAMCHRPHandler.cpp}` and `$RES/UniXNU/scripts/unixnu/devicetree.py`:

| Property / Behavior | Live Debian `devicetree.py::empty_nvram_proxy()` (CHRP) | Apple Silicon V3 (`'NVV3'`, `erhai` `DarwinBundle.c` / `devicetree.py`) |
|---|---|---|
| Format selection (`IONVRAM.cpp:1597-1603`) | Fallback when `IONVRAMV3Handler::isValidImage()` is `false` | Selected first when `header->name == 'NVV3'` (`0x4E565633` LE -> bytes `3VVN`) and `version == 1` |
| Bank geometry | `8192` B (`0x70` CHRP header + `adler32(image[20:])` + `common` `2064` B + `free` `6096` B) | `65536` B (`24`-B `v3_store_header`: `system_size=0x4000`, `common_size=0xC000`, `0xFF` free tail) |
| Required `/chosen` DT properties | `nvram-bank-size`, `nvram-bank-count`, `nvram-current-bank`, `nvram-proxy-data` | Same 4 properties **PLUS `/chosen/nvram-raw` (`<u32 0>`)** |
| Missing `/chosen/nvram-raw` outcome | N/A (`IONVRAMCHRPHandler` does not read `nvram-raw`) | **`IONVRAMV3Handler::getNVRAMProperties()` (`IONVRAMV3Handler.cpp:327`) fails -> `panic("IONVRAMV3Handler creation failed\n")` (`IONVRAM.cpp:1599`)!** |
| Variable GUID preservation | **LOSSY for EFI GUIDs**: `IONVRAMCHRPHandler::unserializeVariables()` (`560-564`) assigns every `common` variable `gAppleNVRAMGuid` (`7C436110-...`) without calling `parseVariableName()` | **EXACT**: `IONVRAMV3Handler::unserializeVariables()` (`730-738`) stores `v3Entry->header.guid` (`4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14`) directly as `4D1EDE05-...:MLB` / `...:ROM` (`OSData`, IEEE CRC-32) |

**Design Consequence**:
1. `piano_identity_gen.py` supports **both** verified NVRAM formats (`v3` and `chrp`) faithfully for host inspection, round-trip testing, and compatibility.
2. When `make-piano-adt.py` injects per-unit NVRAM (`--identity-bin`, `--mlb`, or `--nvram-v3`), it **must** switch `/chosen/nvram-proxy-data` to `65536`-byte `'NVV3'`, update `/chosen/nvram-bank-size = 65536`, and write **`/chosen/nvram-raw = <u32 0>`** so XNU boots cleanly without panicking and preserves `4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:{MLB,ROM}`. When M3 flags are omitted, `devicetree.py`'s `8192`-byte CHRP proxy stays unchanged for 100% backward compatibility.

### 1.3 `IOPlatformExpertDevice::generatePlatformUUID()` & `udid-version = 2`
- Audited `$XNU/iokit/Kernel/IOPlatformExpert.cpp:2231-2354`:
  - **Serial Number (`2235-2242`)**: `IOPlatformExpertDevice::configureDefaults()` reads root `/serial-number` and publishes `IOPlatformSerialNumber` (`kIOPlatformSerialNumberKey`).
  - **`IOPlatformUUID` on ARM64 (`2278-2316`, `#if !defined(__x86_64__)`)**: Computed deterministically as RFC 4122 **UUIDv5 (SHA-1)** over namespace `A6DD4CCB-B5E8-4AF5-ACDD-B6DC6A0542B8` + `/chosen/unique-chip-id` (`8` B LE) + `/chosen/chip-id` (`4` B LE).
  - **`platform-uuid` ADT property (`2334-2345`)**: `/options/platform-uuid` is inside the `#else` (`__x86_64__`) fallback branch; `/chosen/platform-uuid` is **not** consumed by ARM64 XNU (`grep -rn "platform-uuid"` across `$XNU/iokit/` and `$XNU/bsd/` hits only `IOPlatformExpert.cpp:2338`). Accordingly, `make-piano-adt.py --platform-uuid UUID|auto` writes `/chosen/platform-uuid` (`16` bytes) only when explicitly requested, while `piano_identity_gen.py` computes both the `piano`-namespaced UUIDv5 and the exact live XNU ARM64 `IOPlatformUUID`.
  - **`udid-version = 2`**: `$SRC/docs/identity.md` §9 documents MobileGestalt's missing `udid-version` fallback (`missing value for property udid-version`) waiting on Wi-Fi MAC (`92` waits over boot). Setting `[adt.product.u32] "udid-version" = 2` in `configs/k273-adt.toml` (matching `onepluspad-2pro-macos/boards/erhai/board.toml:47`) directs `libMobileGestalt` to compute `UniqueDeviceID` v2 from `/chosen/{chip-id,unique-chip-id}`.

### 1.4 M2 Stacking Compatibility (`piano_wifi_erhai_identity_skywalk.patch`)
- Audited `docs/apple-ecosystem/wifi-p2p-awdl/piano_wifi_erhai_identity_skywalk.patch:985-1064` against live `$SRC/tooling/adt/make-piano-adt.py`:
  - M2 modifies lines `6-7`, `92`, `115`, `150`, and `166` of `make-piano-adt.py`, adding `wifi_address()`, `derive_wifi_address()`, `--wifi-address-file`, `--no-wifi-address`, and `/chosen/mac-address-wifi0`.
  - `adt_per_unit_identity_m3.patch` uses strictly disjoint hunks and guards `--wifi-address-file` (`if not any('--wifi-address-file' in opt ...)`) so:
    1. M3 applies cleanly on live `$SRC` (`git apply --check` and `patch --dry-run` exit `0`),
    2. M2 and M3 stack identically in **both** application orders (`M2->M3` and `M3->M2`, `diff -u` = `0`),
    3. Precedence stays unified: `--wifi-mac` > `--wifi-address-file` > `--identity-bin` (`IDENTITY.BIN`) > M2's `private/wifi-address` / `derive_wifi_address()` > `configs/k273-adt.toml` fallback.

---

## 2. Deliverable Inventory & Exact SHA-256 Parity (Windows <-> Debian)

| File | Role | SHA-256 (`D:\piano-macos\docs\apple-ecosystem\platform-identity\` == Debian) |
|---|---|---|
| `piano_identity_gen.py` | Pure-stdlib `DRID` v2 generator/validator + invariance guard + RFC 4122 `platform-uuid` + dual `'NVV3'`/`CHRP` NVRAM packer | `74a1bf7b9fd38236342d2ddeca080b30b9d01cb08d69fcbcda357be69720bbeb` |
| `adt_per_unit_identity_m3.patch` | Patch for `configs/k273-adt.toml` (`udid-version = 2`) & `tooling/adt/make-piano-adt.py` (`--identity-bin`, `--serial-number`, `--mlb`, `--wifi-mac`, `--wifi-address-file`, `--platform-uuid`, `--nvram-v3`) | `f0c5cc0058735ce1636afa58e822230f5101efe52ba0a2906b9854ef16983d16` |
| `identity_v2_nvram_host.c` | C11 ASan+UBSan test compiled with `DarwinBundle.c` (`-DDARWIN_IDENTITY_HOST_TEST`) verifying `DRID` v2 & byte-for-byte `'NVV3'` cross-parity | `66ea0385f4dd86753415e022c0d4bb46d8ad78aaaa1189df7992686d8c1719ee` |
| `piano_identity_host.py` | Python host suite (`DRID` v2, invariance guard, `NVV3`/`CHRP`, C11 `--cross`, isolated `/tmp/` `make-piano-adt.py` + M2+M3 stacked ADT smoke tests) | `2424429c1fffdad6b6ae029a1cc07ded66bb4760aa12ac0cf6af18140353de56` |
| `PLATFORM-IDENTITY-DESIGN.md` | This design & verification record | *(self — see Debian `sha256sum`)* |

---

## 3. Binary Layouts

### 3.1 64-Byte `DRID` v2 `IDENTITY.BIN` (`EFI/DARWIN/IDENTITY.BIN`)
Exact layout matching `onepluspad-2pro-macos/boot/darwin/DarwinBundle.c::darwin_identity_parse()`:
```text
Offset  Size  Field
0x00     4    Magic: "DRID"
0x04     2    Version (u16le): 2
0x06     2    Reserved: 0x0000
0x08     8    ECID (u64le, non-zero -> /chosen/unique-chip-id)
0x10     6    Wi-Fi MAC / NVRAM ROM (unicast !(b[0] & 1), non-zero -> /chosen/mac-address-wifi0 & 4D1EDE05-...:ROM)
0x16     6    Reserved: zeros
0x1C    10    Serial Number (10 uppercase ASCII [0-9A-Z]; generated with Crockford Base32 -> /serial-number)
0x26    17    MLB (17 uppercase ASCII [0-9A-Z]; generated with Crockford Base32 -> /mlb-serial-number & 4D1EDE05-...:MLB)
0x37     5    Reserved: zeros
0x3C     4    IEEE 802.3 CRC-32 (u32le over bytes 0x00..0x3B)
```

### 3.2 Apple Silicon V3 (`'NVV3'`) NVRAM Bank (`65536` Bytes)
- **Store Header (`24` B)**: `name = 0x4E565633` (`'NVV3'`, bytes `3VVN`), `size = 65536`, `generation = 1`, `state = 0`, `flags = 0`, `version = 1`, `reserved1 = 0`, `system_size = 0x4000`, `common_size = 0xC000`.
- **Variable Header (`36` B)**: `startId = 0x55AA`, `state = 0x7F` (`VAR_ADDED`), `reserved = 0`, `attributes = 0`, `nameSize = len(name)+1`, `dataSize = len(val)`, `guid = 16B RFC 4122` (`4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14` for `MLB`/`ROM`), `crc = CRC32(val)`, followed by NUL-terminated UTF-8 name, raw value bytes, and `0xFF` fill to end of bank.
- **Required Companion Property**: `/chosen/nvram-raw = <u32le 0>`.

---

## 4. Verification Ledger (Observed on Debian `piano-debian`)

1. **Patch Dry-Run on Live `$SRC` (Read-Only)**:
   - `git -C $SRC apply --check .../adt_per_unit_identity_m3.patch` -> `EXIT=0`
   - `patch -d $SRC -p1 --dry-run < .../adt_per_unit_identity_m3.patch` -> `checking file configs/k273-adt.toml`, `checking file tooling/adt/make-piano-adt.py`, `EXIT=0`
   - Stacked `git apply` (`M2->M3` and `M3->M2` in `/tmp/m3-stack-test/`) -> `GIT APPLY STACKED BOTH ORDERS IDENTICAL`
2. **C11 ASan + UBSan Host Test (`clang`, `-Wall -Wextra -Werror`)**:
   - `ASAN_OPTIONS=detect_leaks=0 ./identity_v2_nvram_host` -> `identity_v2_nvram_host: PASS checks=392058`
3. **Python + C11 Cross-Compatibility + Isolated `/tmp/` ADT Smoke Suite**:
   - `python3 piano_identity_host.py --c-host-bin ./identity_v2_nvram_host --src $SRC --research $UNIXNU_RESEARCH` ->
     - `[C11] identity_v2_nvram_host: PASS checks=522953 cross=byte-identical`
     - `[ADT M3] unit=72XAMKGEPD mlb=02S21CS5TVFXQ6FN0 ecid=1321540c860d1e2b nvram=NVV3(65536B) PASS`
     - `[ADT M2+M3 Stacked] PASS`
     - `piano_identity_host: PASS checks=122`
4. **Standalone CLI & Edge Case Smoke Check (`/tmp/`)**:
   - Verified `--serial-number C02CLI123456` (`12`-char), `--mlb C02CLIMLB12345678`, `--wifi-mac 02:11:22:33:44:55`, `--nvram-v3` alone, `check-syscfg.py` PASS, and `boot_args.load()` round-trip PASS (`EDGE_CASES_PASS`).

---

## 6. `v13.20-erhai-r3` Single-Volume Integration Feedback (`ROOT_PIANOSYSTEM`)

When invoking `tooling/adt/make-piano-adt.py` on `piano` single-volume `ROOT_PIANOSYSTEM` builds (matching `piano-k27-v13.20-erhai.adt` layout), pass explicit volume UUID flags alongside `--identity-bin`:

```sh
python3 tooling/adt/make-piano-adt.py <out.adt> \
  --unique-chip-id <ECID_HEX> \
  --identity-bin private/IDENTITY.BIN \
  --identity configs/k273-adt.toml \
  --root-volume-uuid 54F9EA64-FF63-466F-B480-8406EF108E21 \
  --systemos-uuid 00000000-0000-0000-0000-000000000000 \
  --data --trust
```

- **Verified in `v13.20-erhai-r3-120hz`**: produced `piano-k27-v13.20-erhai-r3.adt` (`74704` B, `sha256=8ad74b58...`), `udid-version = 2`, `nvram-bank-size = 65536`, `nvram-proxy-data[:4] = b'3VVN'`, `/chosen/nvram-raw = 00000000`, `142` non-M3 properties matched identically, and `piano_identity_host.py` passed `122` assertions.
