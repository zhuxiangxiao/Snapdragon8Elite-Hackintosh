# Home.app Blank UI, CloudKit Cache Sandbox Denial, XNU VFS (`CONFIG_VOLFS`/`nullfs`), and NECP `SIGNING_IDENTIFIER` Design & Forensic RCA

- **Target platform**: Xiaomi Pad 8 Pro (`piano`, SM8750) running macOS 27.3 (`26C5035r`)
- **Sole external upstream reference**: [`reference/onepluspad-2pro-macos`](../../../reference/onepluspad-2pro-macos) (`erhai v0.7.1`, `70bcdae`)
- **Debian XNU target baseline (verified read-only)**: `~/piano-macos-build/Snapdragon8Elite-Hackintosh/out/k273/k27-tree/out/k27/xnu`
- **Deliverables in this module** (`docs/apple-ecosystem/homekit-vfs-necp/` & Debian `~/piano-macos-build/apple-ecosystem/homekit-vfs-necp/`):
  1. `HOMEAPP-VFS-NECP-DESIGN.md` (this document)
  2. `xnu_volfs_nullfs_erhai.patch` (rebased XNU VFS patch verified via `git apply --check` and `patch --dry-run`)
  3. `xnu_necp_signing_id_erhai.patch` (rebased XNU NECP patch verified via `git apply --check` and `patch --dry-run`)
  4. `xnu_macf_homed_sandbox_m3.patch` (M3 precision XNU MACF filter patch for CloudKit/HomeKit cache creation and `homed` `listpids` — zero global permissive mode, zero boot-arg bytes)
  5. `homekit_vfs_necp_model.h` (host model for cache/sandbox resolution, `volfs` union traversal, `necp` evaluation/dedup, M3 precision MACF filter, triage & safe Data repair gating)
  6. `homekit_cache_policy_host.cpp` (ASan/UBSan host unit test suite compiled & run with `clang++`)
  7. `tablet_homeapp_diag_and_fix.pl` (zero-CLT pure `/usr/bin/perl` tablet diagnostic & Data-only safe repair script)

---

## 1. Multi-Layer Forensic RCA of `Home.app` Blank UI

`Home.app` launches on macOS 27.3 (`26C5035r`) with an unresponsive/blank UI because `homed` stalls during startup (`HMDMainDriver start`) across a stack of four interacting failures spanning Sandbox/VFS, OpenDirectory/Account state, Keychain/SEP/CloudKit (`cloudd`), and XNU NECP/VFS subsystems.

### 1.1 Layer 1 (Primary Trigger): `homed` CloudKit Account Info Cache `Code=4 (ENOENT)` -> `Code=513 (EPERM)` via Kernel `Sandbox.kext`

1. **Observed Symptom** (`local/telemetry/v13.19/vg8_homed_wifi.log:96-99`):
   - `homed[1388:65c7]` logs `Manatee is available` and triggers `(CloudKit) client/fetch-user-record-id`.
   - `homed[1388:65f3]` immediately logs:
     `Failed to write account info cache file <private> with error Error Domain=NSCocoaErrorDomain Code=4 ... {Error Domain=NSPOSIXErrorDomain Code=2 "No such file or directory"} globally. Could not recreate its directory: Error Domain=NSCocoaErrorDomain Code=513 ... {Error Domain=NSPOSIXErrorDomain Code=1}`
   - Identical failure repeats after manual `launchctl kickstart -k gui/501/com.apple.homed` (`vg7_live_fixes.log:95`, `homed[11097:1216b]`) and after `notifyutil -s com.apple.mobile.keybagd.first_unlock 1` (`vg7_live_fixes2.log:52`, `homed[11097:142c9]`).

2. **Kernel MACF Root Cause (`vg7_step5_health_diag.log:9`)**:
   - Kernel log captures `Sandbox.kext` denying `file-write-create` (`EPERM = 1` -> `NSCocoaErrorDomain Code=513`) across **four** CloudKit clients on the exact same leaf path pattern:
     - `Sandbox: suggestd(1325) deny(1) file-write-create /Users/piano/Library/Caches/CloudKit/com.apple.suggestd/8adb242bdb773bf00003328e33b368de53fd11ff/FrameworkCaches/CloudKit`
     - `Sandbox: findmydevice-user-agent(1535) deny(1) file-write-create /Users/piano/Library/Caches/CloudKit/com.apple.icloud.findmydeviced/955af81f6f432f1a7e8272bff12f0da2084d8482/FrameworkCaches/CloudKit`
     - `Sandbox: donotdisturbd(1311) deny(1) file-write-create /Users/piano/Library/Caches/CloudKit/com.apple.donotdisturbd/f07c1a596bba1c350d66de547743ba525e395d90/FrameworkCaches/CloudKit`
     - `Sandbox: homed(1515) deny(1) file-write-create /Users/piano/Library/Caches/CloudKit/com.apple.willowd/99a78ea4d1a875fa234106c419e53ee00755ed24/FrameworkCaches/CloudKit`

3. **Why This Is MACF Sandbox Policy Enforcement (Not Sealed System ROFS or Broken POSIX DAC)**:
   - `vg7_live_fixes.log:70` confirms `homed` runs as UID 501 (`piano`) with `HOME: /Users/piano`, `TMPDIR: /private/var/folders/5g/.../T/homed`, `DARWIN_CACHE_DIR: /private/var/folders/5g/.../C/homed`, and opens SQLite stores under `/Users/piano/Library/HomeKit/` (`L79-82`).
   - `vg7_live_fixes2.log:112-117` shows `ls -la /Users/piano/Library/Caches/CloudKit/com.apple.willowd/`:
     `7048a20f6be79140a09e75802f04832ce83277dd` and `99a78ea4d1a875fa234106c419e53ee00755ed24` both already exist on the writable APFS `Data` volume owned by `piano:staff` with mode `drwxr-xr-x@` (link count `5`).
   - Thus, `/Users/piano/Library/Caches/CloudKit/com.apple.willowd/<hash>` is writable at the POSIX/VFS layer, **not** a read-only System volume path and **not** `root:wheel`-locked.
   - Instead, `0040-k27-the-26.5-Sandbox-bring-up-workarounds-go-the-27-.patch` removed `mac-sandbox-permissive`, so macOS 27.3 `Sandbox.kext` profiles apply natively. Inside `homed`'s sandbox (`signing_id = com.apple.homed`, `vg7_live_fixes.log:111`), `CloudKit.framework` still writes its global cache under the legacy HomeKit identifier `com.apple.willowd` (`/Users/piano/Library/Caches/CloudKit/com.apple.willowd/<hash>/FrameworkCaches/CloudKit`). When `FrameworkCaches/CloudKit` does not yet exist, stat/open returns `Code=4 (ENOENT=2)` and `createDirectoryAtPath` is blocked by `Sandbox.kext` (`deny(1) file-write-create` -> `EPERM=1` -> `Code=513`).
   - Meanwhile, `homed` ALSO hits `Sandbox` denials on IPC/process inspection:
     - `vg7_live_fixes.log:94`: `(CFOpenDirectory) error communicating with opendirectoryd: Connection invalid`
     - `vg8_triage_wifi_cam.log:33`: `Sandbox: homed(1388) deny(1) process-info-listpids`
   - As a result (`vg7_live_fixes.log:84,101-104,147-151` and `vg7_live_fixes2.log:103-107`):
     - `Unable to fetch the local account: (null)`
     - `No handles on account: <HMDAccount, Id: <HMDAccountIdentifier, KN: AA, ID: BA1F59DA-3DF9-556A-9D27-2E34DE824854, MID: (null)>, MID: (null), Hndl: (), Dev: ()> (NOT SAVING).`
     - `homed` worker thread stays permanently suspended in `-[HMDMainDriver start] + 21044 -> -[HMFFuture(Waiting) waitForResult:orError:withTimeout:] -> _dispatch_semaphore_wait_slow` (`spindump` shows `108/108` samples blocked in `semaphore_wait_trap`), starving `Home.app` XPC queries and leaving the window blank.

### 1.2 Layer 2 (Keychain / `cloudd -26275` / FairPlay / BAA Dependencies)

- **`cloudd` Keychain write failure (`com5_vg_triage9_2fa.txt:70,79`)**:
  `cloudd[1074]` twice logs:
  `Failed to save device ID ... in keychain ... SecItemAdd()/SecItemUpdate() failed: -26275` (`errSecNotAvailable`).
- **`secd` <-> `cloudd` bootstrap & CKKS failure (`com5_vg4_boot.txt:329-337`)**:
  `secd[1649]` fails `com.apple.cloudd` bootstrap lookup (`xpc_error=[3: No such process]`) and logs `[com.apple.security.ckks:ckksaccount] error getting account info(altDSID: (null)): <CKError ... Service Unavailable (6/NSCocoaErrorDomain:4099)>`.
- As documented in `docs/apple-ecosystem/icloud-keystore/ICLOUD-KEYSTORE-DESIGN.md`, `KeyStoreStandIn` lacks hardware SEP/UID keys, `UKB2` / FairPlay `0x89c`/`0x89d` (`0x899` only), and `CryptoTokenKit <sepk:*>` (`-3` / `AKSError -536870212`) needed for full Octagon/CKKS/Manatee E2EE and HomeKit `com.apple.hap.pairing` keychain items. Even once `Code=4/513` is mitigated, full HomeKit CloudKit sync requires healthy `cloudd` keychain writes and `secd` CKKS state.

### 1.3 Layer 3 (XNU VFS: `CONFIG_VOLFS`, Union Traversal, and `nullfs` Status)

1. **`CONFIG_VOLFS` is disabled in Debian `piano` XNU**:
   - `config/MASTER.arm64.bcm2837:37` omits `config_volfs` from `FILESYS_BASE`.
   - `namei()` in `bsd/vfs/vfs_lookup.c` guards `/.vol/<fsid>/<ino>` resolution with `#if CONFIG_VOLFS`, so every `/.vol/` lookup (Spotlight `mds` `_oidParentForOid`, LaunchServices/FSNode file-ID resolution) returns `ENOENT`.
2. **`vfs_getrealpath_with_vp()` misses `CONFIG_UNION_MOUNTS` covered-mount fallback**:
   - `piano` mounts three `bindfs(..., union)` overlays in production (`vg8_mounts_net.log:11-13`):
     - `/private/var/ngpu/addons` on `/System/Library/Extensions`
     - `/private/var/ngpu/app-library` on `/System/Volumes/Preboot/Cryptexes/App/System/Library`
     - `/private/var/piano/camera-sysextd/Helpers` on `/System/Library/Frameworks/SystemExtensions.framework/Versions/A/Helpers`
   - Debian `$XNU/bsd/vfs/vfs_lookup.c:2613-2655` already calls `virt_union_lower_mount()` (for bit-56 tagged union inodes under `union-hide-lower=1`), **but** lacks `vnode_getfromid()`'s (`bsd/vfs/vfs_syscalls.c:4392-4410`) `#if CONFIG_UNION_MOUNTS` `MNT_UNION` -> `mnt_vnodecovered` loop (`unionget:`) when `VFS_VGET()` returns `ENOENT` on an untagged/covered `MNT_UNION` mount.
3. **`nullfs` kernel vs userspace status**:
   - **Kernel VFS (`nullfs`) IS ALREADY PRESENT** in Debian `$XNU`:
     - `bsd/conf/files:70,534-536` (`OPTIONS/nullfs optional nullfs` + `bsd/miscfs/nullfs/*`),
     - `config/MASTER.arm64.bcm2837:37` (`nullfs` + `config_mnt_suid` in `FILESYS_BASE`).
   - **Userspace `mount_nullfs` IS ABSENT** on the OS image (`com5_vg4_boot.txt:27,152-153`):
     `mount.real: exec /Library/Filesystems/nullfs.fs/Contents/Resources/mount_nullfs ...: No such file or directory`.
     Kernel syscalls `mount("nullfs", ...)` work, whereas CLI `mount -t nullfs` / `mount_nullfs` fail until userspace `nullfs.fs` is staged if needed.

### 1.4 Layer 4 (XNU `bsd/net/necp.c`: `SIGNING_IDENTIFIER` Nested Inside `APP_ID`)

- Verified in Debian `$XNU/bsd/net/necp.c:9192-9232` and `L5522-5534`:
  1. `necp_socket_check_policy()` nests `NECP_KERNEL_CONDITION_SIGNING_IDENTIFIER` inside `if (kernel_policy->condition_mask & NECP_KERNEL_CONDITION_APP_ID)`.
  2. `necp_kernel_socket_policy_is_unnecessary()` omits `cond_signing_identifier` comparison.
- Under macOS 27.3 `nesessionmanager` (`NESMPathControllerSession`), local-network privacy installs:
  - `order 0x4696 (18070)`: `[ALL_INTERFACES, SIGNING_IDENTIFIER="PathRuleDefaultNonSystemIdentifier"]` (no `APP_ID`) -> `Skip to 0x46a0` (block/prompt section)
  - `order 0x4698 (18072)`: `[ALL_INTERFACES, DELEGATE_IS_PLATFORM_BINARY]` -> `Skip to 0x46c8` (allow platform binaries)
- Without the fix, `order 0x4696` skips the signing-identifier check whenever `APP_ID` is unset and degrades into an unconditional `ALL_INTERFACES` match, jumping platform daemons (`homed` LAN HAP/Matter discovery, `rapportd`, `AirPlayXPCHelper`, `bluetoothd` / `nw_path_necp_update_evaluator`) past `order 0x4698` straight into the `0x46a0` local-network block/prompt section.

---

## 2. Debian XNU Baseline & Rebased Patch Matrix

- **Debian XNU path** (depth 7-9 under `$SRC`, hence `-maxdepth 6` misses it):
  `~/piano-macos-build/Snapdragon8Elite-Hackintosh/out/k273/k27-tree/out/k27/xnu`
- Note: `xnu` kernel build was kept **100% read-only**; verification ran via `git -C "$XNU" apply --check -v` and `patch -d "$XNU" -p1 --dry-run --fuzz=0`:

| Patch Artifact | Reference Origin (`onepluspad-2pro-macos`) | Debian XNU Pre-Existing State | Rebased Content & Verification |
|---|---|---|---|
| `xnu_volfs_nullfs_erhai.patch` | `vfs-enable-CONFIG_VOLFS-and-traverse-union-mounts-in-volfs.patch` + `config-enable-nullfs-in-FILESYS_BASE-for-macOS-App-Transloca.patch` | `nullfs` + `config_mnt_suid` + `virt_union_lower_mount()` **already present**; `config_volfs` and `unionget:` fallback **missing** | Omits already-present `nullfs` hunks; adds `config_volfs` (`MASTER.arm64.bcm2837:37`) + `unionget:` `MNT_UNION` loop (`vfs_lookup.c:2626,2652`). **`git apply --check` EXIT=0**, **`patch --dry-run --fuzz=0` EXIT=0**. |
| `xnu_necp_signing_id_erhai.patch` | `necp-evaluate-SIGNING_IDENTIFIER-independently-of-APP_ID.patch` | Neither hunk applied yet (`necp.c:5522`, `necp.c:9204`) | Evaluates `NECP_KERNEL_CONDITION_SIGNING_IDENTIFIER` as sibling of `APP_ID` and checks `cond_signing_identifier` in `necp_kernel_socket_policy_is_unnecessary()`. **`git apply --check` EXIT=0**, **`patch --dry-run --fuzz=0` EXIT=0**. |
| `xnu_macf_homed_sandbox_m3.patch` | M3 pure-software non-SEP `piano` precision MACF filter (`security/mac_{base.c,internal.h,process.c,vfs.c}`) | `0040-k27...` removed `mac-sandbox-permissive` (`Sandbox` enforces natively; `MAC_CHECK` runs unfiltered) | Adds `security.mac.piano_ck_sandbox_allow` (`SYSCTL_INT`, default `1`, `0` boot-arg bytes) filtering ONLY `Sandbox` `EPERM` on CloudKit cache paths (`uid >= 500`, 5-daemon allowlist, 256 B `vn_getpath`) and `homed` `PROC_INFO_CALL_LISTPIDS` (`PROC_NULL`). **`git apply --check` EXIT=0**, **`patch --dry-run --fuzz=0` EXIT=0**, **`-Wframe-larger-than=1024` 0 warnings**. |

### 2.1 `Home.app` Pure-Software Non-SEP Path & Zero-Permissive-Regression MACF Design (`xnu_macf_homed_sandbox_m3.patch`)

1. **Why Global `mac-sandbox-permissive` Is Strictly Prohibited**:
   - `0040-k27-the-26.5-Sandbox-bring-up-workarounds-go-the-27-.patch` removed `mac-sandbox-permissive` so macOS 27.3 `Sandbox.kext` profiles enforce across the entire OS. Re-enabling global permissive mode would collapse container isolation, weaken launch/IPC/filesystem boundaries across unrelated system & third-party binaries, and risk regressions in `mds` / `opendirectoryd` / `sysextd`.
   - Furthermore, `boot_args.py::legacy_clip()` enforces a strict 1023-byte `kern.bootargs` budget, so the M3 filter uses a runtime `sysctl` (`security.mac.piano_ck_sandbox_allow`, default `1`, `CTLFLAG_RW | CTLFLAG_LOCKED`) consuming **0 boot-arg bytes**.

2. **Exact Hook Placement & Non-SEP CloudKit/HomeKit Path**:
   - **Pure-Software Non-SEP Path**: In the M3 non-SEP architecture, `Home.app` relies on `homed` completing `HMDMainDriver start` without stalling on CloudKit account-info cache writes (`Code=4 ENOENT -> Code=513 EPERM`) or `PROC_INFO_CALL_LISTPIDS` (`Sandbox: homed deny(1) process-info-listpids`), alongside healthy `KeyStoreStandIn` / `cloudd` / `secd` non-SEP state (`icloud-keystore/`), `volfs` (`xnu_volfs_nullfs_erhai.patch`), and `necp.c` (`xnu_necp_signing_id_erhai.patch`).
   - **Targeted `MAC_POLICY_ITERATE` Filtering (Zero Impact on Other Hooks or Policies)**:
     - Every other MACF hook continues to execute unmodified `MAC_CHECK(...)`.
     - Only `mac_vnode_check_create()` (`security/mac_vfs.c:1029`), `mac_vnode_check_open()` (`security/mac_vfs.c:1657`), and `mac_proc_check_proc_info()` (`security/mac_process.c:718`, backed by `bsd/kern/proc_info.c:3193`) inspect `__step_err` per-policy **only when `mpc->mpc_name == "Sandbox"` and `__step_err == EPERM`**. Denials from `AMFI`, `Quarantine`, `EndpointSecurity`, or non-`EPERM` errors (`EACCES`, `ENOENT`, `EINVAL`) are never masked.
   - **Strict VFS Path & Process Allowlist (`piano_ck_sandbox_should_allow_{create,open}`)**:
     1. **UID Floor**: `kauth_cred_getuid(cred) >= 500` (UID `0` and system UIDs `< 500` are never admitted).
     2. **Paired Daemon-to-Container Allowlist (`MAXCOMLEN=16`-safe)**:
        - `homed` -> `com.apple.willowd`
        - `willowd` -> `com.apple.willowd`
        - `suggestd` -> `com.apple.suggestd`
        - `donotdisturbd` -> `com.apple.donotdisturbd`
        - `findmydevice-us` / `findmydevice-user-agent` -> `com.apple.icloud.findmydeviced`
     3. **Bounded Stack Path Canonicalization (`256 B` stack buffer, zero `MAXPATHLEN` on stack)**:
        - `vn_getpath()` resolves `dvp` (for `create`) or regular file `vp` (for `open` with `O_CREAT`) via kernel namecache + firmlinks without entering the filesystem (`VN_GETPATH_FSENTER` omitted), returning `/Users/<single-user-component>/Library/Caches/CloudKit/<matched-dir>/<hash>[/FrameworkCaches[/CloudKit[/...]]]`.
        - Explicitly rejects `ISDOTDOT`, `"."`/`".."`, `//`, symlinks/devices (`VLNK`/`VCHR`/`VBLK`), `/System`, `/Library`, `/private`, `/var`, and paths `>= 256` bytes (`ENOSPC` fails closed to `EPERM`).
        - Permits creating ONLY `"FrameworkCaches"` (`VDIR` in `<hash>`), `"CloudKit"` (`VDIR` in `FrameworkCaches`), and regular files/subdirectories strictly inside `.../FrameworkCaches/CloudKit/`; `mac_vnode_check_open()` only activates when `(acc_mode & O_CREAT) != 0` and `vnode_isreg(vp)` is true.
     4. **`mac_proc_check_proc_info()` Narrow Gate**:
        - Permits ONLY when `Sandbox` returns `EPERM`, `callnum == PROC_INFO_CALL_LISTPIDS`, `target == PROC_NULL`, `kauth_cred_getuid(cred) >= 500`, and `proc_best_name(curp)` equals `"homed"`.
   - **Kernel Stack Frame & Static Checks**:
     - The `char pathbuf[256]` helpers are `__attribute__((noinline))` so the fast path uses `<= 112 B` and worst-case helper frame is `320 B` (`clang -O2 -Wall -Wextra -Werror -Wsign-conversion -Wframe-larger-than=1024 -fstack-usage -c`, 0 warnings).

---

## 3. Host Model (`homekit_vfs_necp_model.h`) & Tablet Tool (`tablet_homeapp_diag_and_fix.pl`)

- **`homekit_vfs_necp_model.h` + `homekit_cache_policy_host.cpp`**:
  1. `CachePolicyEvaluator`: simulates `homed`/`willowd` global vs `DARWIN_CACHE_DIR` cache write, reproducing `Code=4 (ENOENT)` -> `Sandbox` `deny(1)` `Code=513 (EPERM)` even on UID-501 writable `Data` dirs, and enforcing strict Data-only repair prefix guardrails (blocking `/System`, `/Library`, `/private/preboot`, `..` traversal, escaping symlinks).
  2. `VolfsResolver`: faithful model of `vfs_getrealpath_with_vp()` combining `config_volfs`, `virt_union_lower_mount()` bit-56 untagging, `unionget:` `MNT_UNION` traversal, `VOL_CAP_FMT_VOL_GROUPS` root handling, and `EINVAL`/`ENOENT`/`ENAMETOOLONG` semantics.
  3. `NecpPolicyEngine`: faithful simulation of `necp_socket_check_policy()` and `necp_kernel_socket_policy_is_unnecessary()` before and after the patch across the `0x4696 -> 0x4698 -> 0x46a0 -> 0x46c8` `NESMPathControllerSession` chain.
  4. `HomeKitTriageClassifier`: ranks multi-layer failures across VFS/Sandbox, OpenDirectory/HMDAccount, Keychain/SEP (`-26275`), NECP, and VOLFS/`nullfs`.
  5. `PrecisionMacfHomedSandboxFilter`: 1:1 host model of `xnu_macf_homed_sandbox_m3.patch` verifying `mac_vnode_check_create()`, `O_CREAT`-gated `mac_vnode_check_open()`, `mac_proc_check_proc_info()`, multi-policy `mac_error_select()`, `256`-byte `vn_getpath` fail-closed bound, and runtime `security.mac.piano_ck_sandbox_allow` toggling.

- **`tablet_homeapp_diag_and_fix.pl`**:
  - Pure `/usr/bin/perl` (zero CLT stubs: no `python3`, `clang`, `swift`, `lipo`).
  - Wraps blocking macOS commands (`log show`, `launchctl print`, `diskutil`, `dns-sd`) with `/usr/bin/perl -e 'alarm 12; exec @ARGV'`.
  - Checks `sysctl -n security.mac.piano_ck_sandbox_allow` (reporting `1`, `0`, or `ABSENT`) alongside `lsvfs`, `/.vol/`, `willowd` caches, and `homed`/`cloudd`/`secd` telemetry.
  - Defaults to `--dry-run` (read-only audit). `--repair` operates strictly on verified user Data-volume directories (`/Users/<user>/Library/HomeKit`, `/Users/<user>/Library/Caches/com.apple.homed`, `/Users/<user>/Library/Caches/CloudKit/com.apple.willowd/<hash>/FrameworkCaches/CloudKit`), pre-creating missing cache directories with `0755` owned by UID `501` (`staff`) and checking flags/ACLs without touching any sealed System paths. Note explicitly that Data pre-creation removes `ENOENT` preconditions if Sandbox permits directory traversal, whereas kernel `Sandbox.kext` `file-write-create` rules, `CFOpenDirectory` Mach permissions, `cloudd -26275`, and `necp.c`/`CONFIG_VOLFS` require kernel/OS-level fixes.

---

## 4. `v13.20-erhai-r5` Deep Telemetry RCA: Exact `Code=513` Path & `HMDMainDriver + 21044` Infinite Hang Proof

### 4.1 Exact Root Cause of Residual `AccountInfoCache.archive` `Code=513` (`diag_8_homed_sandbox_exact.log:81-82`)
Live `r5` telemetry shows `homed[2297]` stopped logging denials on `FrameworkCaches/CloudKit` itself, yet still hit two `Sandbox: homed(2297) deny(1) file-write-create` refusals at `08:05:43.367` / `08:05:43.999` on:
`/Users/piano/Library/Caches/CloudKit/com.apple.willowd/99a78ea4d1a875fa234106c419e53ee00755ed24/FrameworkCaches/CloudKit/CloudKitAccountInfoCache/09da6756bb099d2ba4d233a80a183601f7e887565f67ba8935811972a7c8518b/AccountInfoCache.archive`

Exact byte audit reveals **two independent kernel filter failures** in the `r5` revision of `xnu_macf_homed_sandbox_m3.patch`:
1. **APFS Data-volume firmlink prefix**: On booted macOS 27.3 (`/dev/disk5s1 on /System/Volumes/Data`), `vn_getpath()` on Data-volume vnodes returns `/System/Volumes/Data/Users/...` (a `20 B` prefix before `/Users/`). `piano_ck_path_matches_cache_policy()` previously required canonical `/Users/`, rejecting firmlinked paths outright.
2. **`char pathbuf[256]` stack buffer overflow (`ENOSPC`)**:
   - Firmlinked parent directory `.../CloudKitAccountInfoCache/<64-hex>` is **`230 B`** (`+ NUL = 231 B`).
   - Firmlinked file `.../AccountInfoCache.archive` (`open` check) is **`255 B`** (`+ NUL = 256 B`, exact boundary), and atomic temporary writes (`AccountInfoCache.archive.sb-...`) or longer container IDs (`com.apple.icloud.findmydeviced`) reach **`268–274+ B`**, causing `vn_getpath()` on `pathbuf[256]` to fail closed (`ENOSPC`).

**`r6` Fix (`xnu_macf_homed_sandbox_m3.patch` v3 + `homekit_vfs_necp_model.h` + `homekit_cache_policy_host.cpp`)**:
- Accept a single-pass optional `"/System/Volumes/Data/Users/"` prefix ONLY when `/Users/` immediately follows `/System/Volumes/Data` (never stripping `/System/Volumes/Data/etc/...`, `/System/Volumes/Preboot/...`, or double `/System/Volumes/Data/System/Volumes/Data/Users/...`).
- Expand `char pathbuf[256]` to `char pathbuf[512]` in both `static __attribute__((noinline))` helpers (`piano_ck_sandbox_should_allow_create` and `piano_ck_sandbox_should_allow_open`). Because each helper allocates only one `512 B` buffer on its own `noinline` frame, stack usage remains ~`576 B` (well under the `1024 B` / `2048 B` kernel frame gate).

### 4.2 Exact Root Cause of `homed[2297]` Infinite Hang (`-[HMDMainDriver start] + 21044`)
Cross-referencing `diag_7_homed_and_asphalt_mid.log`, `diag_8_homed_sandbox_exact.log`, and `diag_9_homed_startup_complete.log` against GitHub framework dumps (`EthanArbuckle/iPhone18-3_26.1_23B85_Restore :: System/Library/PrivateFrameworks/HomeKitDaemon.framework/HomeKitDaemon/{HMDMainDriver.mm,HMDAppleAccountManager.mm,HomeKitDaemon.mm}` and `HomeKitDaemonLegacy_08.mm`, Spec-Only Clean-Room) disproves two earlier hypotheses and isolates the exact blocking call:

1. **`deviceAccountSettled` DID NOT hang (`Did account settle: YES`)**:
   - `diag_8:136,146` and `diag_9:5,21` confirm `homed[2297]` logged `Waiting for account to fully settle` at `07:36:18.012` and completed `Did account settle: YES error: (null)` at `07:36:18.013` (`1 ms`).
2. **`op=oskc2` (`0xe00002c7`) IS NOT the hang cause**:
   - As verified against `alberrboyyy/J314-sep` + `TKLocalSEPSystemKey.m`, `oskc2` is `aks_system_key_collection(skt, skg)`. `TKLocalSEPSystemKey hasSystemKey:` caches `-1` (`CryptoTokenKit code=-1`) on `kAksUnsupported`, never hangs `homed`, and must **NOT** be faked to `0`.
3. **Exact Hang Line (`HMDMainDriver.mm:1485-1572`)**:
   - Immediately after `Did account settle: %@ error: %@` (`L1485`), when Demo Mode v2 cloud-free override (`v474`) is `0`, `-[HMDMainDriver start]` invokes:
     `[[appleAccountManager currentDeviceSettled] waitForResult:out_token orError:&err withTimeout:DBL_MAX]` (`1.79769313e308` infinite timeout, `L1496-1502`).
   - Because `Did current device settle: %@ error: %@` (`L1572`) never prints, execution stalls permanently in `semaphore_wait_trap` (`diag_9:78-82`) **before** `HMDHomeManager` (`L1637`) and `mainDriverStartXPCTransport` (`L1934`) ever initialize — directly explaining why `Home.app` stays blank even when `homed` is running.
4. **Exact Preconditions to Fulfill `currentDeviceSettledPromise`**:
   - Per `HMDAppleAccountManager.mm:185-202` and `HomeKitDaemon.mm:2070-2315` (`__updateCurrentDevice` -> `__createCurrentDevice`, aligned with `HomeKitDaemonLegacy_08.mm:3659-3754`), `currentDeviceSettledPromise` resolves **only** upon (a) Apple Account sign-out (`observedDeletedAccount:`) or (b) `__createCurrentDevice()` succeeding. `__createCurrentDevice()` returns `nil` (triggering `Cannot create current device; Service is not active` or `Failed to create device identifier`) unless **all three** hold on `HMDAppleAccountManager.service` (`com.apple.private.alloy.home` / `IDSService`):
     1. `[self isServiceActive]` (`[service hmd_isActive]` is `YES` — active registered iCloud `IDSAccount`);
     2. Non-nil, non-zero `pushToken` from `APSConnection publicToken` (note `diag_8:107` shows `didReceivePublicToken:` DID fire for `homed[2297]` at `07:36:17.814`) or `iCloudAccount.pushToken`;
     3. Non-empty `[service hmd_preferredHandle]` (`_HMDGlobalDeviceHandle`).
5. **Live `r5` Telemetry Correlation**:
   - At `07:36:18.013` (`diag_9:17-19`), `HMDAppleAccountManager` printed `No handles on account: <HMDAccount ... MID: (null), Hndl: (), Dev: ()> (NOT SAVING).` because the `HMDAccount` / `IDSService` had zero handles.
   - At `07:39:05.193-225` (`diag_7:90-114`), IDS logged `Incoming account disabled` and `activeAccountsChanged, oldSet: {} newSet: {}` — tearing down `IDS` connections.
   - Concurrently, `r5_iservices_v2.log:50` shows `NetworkInterfaces.plist` still holds a stale `en0` (`02:50:49:41:4e:01`) pushing `IOBuiltin=Yes` Wi-Fi (`02:00:00:00:00:01`) onto `en1` (preventing clean `en0` MAC == NVRAM `ROM` `iServices`/IDS device registration), while UID `0` `secd[1664]` (`r5_homeapp_diag.log:58-61`, distinct from UID `501` `secd[1093]`) failed `cloudd` lookup (`CKError 4099`).

### 4.3 Actionable `r6` Triage Checklist (`COM5`, `alarm 12` guarded)
1. Apply `r6` MACF patch (`xnu_macf_homed_sandbox_m3.patch` v3) + `PianoNullEthernet` `chosenAddress()` + `NetworkInterfaces.plist` reset so `IOBuiltin=Yes` Wi-Fi (`02:00:00:00:00:01`) promotes to `en0`.
2. Capture `homed` & `identityservicesd` logs on first `r6` boot (searching for `Did current device settle`, `Cannot create current device`, `Failed to create device identifier`, `No handles on account`, `hmd_preferredHandle`, and `com.apple.private.alloy.home` registration state in `identityservicesd`) to confirm whether restoring `en0` + CloudKit cache unblocks `IDS` / `currentDeviceSettled` or if a non-SEP `identityservicesd` registration check remains.
