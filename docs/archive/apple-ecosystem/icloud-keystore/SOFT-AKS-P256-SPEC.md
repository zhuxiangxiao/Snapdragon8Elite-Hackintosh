# SoftAKS NIST P-256 / AES-256-GCM / Persona Keybag Specification (`piano`, macOS 27.3 `26C5035r`, M3)

> **Sole External Reference Policy**: Architecture and board identity conventions follow `https://github.com/yzddmr6/onepluspad-2pro-macos` (`erhai v0.7.1`, commit `70bcdae`), `D:\piano-macos\docs\adr\ADR-002-keystore-auth-boundary.md`, and direct disassembly of the target OS image (`kc273-mac17j.bin` `com.apple.driver.AppleSEPKeyStore` and `AppleKeyStore.framework`).

---

## 1. Pure-Software Non-SEP Architectural Boundary

On Xiaomi Pad 8 Pro (`piano`, SM8750) running native macOS 27.3 (`26C5035r`), there is **no Apple Secure Enclave Processor (SEP)**. M3 transitions `AppleKeyStore` (`KeyStoreStandIn.cpp`) from a legacy hash-stream symmetric mock into a **VirtualMac-grade SoftAKS** cryptographic engine (`soft_aks_crypto.h` / `SoftAksCrypto.h`), explicitly separating **software ecosystem primitives** from **hardware SEP-exclusive capabilities**:

| Capability Tier | Examples | M3 SoftAKS Behavior |
|---|---|---|
| **Pure-Software Keystore & Crypto** (Supported) | Apple ID (`akd`), iCloud Drive (`cloudd`/`bird`), iCloud Keychain / Octagon / CKKS (`secd`), HomeKit (`homed`/`willowd`), iServices (`identityservicesd`/`imagent`/`apsd`), AirDrop/Continuity (`sharingd`/`rapportd`), CTK/Security EC & symmetric RefKeys | **Full cryptographic execution**: persistent ECID-derived key hierarchy, `UKB2` v1/v2 user & persona keybags, real NIST SP 800-38D AES-256-GCM AEAD, NIST P-256 (`secp256r1`) keygen/ECDH, RFC 6979 deterministic ECDSA (`osgn`), ECIES (`oece`/`oecd`/`oect`), and software System P-256 (`oskgp`/`osks`/`osko`) |
| **Hardware SEP / Apple Root CA Exclusives** (Strict Boundary) | Hardware BAA (`Badger` / Sik attestation `oa`, `oska`, `oskc2`), hardware SEP GID key wrapping, Secure Element Apple Pay / ADP hardware recovery | **Clean policy fail (`kAksUnsupported` `0xe00002c7`)** after request validation; never fabricates forged Apple Root CA certificates and never deadlocks callers |
| **Auth / Lockout / FileVault UI Isolation** (`ADR-002`) | `coreautha`, `coreauthd`, `SecurityAgent`, `AuthorizationHost`, `authd`, `loginwindow`, `opendirectoryd`, `keybagd` | **Unchanged strict isolation**: hard-blocked daemons refused (`kIOReturnNotReady`), `coreautha`/`coreauthd` pinned to read-only state & `machdep.piano_aks_auth` modes `0..5` |

---

## 2. Verified `kc273` (`AppleSEPKeyStore`) & `AppleKeyStore.framework` Contracts

Direct binary inspection of `kc273-mac17j.bin` (`com.apple.driver.AppleSEPKeyStore`, `__TEXT_EXEC` `0xfffffe0009a734f0..0xfffffe0009ab7f9c`) and `dyld_shared_cache_arm64e.01` (`AppleKeyStore.framework`, `__TEXT` `0x187DFC000..0x187E89720`) verified:

1. **Key Types (`___der_key_type` `'kt'`)**:
   - Observed in `_aks_ref_key_verify_sig` (`0xfffffe0009a74f3c`), `_aks_ref_key_get_public_key` (`0xfffffe0009a751d4`), and Swift reflection metadata `__swift5_fieldmd` (`0x187e853c4`: `['sym', 'curve25519', 'curve25519Wrap', 'ed25519', 'ecP256', 'pkaP256', 'attestation', 'ecP384', 'pkaP384', 'kyber768', 'kyber1024', 'invalid']`):
     - `kt == 1`: Symmetric 256-bit key (`kKeyTypeSym`, default when `'kt'` omitted or `0`).
     - `kt == 3`: Ed25519 (`32 B` public key, `64 B` signature).
     - `kt == 4` (`ecP256`) and `kt == 5` (`pkaP256`): NIST P-256 (`_ccec_cp_256`).
     - `kt == 7` / `8`: NIST P-384 (`_ccec_cp_384`).
   - `_aks_ref_key_get_public_key` reads `'pub'` inside the `'rk'` DER dictionary: if `32` bytes (compact), expands to `65` bytes; if `65` bytes (`0x04 || X || Y`), returns it directly.

2. **RefKey DER Tag Strings (`___der_key_*`, UTF-8 `0x0c` keys inside `0x31` SET / `0x30` SEQUENCE pairs)**:
   - Core envelope: `o` (operation), `bh` (bag handle), `bc` (bag class), `d` (data/sealed secret), `ad`, `pd`, `ed` (external data), `tag`, `acmh`, `ag` (access groups), `p`, `salt`, `f`, `id`, `pub` (public key), `kt` (key type), `kv` (key version), `kid` (16B key UUID), `rk` (ref key dict), `ro` (raw output flag), `dbh` (dst bag handle), `gp` (graceperiod).
   - ECIES / System Key tags: `si`, `si2`, `tsi`, `tsi2`, `ecdhi`, `ecdhs`, `tecdhs`, `skt`, `skg`, `skcs`, `sko`, `skos`, `tf`.
   - `_ref_key_op_der_to_enum` (`0xfffffe0009ab6b8c`) operations `1..30`: `oe`, `od`, `odel`, `oc`, `ocwe`, `osgn`, `oskc`, `ow`, `ouw`, `ock`, `oa`, `osa`, `osc`, `ogss`, `oga`, `orwk`, `ovk`, `oska`, `oskc2`, `oskgp`, `osko`, `osks`, `oece`, `oecd`, `oect`, `etk`, `ocww`, `oke`, `okd`, `skck`.

3. **UserClient Selectors (`handleUserClientSelector`)**:
   - Bag lifecycle: `sel=2` (`create`), `sel=3` (`save`), `sel=4` (`unload`), `sel=5` (`set_system`), `sel=6` (`load`), `sel=7` (`lock_state`), `sel=10/11` (`wrap`/`unwrap`), `sel=12/13` (`unlock`/`lock`), `sel=14` (`get_system`), `sel=16` (`internal_state`), `sel=17/35` (`device_state` / `extended`), `sel=23` (`bag_uuid`), `sel=31` (`get_config`), `sel=40` (`generation`), `sel=43` (`ref_key_op`), `sel=84` (`fv_multiplexer` / `op=0x1a` SIDP 25B DER), `sel=160` (`cache_flow`).
   - Persona keybag management: `sel=96` (`aks_keybag_persona_create`), `sel=97` (`aks_keybag_persona_list`), `sel=98` (`aks_keybag_persona_delete`), `sel=117` (`aks_keybag_persona_create_with_flags`).

---

## 3. Standalone Cryptography Design (`soft_aks_crypto.h`)

`soft_aks_crypto.h` (`BSD-2-Clause-Patent`, freestanding C++17, zero external dependencies, zero heap allocations in cryptographic primitives) implements:

1. **Constant-Time Primitives**:
   - `ct_wipe`, `ct_equal`, `ct_cmov_words`, `ct_cswap_words`, RAII `SecretBuf<N>`.
2. **SHA-256, HMAC-SHA-256, ANSI X9.63 SHA-256 KDF**:
   - Standard FIPS 180-4 SHA-256 (`108 B` `Sha256Ctx`), `HmacSha256Ctx`, and big-endian counter-mode `x963_kdf_sha256` (`ctr = 1, 2, ...`).
3. **NIST SP 800-38D AES-256-GCM AEAD**:
   - AES-256 block cipher (`rk[60]`, `kAesSbox[256]`) + bit-by-bit constant-time `GF(2^128)` `gf128_mul` (no secret-indexed S-box/GHASH lookup tables) supporting arbitrary IV/AAD/plaintext lengths (`12 B` fast path and general GHASH `J0` path).
   - `aes256_gcm_open` authenticates `tag` in constant time before decrypting and scrubs `ptOut` on failure.
4. **NIST P-256 (`secp256r1`)**:
   - **CIOS Montgomery Arithmetic** (`mont_mul`, `mont_pow`): shared 8x`uint32_t` little-endian limb engine for both prime field $\mathbb{F}_p$ (`p0_inv = 0x00000001u`) and scalar field $\mathbb{F}_n$ (`n0_inv = 0xee00bc4fu`), plus constant-time Fermat inversion ($a^{p-2} \bmod p$ and $a^{n-2} \bmod n$).
   - **Complete Projective Addition** (`proj_add_mont`): Bosma–Lenstra / Renes–Costello–Batina complete addition law for short Weierstrass curves with $a = -3$ — handles $P = O$, $Q = O$, $P = Q$, and $P = -Q$ uniformly with **zero secret-dependent branches**.
   - **Constant-Time Scalar Multiplication** (`proj_scalarmul_mont`): 256-iteration Montgomery ladder using branchless `proj_cswap`.
   - **Strict Validation**: `p256_scalar_is_valid` enforces $1 \le d < n$; `p256_pubkey_validate` enforces `0x04` prefix, $x < p$, $y < p$, and $y^2 \equiv x^3 - 3x + b \pmod p$.
5. **RFC 6979 Deterministic ECDSA (`osgn`) & Verify**:
   - `rfc6979_drbg_gen` produces deterministic candidate nonces $k$ via HMAC-SHA-256 DRBG, normalizes $s$ to canonical **low-$S$** ($s \le (n-1)/2$), and encodes minimal ASN.1 DER `SEQUENCE { INTEGER r, INTEGER s }` (`<= 72 B`).
   - `p256_ecdsa_decode_der` rejects negative integers, non-minimal leading zeros, out-of-range $r, s$, and trailing bytes.
6. **ECDH (`ock`) & ECIES (`oece`/`oecd`/`oect`)**:
   - `p256_ecdh` validates both local scalar and peer `65 B` point, returning the `32 B` big-endian $X$ coordinate.
   - `p256_ecies_encrypt`/`decrypt` derives ephemeral $(k_{\text{eph}}, R_{\text{eph}})$, runs `X9.63-SHA256(ECDH_X, si || si2)` to obtain `32 B` AES-256 key + `12 B` GCM IV (XORed with optional `ecdhi`), binds `R_eph[65]` in GCM AAD, and outputs `R_eph[65] || ct || tag[16]` (`81 B` overhead).
7. **Kernel Stack Frame Protection**:
   - Heavy primitives (`sha256_compress`, `aes256_gcm_seal/open`, `mont_mul/pow`, `proj_add_mont`, `proj_scalarmul_mont`, `p256_ecdsa_sign/verify_raw`, `p256_ecies_encrypt/decrypt`) carry `SOFT_AKS_NOINLINE`, preventing compiler frame merging inside `arm64e` kernel compilation (`< 2048 B` XNU stack frame gate).

---

## 4. RefKey Blob v2 & Persona Keybag Persistence

### 4.1 RefKey Blob v2 (`kv = 2`)
- **Sealing Key**: Persistent `deviceKey = SHA256("UniXNU AppleKeyStore v1" || /chosen/unique-chip-id)`. Survives reboot identically so all sealed RefKeys remain valid across restarts without volatile ephemeral keys.
- **AAD Format (`build_refkey_v2_aad`)**:
  - Symmetric (`kt = 1`): `"SAKS2"(5) || le64(bc)(8) || le64(kt)(8) || kid(16)` (`37 B`).
  - P-256 (`kt = 4` or `5`): `"SAKS2"(5) || le64(bc)(8) || le64(kt)(8) || kid(16) || pub(65)` (`102 B`) — cryptographically binds the plaintext `pub` coordinate to `d` so tampering `"pub"` inside `"rk"` fails AES-256-GCM tag verification.
- **Sealed Secret (`d`)**: `nonce[12] || ct[32] || gcm_tag[16]` (`60 B`).
- **DER Output**:
  - `"rk"`: `{ "kv": 2, "kt": kt, "bc": bc, "kid": [16B], ("pub": [65B],) "d": [60B], ("ag": ...) }`
  - Top-level `"oc"` dict: `{ "rk": ..., ("pub": [65B],) ("ed": ...) }`.
- **Legacy Compatibility**: `parseAndUnsealRefKeyBlob` and `openSymDataAuto` transparently accept `kv = 1` (`PianoAKS Stream v1` / `MAC v1`) symmetric blobs while emitting `kv = 2` AES-256-GCM for all new operations.

### 4.2 `sel=43` Operation Matrix

| Op | Key Type | Input DER Keys | Behavior / Output |
|---|---|---|---|
| `oc` | `1` / `4` / `5` | `bc`, `kt`, opt `ed`, `ag` | Generates 32B sym key or P-256 `(priv, pub)`, returns `"rk"` (+ `"pub"` if EC) |
| `ocwe` / `ocww` | `1` | `bc`, `kt=1`, `d` | Creates `kv=2` sym key + AES-256-GCM seals/wraps `d`, returns `{"rk", "d"}` |
| `oe` / `ow` | `1` | `rk`, `d`, opt `ro` | AES-256-GCM seal (`ENC`/`WRP` AAD) -> OCTET STRING or raw |
| `od` / `ouw` | `1` | `rk`, `d`, opt `ro` | Opens `kv=2` AES-256-GCM or `kv=1` legacy stream+MAC |
| `osgn` | `4` / `5` | `rk`, `d` (`1..64 B`), opt `ro` | RFC 6979 low-S P-256 ECDSA DER signature (`70..72 B`) |
| `ock` | `4` / `5` | `rk`, `d` (`65 B` pub), opt `ro` | P-256 ECDH (`32 B` big-endian `X`), validates peer on-curve |
| `oece` / `oecd` / `oect` | `4` / `5` | `rk`/`pub`, `d`, opt `si`/`si2`/`tsi`/`tsi2`/`ecdhi` | P-256 ECIES encrypt / decrypt / transcode (`R_eph[65]||ct||tag[16]`) |
| `oskgp` / `osks` / `osko` | System | opt `skt`, `skg`, `skcs`, `sko`, `d` | Deterministic ECID-derived P-256 system pubkey / ECDSA sign / ECDH |
| `oskc` / `orwk` | `1` / `4` / `5` | `rk`, `bc` / `dbh`, opt `ed` | Reclassifies / re-wraps preserving `kt`, `kid`, `secret`, `pub`, `ag` |
| `ovk` / `odel` | `1` / `4` / `5` | `rk` | Unseals & verifies tag + P-256 curve/scalar validity (`ovk`); validates DER (`odel`) |
| `oa` / `oska` / `oskc2` / `etk` | Any | `rk` / `skt` | Validates request, cleanly returns `kAksUnsupported` (non-SEP attestation boundary) |

### 4.3 `UKB2` v1/v2 & Persona Persistence (`sel=96, 97, 98, 117` + `sel=16`)
- **`UKB2` v1 (`24 B`, `personaCount == 0`)**: Preserved bit-for-bit (`"UKB2" | ver=1 | uid | 0 | tag[8]`) for backward compatibility with existing `applekeystored` state and host regression tests.
- **`UKB2` v2 (`32 + 16*N B`, `personaCount >= 1`)**: `"UKB2" | ver=2 | uid | count | uuids[N*16] | HMAC_SHA256(deviceKey, "UKB2-P" || body)[0..16]`. Restores attached persona UUIDs on `loadBag (sel=6)` -> `setSystem (sel=5)` across reboots.
- **Persona Selectors**:
  - `sel=96` (`personaCreate`, `kCapBags`): attaches 16B UUID (raw 16B or DER `0x04 0x10 <16B>`) to system/staging/user bag (idempotent, max 16 per bag).
  - `sel=117` (`personaCreateWithFlags`, `kCapBags`): 4-scalar variant attaching 16B UUID.
  - `sel=97` (`personaList`, `kCapBags | kCapKeys`): emits `N * 16 B` concatenated UUIDs; `secd` restricted to system `0` or own UID (`cross-UID` -> `kAksNotFound`).
  - `sel=98` (`personaDelete`, `kCapBags`): removes 16B persona UUID (`kAksNotFound` if absent).
- **Internal State (`sel=16`)**: Validated 0-scalar/0-input invocation returns `encodeDeviceState` DER; mismatched arg counts continue returning `kAksError`.

---

## 5. Implementation & Verification Status

### 5.1 Completed Before Debian (`piano-debian`) Outage
- **Target OS Contract Audit (`kc273-mac17j.bin` & `dyld_shared_cache_arm64e.01`)**: Verified `kt=1/3/4/5/7/8`, `___der_key_*`, `sel=43` ops `1..30`, `sel=84`, `sel=16`, and `sel=96/97/98/117`.
- **Live Debian Baseline Audited**: `$SRC/package/ARMPlatformStandIn/KeyStoreStandIn.cpp` (`2330` lines, `87012` B, SHA-256 `5c0424d3b3dc3470cc1ca0847937975b75bbfabac22add4b367c8d64fa68d41f`) and `tests/keystore_test.cpp` (`919` lines, `47283` B, SHA-256 `893b798712c4c86ffedf56d26f5b58ecc0c7d42d382e328bbb8c5f3ff694473c`) already contain M2 (`sel=84 op=0x1a`, `homed`/`willowd`, `isEcosystemServiceProcess`, `AksOpenedEco`).
- **Header (`soft_aks_crypto.h`)**: Authored (`58899` B, LF); passed initial `/tmp/quick_crypto_check` (`clang++ -std=c++17 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all ... -lcrypto` with `ASAN_OPTIONS=detect_leaks=0`) and freestanding XNU `arm64e` compilation (`build-native-kext.py test_softaks` -> `1 object(s)`).
- **Prototype Transformer**: Earlier `apply_m3_ks.py` prototype built and passed existing M1–M2 `keystore_test` under Clang `-O2` and `-O1 -fsanitize=address,undefined` in `/tmp/ks_m3_work`.

### 5.2 Blocked Pending Debian (`piano-debian`) SSH Restoration
Debian (`piano-debian` port 22) timed out starting ~`2026-12-09T13:31Z` (confirmed `Connection timed out` on re-probe at `2026-12-09T13:36:32Z`). The following gates remain pending until Debian `piano-debian` is reachable again:
1. Upload and run `soft_aks_p256_host.cpp` (`clang++` `-O2` + ASan/UBSan `-lcrypto`).
2. Re-run updated `apply_m3_ks.py` (with `[[maybe_unused]] kUserBlobBytes`, `personaList` cross-UID `hasCap(kCapBags)` gate, and M3 P-256/Persona tests in `tests/keystore_test.cpp`) and pass `tests/run-keystore-host.sh`.
3. Build full `ARMPlatformStandIn` via `build-native-kext.py`, pass `check-kext-imports.py` (`0 unresolved`), verify `< 2048 B` max stack frame via `check-kext-stack.py` + `llvm-objdump -d`, generate `keystore_standin_soft_aks_m3.patch`, and pass `git apply --check` + `patch --dry-run`.
4. Clean up `/tmp/` scratch files on Debian, update `ICLOUD-KEYSTORE-DESIGN.md`, and verify Windows<->Debian LF SHA-256 parity across all deliverables.
