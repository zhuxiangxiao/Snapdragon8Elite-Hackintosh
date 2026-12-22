# patches/k273: the 27.3 line's kernel patches

Applied by `tooling/k273/prepare-k27-tree.sh` to the xnu source of the 27.3 line's k27 tree clone (`out/k273/k27-tree/out/k27/xnu`),
on top of the k27 tree's series (xnu-12377 + 0001-0052 + `patches/k27` 0053-...). The configured k27 tree is never changed.

| Patch | What | Source |
|---|---|---|
| 0001-darwin26-syscalls.patch | The Darwin 26 system calls the k27 tree leaves as `nosys` (SIGSYS): pipe2 (148), dup3 (149), fchflagsat (214), getumask (215), aio_readv/aio_writev (246/247, ENOTSUP), fsctlat (249), guarded_ftruncate_np (352) | UniXNU `patches/xnu-12377/darwin26-syscalls.patch` at UniXNU 6ae5f831 (2026-11-09), unchanged; BSD-2-Clause-Patent (UniXNU contributors). It is in the series of UniXNU's macos-27.3-26C5035r profile, which runs this userland on xnu-12377. |
| 0002-k27-single-volume-pianosystem.patch | Backwards-compatible single-volume PianoSystem (S) boot: with `/chosen/owner-systemos-uuid` absent or all-zero the owner cache runs off the read-only apfs root volume instead of requiring the second SystemOS layer (kern_exec.c), the VerifiedRoot manifest check accepts one device (IOKitBSDInit.cpp) and the dyld carrier path treats root==cache (vm_unix.c) | the device tree's own patch (`patches/xnu-12377/0055-k27-single-volume-pianosystem.patch`, piano-macos), byte-identical (sha256 de900e62…), backported 2026-12-20 |
| 0003-necp-evaluate-SIGNING_IDENTIFIER-independently-of-APP_ID.patch | The local-network privacy chain evaluates a SIGNING_IDENTIFIER filter independently of APP_ID (27.3's nesessionmanager installs them as separate ordered policies) | bigshezhang (GitHub), the device tree's `patches/xnu-12377/0056`, byte-identical (sha256 5cca312f…) |
| 0004-k273-pipe2-retval-abi.patch | pipe2 returns both descriptors via `retval[0..1]`; the libc wrapper stores them at fildes (the first argument slot still holds the pointer) | lenzhang/UniXNU-xiaomipad8pro `patches/k273/0002` at e6b67916, via the device tree's `patches/xnu-12377/0057`, byte-identical (sha256 570cd5fc…) |
| 0005-k273-pipe2-clofork.patch | fcntl(F_GETFD) reports FD_CLOFORK | lenzhang/UniXNU-xiaomipad8pro `patches/k273/0003` at e6b67916, via the device tree's `patches/xnu-12377/0058`, byte-identical (sha256 bc3f3943…) |
| 0006-bsd-complete-darwin26-clofork-and-at-syscall-semantics.patch | The Darwin 26 clofork and at-syscall semantics completed: FD_CLOFORK in F_SETFD, `F_DUPFD_CLOFORK` (115), the fchflagsat flag mask rejecting AT_UNIQUE, fsctlat FSOPT_RESOLVE_BENEATH; adds `bsd/kern/k27_fd_clofork.h` | yzddmr6 (GitHub), via the device tree's `patches/xnu-12377/0059`, byte-identical (sha256 99153c04…) |
| 0007-vfs-enable-CONFIG_VOLFS-and-traverse-union-mounts-in-volfs.patch | Enables CONFIG_VOLFS and nullfs on the bcm2837 config line and traverses union mounts in the volfs id lookup: `vfs_getrealpath_with_vp` falls through to the mounted-on volume (`unionget:` `MNT_UNION` `mnt_vnodecovered` loop) when the upper mount has no such file id. Touches exactly 3 files: `bsd/conf/files` (`+OPTIONS/nullfs` — clean `cdd3add5` lacks the declaration while `MASTER.arm64.bcm2837` enables `nullfs`), `config/MASTER.arm64.bcm2837` (`nullfs`/`config_mnt_suid`/`config_volfs` on `FILESYS_BASE` + comment sync), `bsd/vfs/vfs_lookup.c` (the `unionget:` loop) | the device tree's `patches/xnu-12377/0060`, carried and trimmed (sha256 d46f6fab…): the `virt_union_lower_mount` extern and its two calls were dropped — that symbol exists only in the excluded dirty union additions, not in clean `cdd3add5`; the label and loop are self-contained against the clean tree (`mnt_vnodecovered` bsd/sys/mount_internal.h, `vnode_mount` bsd/sys/vnode.h, `MNT_UNION` bsd/sys/mount.h, `CONFIG_VOLFS`/`CONFIG_UNION_MOUNTS` config/MASTER) |
| 0008-libkern-signed-macos-block-descriptors.patch | Authenticate and re-sign Apple kext PAC-signed Block descriptors (`ptrauth_key_asda`) in `_Block_copy` and `_Block_get_descriptor` when compiling XNU with upstream LLVM arm64e (prevents EL1 data abort during USB Host enumeration) | Hardware-verified on Xiaomi Pad 8 Pro (`piano`, 16 GB / 512 GB, macOS 27.3 `26C5035r`, BSD-2-Clause-Patent) |
| 0009-libkern-ptmf2ptf-virtual-thunks.patch | Resolve arm64e compiler-emitted `vfpthunk` virtual member function pointers via `self`'s authenticated vtable in `OSMetaClassBase::_ptmf2ptf` when `__builtin_load_member_function_pointer` is absent (fixes `IOServicePM` override detection so `AppleUSBXHCI::createPorts()` runs) | Hardware-verified on Xiaomi Pad 8 Pro (`piano`, 16 GB / 512 GB, macOS 27.3 `26C5035r`, BSD-2-Clause-Patent) |
| 0010-iokit-pm-register-device-hierarchy.patch | Walk `theNub->getProvider()` to the nearest ancestor in `gIOPowerPlane` in `IOPlatformExpert::PMRegisterDevice` (matching `AppleARMPE::PMRegisterDevice`, preventing `AppleUSB20XHCIPort` from suspending to U3 right after `setAddress`) | Hardware-verified on Xiaomi Pad 8 Pro (`piano`, 16 GB / 512 GB, macOS 27.3 `26C5035r`, BSD-2-Clause-Patent) |
| 0011-bsd-vm-code-signing-text-fixups-from-chosen.patch | Reads `/chosen/text-fixups` (`text-fixup0..7`) and applies byte-verified in-memory code-signing page fixups on faulted text pages (`ubc_subr.c` `cs_text_fixup*`, `vm_fault.c`, `vm_protos.h`) only after CDHash validation and original-byte match | active device tree `cdd3add5` backport (`sha256 bc09801c…`) |
| 0012-bsd-sandbox-sysctlbyname-vmm-rebind-and-pagesize-read.patch | Exports `k27_sandbox_sysctlbyname` (`bsd/kern/k27_compat.c`) paired with `k273-kc/0001` Seatbelt GOT rebind so `kern.hv_vmm_present` answers cleanly in Sandbox, and allows unprivileged `hw.pagesize*` sysctl reads (`kern_newsysctl.c`) | active device tree `cdd3add5` backport (`sha256 8ab518ec…`) |
| 0013-arm64-oryon-ssbs-isar0-ccidx-inner-shareable-pipt-wc-and-idle-pop.patch | Oryon ARM64 CPU/cache/timer bring-up: `FEAT_SSBS` (`PSR64_SSBS_64`), `ID_AA64ISAR0_EL1` commpage crypto caps, `FEAT_CCIDX` CCSIDR decode, Inner-Shareable `TCR_EL1` walks, PIPT/CTR_EL0 cache geometry & WC support, and `rtclock.c` `SetIdlePop` shortcut (`arm_init.c`, `caches*`, `commpage.c`, `cpuid*`, `machine_cpuid.c`, `rtclock.c`, `proc_reg.h`) | active device tree `cdd3add5` backport (`sha256 79f40c09…`) |
| 0014-sched-amp-fast-spill-ecore-stickiness-and-ui-critical-tg.patch | AMP scheduler responsiveness on 6E+2P Oryon: `sched_amp_fast_spill`, immediate P-core spill thresholds (`0/0/0`), E-core stickiness & rebalance cooldowns, and UI-critical `work_interval` thread-group boosts (`sched_amp.c`, `sched_amp_common.c/h`, `thread_group.c/h`, `work_interval.c`, `kern_sysctl.c`) | active device tree `cdd3add5` backport (`sha256 c03a3bcd…`) |
| 0015-arm64-piano-cpuidle-quick-return-wfi-and-residency-gate.patch | `piano_pm.c` PSCI `CPU_SUSPEND` quick-return power fix: executes `dsb sy` + `wfi` (`piano-cpuidle-quick-wfi=1/0`, default `1`) whenever `CPU_SUSPEND` returns `r == 0` under `piano_quick_ticks` with `ISR_EL1 == 0` instead of busy-spinning `idle_thread`, and clears `pc->quick[level]` only when `slept >= pc->residency_ticks[level]` | piano-macos (`sha256 e807588e…`) |
| 0016-config-strip-dev-assertions-and-ubsan-codegen-keep-abi.patch | Zero-ABI-break `DEVELOPMENT` kernel hot-path strip: keeps `DEVELOPMENT=1`, `IOTRACKING=1`, and `CONFIG_UBSAN_MINIMAL` exported runtime stubs (preserving 100% kext and `PianoTouch.o` ABI/symbol compatibility) while disabling `mach_assert`, `proc_ref_debug`, `-DIOASSERT=1`, and `-fsanitize=signed-integer-overflow` compiler instrumentation (`MASTER.arm64.bcm2837`, `iokit/conf/Makefile.template`, `MakeInc.def`, `ipc_port.h`) | piano-macos (`sha256 0072f44b…`) |
| 0017-arm64-sched-ecore-affinity-ssbs-toggle-and-el0-timebase-fast-trap.patch | E-cluster background/driver affinity (`piano-amp-ecore-bg=1/0`, routing non-RT `kernel_task` threads and `<= BASEPRI_UTILITY` threads to `PSET_AMP_E`), runtime `piano-ssbs=1/0` toggle (`status.c`), and zero-spill EL0 `mach_absolute_time`/`mach_continuous_time` `*5/4` (19.2 -> 24 MHz) fast-trap plus trapped EL0 `CNTPCT_EL0`/`CNTVCT_EL0` emulation (`piano-fast-timebase=1/0`, `locore.s`, `sleh.c`, `machine_routines.c`, `genassym.c`, `processor.c`) | piano-macos (`sha256 54fc5aa5…`) |
| 0018-k273-launch-constraint-data-getters.patch | Exports the 3 boolean `launch_constraint_data_get_{is_exec,caller_is_platform_binary,caller_is_xpc_launcher}` getters imported by 27.3 `26C62` AMFI and zero-initializes `struct launch_constraint_data lcd` in `security/mac_process.c` (boolean getters default to `false` for relaxed/permissive launch constraints) | First-party `piano-macos` `26C62` KC symbol completion (offsets `+1/+2/+3` verified against `kc273-mac17j.bin`) |
| 0019-k273-zalloc-8gib-zone-va-map.patch | Caps `ZONE_MAP_VA_SIZE` at `8ULL << 30` (`8 GiB`) under `XNU_VM_GUEST` so 24 GB / 21 GiB RAM-window boots do not overflow the ~26 GiB kernel VA map in `kmem_add_extra_claims` | First-party `piano-macos` 21 GiB RAM-window VA fix (verified on 24 GB / 21 GiB RAM-window boot, `zones = 0x200000000`) |
| 0020-k273-native-sandbox-grant-list-and-all.patch | Updates `native_sandbox_grant()` in `iokit/Kernel/IOUserClient.cpp` to honor `NativeSandboxGrantAll = true`, `"*"` wildcard, and comma-separated `NativeSandboxGrantProcess` lists (up to `MAXCOMLEN = 16` chars per entry) so `airportd` and Continuity/GPU/VT clients can open granted `IOUserClient`s (`PianoWifi80211Uc`, `PianoWifiAwdlUc`, etc.) | First-party `piano-macos` `IOUserClient` grant-list fix (verified against macOS 27.3 `IOUserClient` grant checks) |
| 0021-k273-dt-platform-preserve-nvram-options.patch | In `IODTPlatformExpert::processTopLevel()` (`iokit/Kernel/IOPlatformExpert.cpp`), excludes `'options'` when the platform's `excludeList()` returns `"()"` so an empty `IOPlatformDevice` nub does not shadow the `IODTNVRAM` entry already published at `/options` by `publishNVRAM()` | First-party `piano-macos` `IODTNVRAM` `/options` preservation fix (prevents `nvram` / `powerd` / `piano-persist` from seeing an empty `/options` nub) |
| 0022-k273-nojop-clear-pac-b-keys.patch | Extends `NOJOP_SCTLR_KEYS` in `osfmk/arm64/locore.s` to include `SCTLR_PACIB_ENABLED | SCTLR_PACDB_ENABLED` alongside `EnIA`/`EnDA` so `IMGPF_NOJOP` (`arm64`) threads returning to EL0 also clear B keys, preventing `EXC_ARM_PAC_FAIL` (`autib`) during `arm64e` `libunwind` stack walks | First-party `piano-macos` `arm64` `NOJOP` PAC key fix (fixes `arm64` AppKit/C++ exception unwind crashes such as Geekbench 7 GUI) |

UniXNU's other Darwin 26 / macOS patches of that profile (darwin26-kpi, macos-darwin26-kpi, ...) do not apply to the k27 tree, and
the 27.3 collection's 48 kept kexts reference no kernel symbol the k27 kernel lacks (docs/k273-line.md §1), so none is carried.

## The 2026-12-20 backport audit (source: the active device tree)

Audited against the active tree `~/piano-macos-build/src/UniXNU-xiaomipad8pro/out/k273/k27-tree` (xnu at `cdd3add5`,
`patches/xnu-12377` 0055-0060 + its 67 dirty files), per the parity audit's XNU section. Every decision:

**Carried (0002-0007 above).** The six `patches/xnu-12377/0055-0060` files renumbered into this series: 0002-0006 are
byte-identical (sha256 above); 0007 is carried and trimmed (its line above) because the device's 0060 also calls
`virt_union_lower_mount`, which clean `cdd3add5` does not define. Verified: 0002-0006 each apply forward onto the tree's
HEAD state in series order (after 0001, which 0004/0005/0006 build on) and each reverse-checks against the device's dirty
state (the device contains them verbatim); the trimmed 0007's three base blobs are byte-equal to clean `cdd3add5`'s
(`git hash-object` matches `cdd3add5:bsd/conf/files` 7a2a873…, `cdd3add5:bsd/vfs/vfs_lookup.c` da50e08… and
`cdd3add5:config/MASTER.arm64.bcm2837` 0c52cc6…) and it `git apply --check`s cleanly onto that clean state. And the one file the
`patches/k27` series also touches — `bsd/kern/kern_exec.c` — keeps 0074's hunks (`native_gpu_addon_stage`, ~8296) applicable
after 0002's edits (~8126-8212, no textual overlap; `prepare-k27-tree.sh` applies this series before `patches/k27` > 0066).
No collision with `patches/k27` 0053-0077 anywhere else: the other files (IOKitBSDInit.cpp ~591 vs 0059's ~782, vm_unix.c,
necp.c, sys_pipe.c, kern_descrip.c, fcntl.h, vfs_lookup.c, vfs_syscalls.c, the bcm2837 config line) are touched by no later
`patches/k27` patch.

**The device's other dirty XNU state is NOT carried here** — it belongs to separate workstreams that need their own review,
each verified against the full dirty diff (67 files, +2685/−301 at the audit date):

- *Sandbox/AMFI + GPU-addon view* (the `patches/k27` 0078/0079 line — sandbox GPU bundle mmap and mockfs typenum — and
  beyond it): `security/mac_vfs.c` (+855, the
  `native_gpu_addon_stage` view), `mac_base.c`/`mac_file.c`/`mac_internal.h`/`mac_process.c` (`piano_ck_sandbox_allow`
  bypasses), `bsd/kern/k27_compat.c` (`k27_sandbox_sysctlbyname`: Seatbelt's `kern.hv_vmm_present` read rebound into the
  sandbox's GOT — a genuinely missing device increment, not covered by any upstream base patch), `kern_newsysctl.c`,
  `EXTERNAL_HEADERS/TrustCache/Types.h` (the secondary loadable trust-cache chain), `iokit_rpc.c` + `ipc_kobject.c` +
  `IOUserClient.cpp` (`native_adreno_connect_granted` kobj-map grants), `vfs_conf.c` (`FT_MOCKFS` — the `patches/k27`
  0079 line).
- *Code-signing text fixups*: `ubc_subr.c` (`cs_text_fixup*`: `/chosen/text-fixups` + `text-fixup0..7`, applied only to
  validated pages whose original bytes match), `vm_protos.h`, `vm_fault.c`, `mach_loader.c`, `kern_mman.c`. Genuinely
  missing; a separate review.
- *Scheduler tuning*: `sched_amp.c`, `sched_amp_common.c/h` (`sched_amp_fast_spill`, e-core stickiness, rebalance
  cooldowns, the spill defaults 3/1/1 → 0/0/0), `kern_sysctl.c` (exposes them; on top of 0076). Genuinely missing;
  separate review.
- *ARM64 CPU/cache/PAC/memory attributes*: `proc_reg.h` (TCR walks Inner Shareable, FEAT_SSBS2), `locore.s` +
  `vm_shared_region.c` + `Block_private.h` (the PAC key set), `caches.c`/`caches_internal.h`/`caches_asm.s` + `arm_init.c`
  (the PIPT/CTR_EL0 probe), `cpuid.c`/`cpuid_internal.h`/`machine_cpuid.c` (CCSIDR), `commpage.c` (crypto extensions),
  `rtclock.c`, `vm_map.c`/`vm_map_store.c` (16K/VA masks), `zalloc.c` (an 8 GiB zone-VA map).
- *Audio/workloop performance*: `sys_work_interval.c`'s other hunk (the `WORK_INTERVAL_FLAG_UNRESTRICTED` privilege
  rework, which pairs with `kern_priv.c`'s removal of the blanket `PRIV_WORK_INTERVAL` allow), `work_interval.c`
  (thread-group flags for CA render/compositor), `thread_group.c/h`, `kern_event.c` (discover-only workloop probes).
  These must move together; only the standalone ops 6/7/8 hunk is carried, as `patches/k27` 0080.
- *nullfs/volfs union additions beyond 0007*: `virt_union_lower_mount` and the union-id tagging (the dirty `vfs_subr.c`/
  `vfs_syscalls.c`/`vfs_vnops.c`/`vfs_attrlist.c` additions, plus the `vfs_lookup.c` extern and calls the trim dropped),
  `MASTER.arm64`/`MASTER.arm64.iPhoneOS` (comment sync), `bind_vfsops.c`. The trimmed 0007 references none of them: its
  `unionget:` loop uses only symbols verified present in clean `cdd3add5` (`mnt_vnodecovered` bsd/sys/mount_internal.h,
  `vnode_mount` bsd/sys/vnode.h, `MNT_UNION` bsd/sys/mount.h, `CONFIG_VOLFS`/`CONFIG_UNION_MOUNTS` config/MASTER). The one
  clean-tree piece the config line needs — `bsd/conf/files` `+OPTIONS/nullfs` (clean `cdd3add5` lacks the declaration
  while `MASTER.arm64.bcm2837` enables `nullfs`; the `optional nullfs` file entries are already in clean
  `bsd/conf/files`) — is carried by 0007 itself. A clean rebuild with 0007 alone should be confirmed by the next
  KC build.

**`patches/k27` 0080/0081 (the work-interval ops and the restart-reason entries) live in `patches/k27`, not here**: their
contexts sit on code that 0069/0071 (both > 0066) add, and `prepare-k27-tree.sh` applies this series at the configured
tree's 0066 state — 0080/0081 apply after 0076 instead, clear of the `patches/k27` 0078/0079 line.

**0077 (`patches/k27`) consistency**: its `pmap_piano_gpu_wc.h` is byte-identical to the device tree's untracked copy, and
every line 0077 adds to `pmap.c` is present in the device's `pmap.c` — the device's extra hunks there are the CTR_EL0/icache
debug above, not a 0077 defect. The audit's "blob prefix differs" note is base-blob drift from those other dirty streams.

**`k27/kc-build273-piano.py`**: updated in `patches/k273-kc/0001` alongside `0012-bsd-sandbox-sysctlbyname-vmm-rebind-and-pagesize-read.patch`
so the 27.3 KC builder rebinds `com.apple.security.sandbox`'s `_sysctlbyname` GOT slot to `_k27_sandbox_sysctlbyname`
(matching the verified `kc.script.kc-build273-piano.py` sha256 `92193d7f…` on the build host).
