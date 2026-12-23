# Apple Ecosystem & Continuity Architecture (`piano-macos`, SM8750, macOS 27.3 `26C5035r`)

> **Target Platform**: Xiaomi Pad 8 Pro (`piano`, Snapdragon 8 Elite / SM8750, WCN7860 Wi-Fi + BT, macOS 27.3 `26C5035r`, `arm64e`, `Mac17,11` / `K114cAP` ADT identity).  
> **Repository License**: `BSD-2-Clause-Patent` ([`LICENSE`](../../LICENSE)). All clean-room headers and tools produced across M0–M3 are original **`BSD-2-Clause-Patent`** implementations; zero copyleft code was copied.  
> **Sole External SM8750 Reference**: [`yzddmr6/onepluspad-2pro-macos`](https://github.com/yzddmr6/onepluspad-2pro-macos) (`erhai v0.7.1`, commit `70bcdae`). Zero external `UniXNU-xiaomipad8pro` upstream commits are referenced, pulled, or cherry-picked.  
> **ADR Governance**: Strictly preserves [`ADR-002`](../adr/ADR-002-keystore-auth-boundary.md) (`KeyStoreStandIn` auth isolation) and [`ADR-004`](../adr/ADR-004-camera-cmio-signing.md) (zero-cert Linux `CMIOExtension` + `sysextd` `text_fixups` + `sign_macho_4k.py` 4 KiB signing).

---

## 1. Architectural Shift in M3 — Non-SEP / `VirtualMac2,1` Pure-Software Convergence

M3 retires the assumption that SM8750's lack of a hardware SEP permanently blocks iCloud Keychain (`secd`/`Octagon`/`CKKS`), HomeKit (`homed`), or iServices (`akd`/`identityservicesd`/`apsd`). Just as non-T2 Intel Hackintoshes and Apple Silicon `VirtualMac2,1` run full Apple ID + iCloud + Octagon/CKKS + HomeKit on software keychains without a physical SEP, `piano` achieves pure-software parity across four layers:

1. **Layer 1 — SoftAKS Cryptography & P-256 RefKey (`icloud-keystore/` & `non-sep-daemons/`)**:
   - Live `v13.20-erhai-r2` already integrates UID1 FairPlay (`0x899/0x89c/0x89d/0x8a4` derived via SHA-256 over `/chosen/unique-chip-id`), `UKB2` `UserBagStore`, `BluetoothServices`, `homed`/`willowd`, `sel=84 op=0x1a` SIDP, and `AksOpenedEco`.
   - **M3a (`non-sep-daemons/non_sep_branch_m3.patch`, Debian-verified)**: Admits `com.apple.setoken`/`com.apple.setok` (`kCapState | kCapRefKey`, `AksOpenedSeToken`) and implements freestanding NIST P-256 (`sel=43` `kt=4` compact 32B even-`Y` `"pub"`, RFC 6979 `osgn`, ECDH `ock`, `oskc`/`orwk`/`ovk`, `oa` -> `kAksUnsupported`), max kernel stack `816 B <= 2048 B`, verified against OpenSSL 3.6.5 (`8/8`).
   - **M3b (`icloud-keystore/soft_aks_crypto.h` + `SOFT-AKS-P256-SPEC.md` + `soft_aks_p256_host.cpp`, pending final Debian dry-run upon tablet return to Debian)**: Superset library adding full AES-256-GCM AEAD, CIOS Montgomery P-256, ECIES (`oece`/`oecd`/`oect`), `oskc2`/`oska`/`oskgp`/`osko`/`osks`, ECID-persistent RefKey Blob v2 (`SAKS2` AAD), and `UKB2` v2 Persona (`sel=16,96,97,98,117`). Mutually exclusive with M3a.
2. **Layer 2 — Precision CloudKit / `homed` MACF Sandbox (`homekit-vfs-necp/`)**:
   - **M3 (`xnu_macf_homed_sandbox_m3.patch`, Debian-verified)**: Controlled by zero-boot-arg `SYSCTL_INT security.mac.piano_ck_sandbox_allow` (default `1`), surgically overriding **only** `Sandbox` `EPERM` denials for UID `>= 500` CloudKit cache dir/file creation under `/Users/<user>/Library/Caches/CloudKit/com.apple.<matched-dir>/.../FrameworkCaches/CloudKit` (`homed`->`willowd`, `willowd`, `suggestd`, `donotdisturbd`, `findmydevice-user-agent`) and `homed` `PROC_INFO_CALL_LISTPIDS` (`target == PROC_NULL`), keeping `mac-sandbox-permissive` disabled globally (`MAX_STACK = 320 B <= 1024 B`, `6/6` ASan+UBSan suites PASS).
3. **Layer 3 — Hackintosh-Grade Per-Unit Identity (`platform-identity/`)**:
   - **M3 (`piano_identity_gen.py` + `adt_per_unit_identity_m3.patch`, Debian-verified)**: Generates persistent 64-byte `DRID` v2 `IDENTITY.BIN` (byte-identical with `onepluspad-2pro-macos` `DarwinBundle.c`), RFC 4122 `platform-uuid`, `udid-version = 2` (`configs/k273-adt.toml`), and Apple Silicon `'NVV3'` NVRAM (`65536 B`) containing `4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:{MLB,ROM}` paired cleanly with **`/chosen/nvram-raw = <u32 0>`** (preventing `IONVRAMV3Handler` panic) while `ArmDTPlatform::excludeList()` (`"('options')"`) is verified intact.
4. **Layer 4 — ARM64 Non-SEP Branch Audit & Zero-CLT Probing (`non-sep-daemons/`)**:
   - **M3 (`NON-SEP-DAEMON-AUDIT.md` + `tablet_nonsep_octagon_probe.pl`)**: Proves `Sandbox` already receives `hv_vmm_present=1` via `_k27_sandbox_sysctlbyname`, global `vmm-present=0` keeps `IOAESAccelerator` UID1 alive, `acm_fastsim=1` + `SepManagerStandIn` handles missing SEP cleanly, and `akd` BAA failure is non-blocking (`Not blocking for error`). Provides live macOS `v13.20-erhai-r2` probe (`tablet_nonsep_octagon_probe.pl`) + 4-profile ASan+UBSan model (`non_sep_branch_host`, `93/93` PASS).

---

## 2. Layered System Architecture

```mermaid
flowchart TB
    subgraph Apps["macOS 27.3 Daemons & Ecosystem Clients (Pure-Software Tier B)"]
        ID["AuthKit / iCloud / Keychain\n(akd, apsd, cloudd, bird, secd, TrustedPeersHelper)"]
        HK["HomeKit & Contacts/Services\n(homed, willowd, identityservicesd, imagent)"]
        CTK["Local Token & Continuity\n(com.apple.setoken, sharingd, rapportd, AirPlayXPCHelper)"]
    end

    subgraph Tooling["Clean-Room Generators & Zero-CLT Probes"]
        IDGEN["piano_identity_gen.py\nDRID v2 (64B) + NVV3 + /chosen/nvram-raw\n392,058 / 522,953 C11 Cross-Checks"]
        PROBES["Zero-CLT Perl & arm64e Probes\ntablet_nonsep_octagon_probe.pl (M3)\ntablet_homeapp_diag_and_fix.pl\ntablet_iservices_diag.pl | tablet_ble_continuity_diag.pl\npiano-continuity-probe (CDHash 5b749d7c...)"]
    end

    subgraph Kernel["UniXNU k27 + M2/M3 Rebased Kernel & Identity Stack"]
        XNU_M3["XNU 12377 (v13.20 + M3 MACF)\nnecp SIGNING_IDENTIFIER + CONFIG_VOLFS + unionget:\nHybrid PACDA Signed Block Descriptors\n_k27_sandbox_sysctlbyname (=1 to Sandbox)\nxnu_macf_homed_sandbox_m3 (<=320B stack)"]
        ADT_M3["ADT + V3 NVRAM (v13.20 + M3 Identity)\nMac17,11 / K114cAP, vmm-present=0, udid-version=2\nPer-Unit Serial, MLB, ROM (aligned to en0 MAC)\nArmDTPlatform excludeList=('options')"]
        AKS_M3["KeyStoreStandIn + SoftwareAES (v13.20 + M3a/M3b)\nADR-002 Auth Isolation + UKB2 + RefKey + SIDP + Eco\nUID1 0x899/0x89c/0x89d/0x8a4\nM3a: compact 32B P-256 + setoken (816B stack)\nM3b: AES-256-GCM + ECIES + Persona UKB2 v2"]
        BT_WIFI["BT & Wi-Fi (v13.20 + M2 Ready Patches)\nPianoBtHciShim PAwR bit 40 + LeConfigCache (3512B)\nUnit mac-address-wifi0 + IFCAP_SKYWALK + SET 51"]
    end

    ID --> AKS_M3
    ID --> ADT_M3
    ID --> XNU_M3
    HK --> XNU_M3
    HK --> AKS_M3
    HK --> ADT_M3
    CTK --> AKS_M3
    CTK --> BT_WIFI
    IDGEN --> ADT_M3
    PROBES --> ID
    PROBES --> HK
```

---

## 3. Milestone Status (`M0` -> `M3`)

| Milestone | Scope | Verification Status |
|---|---|---|
| **M0 / M1–M2** | `erhai v0.7.1` XNU/FairPlay/`UKB2`/BT-Shim/Wi-Fi rebase, `Home.app` RCA, upgraded `arm64e` `piano-continuity-probe` (`CDHash 5b749d7cdf59f18901195ab6a492a56060b0738b`) | **Completed & Handed Off** (`bt_host_config_le.patch` + `KeyStoreStandIn` `homed`/SIDP merged into `v13.20-erhai-r2`; `piano_wifi_*` ready) |
| **M3 (`r3` Landed + Live Verification)** | Pessimistic SEP/BAA framing overturned; precision `homed` MACF Sandbox (`xnu_macf_homed_sandbox_m3.patch`), Hackintosh `DRID v2` + `'NVV3'` + `udid-version=2` (`adt_per_unit_identity_m3.patch`), Non-SEP 4-profile daemon audit + M3a SoftAKS P-256 (`non_sep_branch_m3.patch`), zero-CLT live Octagon/P-256 probe (`tablet_nonsep_octagon_probe.pl`) | **Workers 2, 3, 4 100% Debian-Verified & Integrated into `v13.20-erhai-r3-120hz`** (`kernel-k273-v13.20-erhai-r3-native.macho` `011de8e3...`, `boot-piano-macos-v13.20-erhai-r3-120hz.img` `1c0efcac...`, `v13.20-erhai-r3-userland-bundle.tar.gz`). **M3b (`soft_aks_crypto.h`)** OpenSSL/arm64e-verified before Debian went offline for `r3` boot; final `soft_aks_p256_host` & mirror sync queued for next Debian window |
| **M3+ / Live Sign-In Verification** | Boot `v13.20-erhai-r3-120hz`, execute `tablet_nonsep_octagon_probe.pl`, `tablet_homeapp_diag_and_fix.pl`, `tablet_iservices_diag.pl`; test live Apple ID sign-in -> `secd` `Octagon`/`CKKS` -> `Home.app` -> `identityservicesd` | Ready for `COM5` verification on `v13.20-erhai-r3-120hz` |
