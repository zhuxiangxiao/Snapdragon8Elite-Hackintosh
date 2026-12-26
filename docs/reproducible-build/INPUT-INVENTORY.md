# TASK-REPRO-001 phase 0 — input inventory for `fix14-21g-ws-on`

Target: RAM image `7a9253774d7276723ea9d504e09691d196860c5829be9d5eda5497e4dc68444d`
(120 Hz, ws-on). Machine-readable form: `inventory.json` (same directory).
Classes per `PLAN.md`: **A** open source, **B** proprietary user-extracted,
**C** device-personal. Status: committed / untracked / backup-only /
missing / generated.

This inventory is read-only evidence gathered 2026-12-20 (Debian via
`cindy_ssh`, local checks). It supersedes nothing; phase 1 must pin or
recover every non-committed item below.

## 1. Final artifact and kernel

| Item | SHA-256 | Origin / status |
|---|---|---|
| RAM image (ws-on) | `7a925377…` | generated 2026-12-18 on Debian; contains class C data |
| RAM image (ws-off) | `40851649…` | generated; translated path, excluded from profile |
| Kernel `kernel-k273-v13.21-fix13-native.macho` | `2d8ad7fd…` | built from `UniXNU-xiaomipad8pro@5ba8df86` |
| Kernel checkout | `5ba8df86…` (HEAD 2026-11-29) | committed; working tree has uncommitted Round-2/3 edits |
| `NativeAdrenoSubmit.cpp` / `Vm.cpp` / `Ring.cpp` | `02f05be9…` / `48294fbb…` / `9808c73c…` | committed (fix14-era) |
| `A830Fence.cpp` / `A830Recovery.cpp` | `668db098…` / `0b247432…` | committed |
| `NativeAdrenoSubmit.o` (fix14) | `b5448d34…` (17,520 B) | generated; overwritten by Round-2 rebuild — **backup-only** |

Today's Round-2/3 kernel edits (uncommitted, Debian working tree):
`NativeAdrenoSubmit.cpp` `580fce31…` (old `02f05be9…`),
`NativeAdrenoVm.cpp` `d5674046…` (old `48294fbb…`); `Ring.cpp` unchanged.

## 2. Kernel collection (KC)

| Item | SHA-256 | Status |
|---|---|---|
| Base KC `kc273-mac17j.bin` | `d1003b51…` | **B**, untracked (Apple 27.3 ipsw extraction) |
| fix14 KC | `19a5ab28…` | generated |
| candidate-r2 KC (keeping 60) | `0f7f2025…` | generated today |
| `kc-build273-piano.py` | `92193d7f…` | **untracked** (k27-tree HEAD Nov 10) |
| `kc-build.py` / `kc_native.py` / `kc27-layout.py` | `f30d6dd3…` / `e2d276de…` / `20ab6053…` | modified vs HEAD |
| `segaddrs.json` / `segaddrs.sh` | `4ac9ff47…` / `f146e1e1…` | modified vs HEAD |
| `configs/kc-keep.txt` | `d90ac3c3…` | modified vs HEAD (23 roots) |
| 27 descriptors (`tooling/k27/kext/*.json`) | per-file in `inventory.json` | committed; `ARMPlatformStandIn.json` repaired today to `d54995f5…` (old `00d4901b…`) |
| `out/native-kexts/*/objects.json` | — | generated per kext (lists `.o` files) |

## 3. Native kexts (objects)

All 27 native kexts are compiled from `package/` sources on Debian; their
`.o` files live in `out/native-kexts/<Name>/` and are **generated, not
committed**. Special cases:

- **NativeUfs** — fix14 linked the `local/v9-0098-test` backup
  `NativeUfs.o` `c7750faa…` (built from `NativeUfs.cpp` `32f8509c…`,
  Dec 10, not in git history). Current HEAD `NativeUfs.cpp` is
  `b47e0383…` (different revision). Restoring the backup `.o` is
  forbidden by PLAN principle 2; the v9 source + kits must be recovered
  and pinned. **backup-only / missing** (see gaps).

  Dec 10, not in git history). An earlier HEAD had `NativeUfs.cpp`
  `b47e0383…` (different revision); `inventory.json` pinned
  `e269513c…`, then `3e04e65e…` (the write max-IO limits are published
  alongside the read limits), then `bcdd375e…` (the GIC SPI 297
  completion interrupt replaces the poll-only build), then `83fb6b5d…` (the
  stage-1 coherent SMMU stream replaces the bypass-only stream setup), then `28359221…` (the
  31+1 slot SDB async engine, the CPU QoS hold, the 150 ms auto-hibernate timer and the
  clean-room reset with its SMMU fault circuit breaker), then `a3c3ba48…` (the engine's
  interrupt-locked command path, the recovery slot's pure-poll ring, the real DME attribute
  replay with the power-mode wait, and the suspend rollback), then `13ce37e1…` (the
  engine-ownership gate that stops a fatal window from poisoning the transport, the recovery
  thread's poison exemption, and the power-mode attribute replayed last with its stale
  completion bit pre-cleared), then `3bfeb6eb…` (the zero-copy physical-page batch async
  bridge: the per-slot PRDT table pool, the batch slot admission, and the physical-page
  submit export the Data engine's fast path rides), then `e5f0dec9…` (the batch PRDT
  indexing fix: the per-slot table was reached through `(*gSlotPrds)[slot]`, which
  dereferences to row 0, corrected to `gSlotPrds[slot]` so the batch submit fills and its
  requeue re-prepares the right slot's PRDTs), then `21ba5804…` (the callback publication
  ordering fix: register_ready_cb and register_power_cb publish the context before the
  callback with release stores, the ready fire site consumes the callback with seq_cst and
  loads the context with acquire, and the power-hook readers load the callback before the
  context -- a concurrent registration can no longer be observed with a callback but
  without its context), then `ccafbc2c…` (the kext build's name-resolution fix: the four
  register accesses inside the member functions named read32 and write32 -- the controller
  mirror's ordered read and fenced write, the reset port's read, and the power-mode
  attribute's result read -- now qualify the global register accessors so the members no
  longer shadow them, and the write-only slot-bank mirror is gone so the unused-but-set
  warning cannot fire), then `c194f8f1…` (the stage-1 stream alignment and deferred engine
  init: the 1 GiB block descriptor drops the non-global bit, the coherent-CBAR rewrite and
  the orphaned firmware-bank shutdown are gone -- the bank keeps the bypass CBAR
  prepareUfsContext wrote and read back -- the ATOSNS-inverted CB_ATS1PR check is removed,
  the queue and engine default-construct and bind at async init, the interrupt path calls
  the kernel's armcpu_spi_mask, the link snapshot and the auto-hibernate timer became
  boot-arg opt-ins, and the Wi-Fi bank's TLB flush writes the non-WZR dummy with a bounded
  status spin), now `7181864a…` (the driver-side half of the 4,000 MB/s performance
  round: the delivery threads rise to eight to match the 8-core reap, and readDirect's
  PRDT table is heap-allocated so the 256-entry table never rides the kernel stack).
  Restoring the
  backup `.o` is forbidden
  by PLAN principle 2; the v9 source + kits must be recovered and
  pinned. **backup-only / missing** (see gaps).

- **Sm8750Platform kits** — present only on the MacBook
  (`reference/UniXNU-sm8750-common/kits/`); Debian research tree has
  only `dts/`. GitHub: `IssacL04/UniXNU-sm8750-common`. **missing** on
  Debian.
- **Stand-ins** — `ARMPlatformStandIn` (incl. `SepManagerStandIn.cpp`)
  and `PianoUsbHostStandIn`; sources committed, objects generated.
- **PianoA830** — 55 objects; fix14 `NativeAdrenoSubmit.o` `b5448d34…`
  (source attribution only indirect — `.o` has no debug info).

## 4. F1 bundle (NativeAdrenoMetalV2)

| Item | SHA-256 | Status |
|---|---|---|
| fix14 bundle binary | `b580e735…` (CDHash `ae520765…`) | generated, kept in `.fix14-artifacts-keep/` |
| `build-bundle-f1-a830-debian.sh` | `f6fb5d32…` | untracked; `f1-stage-c-work` has no `.git` |
| `nmv2_transport_iokit.c` (fix14) | `92c2f13c…` | untracked snapshot (today: `41035eaa…`) |
| `nmv2_transport_a830_ffi.c` (fix14) | `c3d23b1b…` | untracked snapshot (today: `1e86f290…`) |
| `nmv2_pm4_encoder.c` | `6d894f8a…` | untracked snapshot |
| Mesa / `unixnu-nativemetal` snapshots | — | no `.git`; upstream revisions unrecorded (Mesa expected `85fda3b`, NativeMetal `f884d7e` — unverified) |
| Rust toolchain | rustc 1.102.0-nightly (2026-12-03), cargo 1.102.0-nightly | untracked; `~/.cargo` on Debian only |

## 5. Seed, trustcache, FD

| Item | SHA-256 | Status |
|---|---|---|
| Base seed `8ce07faa…` (140,509,184 pages) | `7ec2f7fb…` | **B**, untracked; two byte-identical Debian copies; pinned 2026-12-20 |
| Base trustcache (kernel-0098b) | `c5b6ebad…` (18,894 CDHashes) | **B**, untracked; full hash to verify in phase 1 |
| fix14-21g trustcache | `0c8fc418…` | generated (base + bundle module) |
| candidate-r2 trustcache | `f42a11ee…` | generated today (base + CDHash `f92c9d32…`) |
| UEFI FD `piano-uefi-A-bundled.fd` | `946982d6…` | **B**, backup-only (`backups/neon-efi-pre/`); build chain not yet traced |

## 6. ADT, firmware, sensor pack

| Item | SHA-256 | Status |
|---|---|---|
| `fix14-21g-piano-k27.adt` | `1534945f…` | generated (contains class C identity) |
| ADT inputs (`configs/k27-adt.toml`, `tooling/adt/*`) | — | committed (hashes to fill in phase 1) |
| `unit-fw/qcom/gen80000_sqe.fw` | `9c8f009b…` (111,892 B) | **B**; pin `30ee3301…` (111,476 B) is stale — predates fix14 |
| `gen80000_gmu.bin` / `gen80000_aqe.fw` | `1ad8175e…` / `f04cb97e…` | **B** |
| `PianoA830Firmware.c` | generated from the above via `build-native-piano-a830.sh` | generated |
| Sensor pack `piano-sensors.pack` | `6c441219…` (331,076 B) | **C** (device-personal calibration) |

## 7. Image scripts and bootargs

| Item | SHA-256 | Status |
|---|---|---|
| `build-ram-images.py` (fix14-era) | `0e075841…` | **backup-only** (parallel checkouts) |
| `common.py` (fix14-era, `macos` guard) | `76f66d15…` | **backup-only** (parallel checkouts) |
| `build-ram-images.py` (current) | `56cbf3f6…` | committed |
| `common.py` (current, no `macos` branch) | `a1566fa8…` | committed |
| `base-seed.py` / `build-esp.py` | — | committed |
| `tools/mkbootimg.py` | `37d84b3d…` | untracked (Debian `tools/`) |
| `tooling/k27/build-native-image.sh`, `tooling/kc/build-kc-k27.sh` | — | committed |

Bootargs (fix14-21g, 8-CPU, 2,934 bytes; full text in
`build-A-bundled.json`): `native-ufs-root-part=macos`,
`data-store-lba=117005114`, `data-persist=2`, `piano-metal-v2-ws=1`,
`piano-dpu-modes=120`, plus the 97-argument set. Environment:
`PIANO_DATA_PERSIST=2`, `PIANO_INSTALLED_SEED=8ce07faa…`,
`PIANO_SEED` = pinned base, `PIANO_FW_ADDON=1`, `PIANO_SENSOR_PACK`,
`PIANO_K27_TREE`, `UNIXNU_RESEARCH`, `PIANO_MKBOOTIMG`.

## 8. Toolchain (Containerfile inputs)

Debian `forky/sid`, `aarch64`; Python 3.14.10; clang 23.1.7; rustc/cargo
1.102.0-nightly; llvm-nm (version to capture). The Darwin cross toolchain
source (`XNU_TOOLCHAIN_BIN`) is **not yet traced** — full kernel builds
used it; incremental builds unset it. Package list for the Containerfile
is not yet captured (phase 1/2).

## 9. Gaps (sorted by risk)

1. **NativeUfs v9 source + kits (HIGH — blocks clean-room KC).** The
   fix14-linked `NativeUfs.cpp` (`32f8509c…`) exists only in the
   non-git `local/v9-0098-test` checkout; `Sm8750Platform` kits are
   absent on Debian. Without both, PLAN principle 2 (no prebuilt `.o`)
   cannot be satisfied. Owner: NativeUfs/kits recovery (phase 1).
2. **k27-tree uncommitted state (HIGH — blocks byte-identical KC).**
   `kc-build273-piano.py` is untracked and `kc-build.py`, `kc_native.py`,
   `kc27-layout.py`, `segaddrs.*`, `kc-keep.txt` are modified vs HEAD
   (Nov 10). The exact fix14-era script hashes must be committed/pinned.
3. **F1 bundle snapshots without provenance (HIGH — blocks bundle
   reproduction).** `f1-stage-c-work` / `f1-stage/mesa` have no `.git`;
   upstream commits unrecorded; Rust FFI source revision unknown.
   Bundle script records no source hashes. Partially closed 2026-12-20
   (Round 4): locked headers `nmv2_transport.h` `d1d59f23…` and
   `nmv2_transport_a830_ffi.h` `b400afe5…`, plus `a830_ffi.rs`
   `fd5298f3…` (unchanged through Round 2/3), are now registered in
   `inventory.json` (owner: Lead). Remaining gap: upstream commits and
   bundle-script source-hash recording.
4. **fix14-era image scripts only in parallel checkouts (MEDIUM).**
   `common.py` `76f66d15…` / `build-ram-images.py` `0e075841…` exist
   only under `local/v9-0098-test` and `local/unixnu-efi-work` (non-git).
   Copy into the repo (or restore the `macos` guard) and pin.
5. **FD build chain untraced (MEDIUM).** `piano-uefi-A-bundled.fd`
   `946982d6…` exists only in `backups/neon-efi-pre/`; its inputs
   (neon-efi source, toolchain) are not inventoried.
6. **Stale firmware pin (MEDIUM).** `gen80000_sqe.fw` pin
   (`30ee3301…`) does not match any on-disk copy (`9c8f009b…`); decide
   pin update vs firmware restoration and record the extraction source.
7. **Toolchain provenance (MEDIUM).** Darwin cross toolchain source,
   exact Debian package versions, and `llvm-nm` version not captured;
   needed for the Containerfile.
8. **Trustcache base full hash / ADT input hashes (LOW).** Base
   trustcache `c5b6ebad…` prefix only; ADT input file hashes to fill in
   phase 1.
9. **Class C handling (LOW, by design).** Sensor pack and ADT embed
   device-personal data; they must be supplied via `local/identity.json`
   and never committed — verify `verify.sh` derives them reproducibly.

## 9. Round 3 tests and `bo-lifetime-r2-candidate` profile (2026-12-20)

Test sources (class A, untracked, owner: metal-cpu-tester; pre-Round-3
backup `~/bo-lifetime-validation/round3-backup/`):

| Item | Round 2 sha | Round 3 sha |
|---|---|---|
| `bo_lifetime_host/bo_lifetime_host.c` | `53fd55e2…` | `b6bb9229…` |
| `bo_lifetime_host/harness_backend.c` | `ae4a1830…` | `91b6e9b4…` |
| `bo_lifetime_host/harness_backend.h` | `0fce05fa…` | `127a6b7e…` |
| `bo_lifetime_host/build_host.sh` | `a4095729…` | `a4095729…` (unchanged) |
| `bo_lifetime_host/calloc_wrap.c` | `a68c6adc…` | `a68c6adc…` (unchanged) |
| `bo_lifetime_host/README.md` | `ac68af2b…` | `ac68af2b…` (unchanged) |
| `PianoA830/adreno830/tests/test_submit.cpp` | `9941cb37…` | `3e857a10…` |
| `PianoA830/adreno830/tests/test_vm.cpp` | `328c408a…` | `328c408a…` (unchanged) |
| `PianoA830/adreno830/tests/test_userclient.cpp` | `fcba45f1…` | `fcba45f1…` (unchanged) |
| `PianoA830/adreno830/tests/run-host-tests.py` | `c11ccc4c…` | `4de83ed9…` |

Both test directories are now in `inventory.json` `watch_dirs`.

Profile `bo-lifetime-r2-candidate` (machine-readable:
`profiles/bo-lifetime-r2-candidate.json`; component hashes:
`releases/bo-lifetime-r2-candidate/SHA256SUMS`):

| Item | SHA-256 | Status |
|---|---|---|
| macOS image | `b2d23c32…` | generated 2026-12-20 on Debian; not device-tested |
| UEFI image | `ece6bd9f…` | generated; same as fix14-21g |
| build record json | `f6639bc7…` | generated |
| KC | `0f7f2025…` | generated (keeping 60) |
| trustcache | `f42a11ee…` | base + bundle CDHash `f92c9d32…` |
| bundle binary / CDHash | `c4be1c51…` / `f92c9d32…` | generated from Round 2 transport/FFI |
| PianoA830 Submit/Vm/Ring `.o` | `4f7dd106…` / `258abf2d…` / `efb25436…` | generated |
| fix14-era scripts | `76f66d15…` / `0e075841…` / `f78ac9dc…` | backup-only copy `~/bo-lifetime-validation/candidate-r2/tooling-fix14/` (active tree untouched); recovery: `local/v9-0098-test/src` |
| Calibration | `7a925377…` | byte-for-byte reproduction of fix14-21g |
| bootargs (8-CPU) | `dd9948c4…` (2934 B, tail 1953 B) | same as fix14-21g; 120 Hz only, `macos` + `data-store-lba=117005114` + `data-persist=2` |

## 10. Multi-system switching (PLAN §8) — CORRECTED for the user's device

> Correction (2026-12-20): the earlier version of this section described
> upstream lenzhang's 512 GB reference unit (`docs/persistent-boot.md`).
> That is **not** the user's device. The facts below are from read-only
> inspection of the user's device (Debian piano-debian).

**User's device:** RAM 24 GB (MemTotal 22,966,628 kB); UFS ~1 TB
(`sda` 983.4G, Hynix HN8T371ZJKX154, LUN 0, 4096-byte blocks,
2,062,245,888 x 512 B). Partition table (4K LBAs):

| # | Name | Range | Size | Content |
|---|---|---|---|---|
| 33 | `super` | 224256–3632127 | ~13.3 GB | Android super |
| 34 | `userdata` | 3632128–37186559 | 128 GB | Android userdata |
| 35 | `sunuefi_esp` | 37186560–37710847 | 2 GB | vfat, mounted at `/boot/efi`; systemd-boot 262.2-1 entries for Linux |
| 36 | `sunuefi_root` | 37710848–71265279 | 128 GB | ext4, **Debian root, on UFS** (not an SD card) |
| 37 | `windows` | 71265280–110586879 | 150 GB | Windows |
| 38 | **`macos`** | **110586880–257780730** | **561.5 GB** | macOS Data store window (see below) |

There is **no `linux_rootfs` / `linux_data`**.

**Boot chain: UniXNU, not SunUEFI.** `sunuefi_esp` / `sunuefi_root`
and the `7.3.3-piano-sunuefi` kernel name are leftovers of the
SunUEFI installation (github.com/slwyts/Project-SunUEFI, KernelSU
module rewriting active BOOT to a SUNUEFI-SPLITv1 wrapper); the
active chain is XBL → ABL → `boot_a` (BootShim + UniXNU FD) →
UniXNU menu (`unixnu.toml`, on the vfat ESP #35 — backup-evidenced;
live `/boot/efi` is not readable without sudo) → entry: `macOS`
(xnu, `Payloads/kernel.macho`), `MiOS` (action → Android), `Linux`
(`Linux/vmlinuz`, `LABEL=PIANOROOT`), `Windows` (efi `bootmgfw.efi`,
**reserved, not installed**). Debian runs
`root=PARTLABEL=sunuefi_root`; `7.4.0-rc2-piano113` is a later build
in `/boot`. macOS uses the persistent Data store over the `macos`
partition. **The `windows` partition #37 is reserved for a fourth
system: never write to it; detection may only read its label and
boundaries.**

**Store LBA is device-specific.** `store_first(257780730, store_blocks)`
in the fix14-era `common.py` `macos` branch hard-codes the end LBA of
**this** device's `macos` partition, giving `data-store-lba=117005114`.
It is not portable to other capacities. `native_ufs_store_open` /
`store_first` / `check_store_size` all assume the absolute LBA.

**Upstream reference unit (contrast only):** lenzhang's 512 GB unit
uses #35 `linux_rootfs` 56060928–71527423 and #37 `esp`
71527424–71789567, with a 200 GiB store over `linux_data` (first LBA
71859642) — see `docs/persistent-boot.md` §1/§13.8. Do not apply
those numbers to the user's device.

**Reset to fastboot:** `piano-reset-after=N piano-reset-to=bootloader`
(k27 0057: PMIC SDAM restart reason) routes resets to ABL fastboot.
Boot-flag selection lives in `firmware/selector/` (SDAM `0x71:0x49`);
the frozen `5ba8df86` encoding lacks `ONCE_LINUX` / `ONCE_FASTBOOT`.

**Menu/keyboard DXE:** `PianoCoverKeyboardDxe` (WN8030 backlight
`0x23 = 80` in v6.2); FD `piano-uefi-menu-keyboard-v6.2.fd`
`747efae0…` (3,145,728 B); scripts/patches archived in
`docs/handoff/menu-keyboard-v6.2/`.


**Auto-adaptation (see `docs/archive/testkit/PERSISTENT-DISK.md` §1):** XNU
window is fixed per build (`make-piano-adt.py --ram-window`,
`DARWIN_WINDOW_MAX` 13 GiB / `OLD_MAX` 8 GiB in
`tooling/adt/check-ram-window.py`); volatile disk is a fixed
`data-volatile-mib=3072` bootarg; GPU windows are generated from
the boot DT (`gen-piano-gpu-inputs.py`). `native-ufs-root-part=macos`
already finds the partition by name; `data-store-lba=117005114`
is still an absolute LBA. Recommended: one generic image + a
read-only `detect` script that re-parameterizes `--ram-window`
and `data-store-lba` (no recompilation); boot-time GPT-label
lookup in NativeUfs later.

## 11. Three-system gaps (sorted by risk)

1. **Store LBA hard-coded to one device (HIGH).** `data-store-lba`
   117005114 derives from this device's `macos` end LBA 257780730;
   any other capacity or layout needs a different value, and the
   `macos` branch was lost from current `common.py` (see
   `docs/handoff/kc-drift/STORE-GUARD.md`).
2. **SunUEFI install not scripted in this repo (HIGH).** The
   KernelSU module + SPLITv1 BOOT rewrite come from
   Project-SunUEFI (upstream); this repo has no install script for
   it. A first-time tester must follow upstream's flow.
3. **Boot-flag encoding incomplete (MEDIUM).** Frozen `bootflag.h`
   cannot express `ONCE_LINUX` / `ONCE_FASTBOOT`.
4. **Debian install provenance missing (MEDIUM).** Image source,
   kernel build recipe, and package list are unrecorded.
5. **OS4.0.5 layout unverified (MEDIUM).** Partition numbers/LBAs
   are pinned to OS3.0.303.0; an OS4.0.5 unit may differ (see
   `docs/archive/testkit/FEASIBILITY.md`).
6. **Menu-keyboard v7/v8 state (LOW).** v7/v8 handoff dirs exist with
   reports/scripts but no final FD hash recorded; v6.2 is the last
   fully verified FD.

## 12. Draft design: `tools/multiboot/` (§8.2)

All three scripts are read-only until `apply.sh` is explicitly
confirmed. Nothing in `detect-layout.py` or `plan.py` writes.

### `detect-layout.py` (read-only)

- Input: UFS GPT dump obtained by a maintenance RAM image or a
  read-only `fastboot` / `dd` of the GPT header+tail (never writes).
- Output: JSON report — partition table (numbers, names, first/last
  LBA, sizes, GUIDs), Android slot state, presence of #35/#37, store
  windows computed for the given seed.
- Safety: accepts only layouts matching a registered template
  (OS3.0.303.0 initial layout / §13.8 current layout). Any unrecognized
  layout → refuse with the exact differing entry; no plan is produced.

### `plan.py` (read-only, dry run)

- Input: `detect-layout.py` report + target profile (e.g. ESP payload,
  store mode).
- Output: human-readable plan file — GPT byte diff (must be ≤ the
  registered 100-byte shape), `dd` ranges, backup targets, SHA-256
  read-back verification steps, rollback commands. Exits without
  executing anything; requires the user to confirm explicitly.

### `apply.sh` (writes, confirmation-gated)

- Input: a confirmed plan file (hash-checked against `plan.py` output).
- Steps, in order: (1) back up primary+backup GPT and every affected
  partition to a timestamped directory; (2) verify backups by SHA-256
  read-back; (3) apply GPT changes (`build-gpt.py` output only);
  (4) write ESP payload; (5) verify every written range by SHA-256
  read-back; (6) record rollback state. Any failure aborts and offers
  rollback from the backups.
- Forbidden always: writing `boot_a`/`boot_b`, `vendor_boot_*`,
  `init_boot_*`, `xbl`, `abl`, `tz`, `hyp`, `vbmeta`, `dtbo`,
  `persist`, `userdata`, `super`, `metadata`; `fastboot flash` in
  default end-user scripts (RAM boot only).

## 10. Round 4 production fixes (2026-12-20)

| File | Previous SHA-256 | New SHA-256 |
|---|---|---|
| `native-metal-v2/f1-stage-c-work/unixnu-nativemetal/cpp/transport-a830-ffi/vendor_nmv2/src/nmv2_transport_iokit.c` | `41035eaa11114d9fb55bbf6a3185b810718ee7d9312318f5c03982be543aa100` | `57d5f084fa956fd1d7a5fc5b34ec81ad767ca68bcd20c71c75a6bca52519770e` |
| `native-metal-v2/f1-stage-c-work/unixnu-nativemetal/cpp/transport-a830-ffi/src/nmv2_transport_a830_ffi.c` | `1e86f290e10a03cd5f31c11b14cee515925dfdb4ce547335b02925fd4da797a5` | `a58b10cc4b9d437c523fea9d98a8e2c5b0725a1f061e6781fea485f5a0beb84e` |
| `native-metal-v2/f1-stage-c-work/unixnu-nativemetal/cpp/transport-a830-ffi/vendor_nmv2/include/nmv2_transport.h` | `d1d59f23…` | `bb4dc641af9f144dc9b13bdec03b9730a030e21e892aeab6e93e48ffdf735b39` |

Owner: metal-phase2. Recovery: pre-round4 backups in
`~/bo-lifetime-validation/pre-round4/`. Kernel sources unchanged
this round (`NativeAdrenoSubmit.cpp` `580fce31…`, `NativeAdrenoVm.cpp`
`d5674046…`, `NativeAdrenoRing.cpp` `9808c73c…`).

## 13. Seed and GPU bundle origin

### 13.1 How the base seed `8ce07faa` was made

Chain (evidence: `docs/data-store.md` §9, `docs/data-store.md` §7,
`tooling/persist/base-seed.py`):

1. **Input seed** — the Data volume of a macOS **27.0.1** install,
   `out/inputs/scratch-data.img`, identity `469ed440…` (file
   `5b320c47…`). The 27.0.1 install itself is DroidVM-lineage: it
   carries the `org.droidvm.run.0` boot job running `settime.sh`
   (clock/timezone). **No script in the repo builds the 27.0.1 input
   from an IPSW** — the install was made once, offline, and its Data
   volume extracted as `out/inputs/scratch-data.img`. This is the
   largest open-source gap in this chain (see §13.4).
2. **Staging** — current pure-Linux path uses
   `tooling/userland/make-k273-data-seed-linux.sh` (`mkapfs` + `apfs-dkms`) and
   `tooling/userland/stage.py --gpu-bundle` to put the Metal plugin into
   `/Library/GPUBundles` (IOGPU's first search directory; `/Library` is a
   firmlink into Data), update the boot job, and prepend a trust module.
   (Historical note: `tooling/k27/stage-soft-metal.py` was the legacy macOS-only
   staging helper prior to Linux `apfs-dkms` support.)
3. **Pinning** — `tooling/persist/base-seed.py pin --seed --trust`
   records the pair in `out/persistent/installed.json` / `base-seed.json`.
   The seed identity is SHA-256 over `SHNGSEED2`, the logical size,
   and every nonzero 4 KiB page with its index (`common.seed_info` /
   `SeedDisk.h seedIdentity`).
4. **Result** — base seed `8ce07faa…` (`out/v13.20-erhai-seed/scratch-data.img`,
   82,857,216 bytes sparse, file SHA-256 `7ec2f7fb…`). `cs-native4k-skip=1`
   is a kernel flag (k27 0067), not a seed patch; no other system
   patches are baked into the seed.

**Byte-reproducible? No — by design.** `data-store.md` §9.1: every
read-write APFS mount changes the container superblock, checkpoints
and inode times, so "a seed is therefore never reproduced: neither
from another checkout nor from the same one". Functional
reproduction (stage your own 27.0.1 input the same way) is possible;
byte-identical reproduction is impossible.

### 13.2 Base trustcache `c5b6ebad…` (18,894 CDHashes)

The base trustcache is the kernel's original trustcache plus **one
prepended module** (`trust_bundle` in `stage-soft-metal.py:111`,
`stage.py` uses the same): a version-2 module (identifier =
uuid5 over `unixnu-piano-soft-metal:` + sorted CDHashes) holding the
CDHashes of every staged Mach-O the base trustcache lacks (plugin,
front-end, Rust bridge, dylib, userland binaries). It pairs with the
seed by pinning (`base-seed.py pin --seed --trust`): `build-esp.py`
refuses a `--layer` whose trustcache does not extend the base's, and
`check_store_size` binds `data-store-lba` to the seed identity.

### 13.3 GPU bundle injection paths

| Path | Where the bundle lives | Scripts / parameters |
|---|---|---|
| Seed mode | Inside the seed copy at `/Library/GPUBundles/<name>.bundle`, trust via prepended module | `stage-soft-metal.py` (macOS APFS mount); `stage.py` seed mode `--gpu-bundle` |
| ESP layer mode (persistent installs) | Layer files on the ESP; installed onto the running system by `install.sh`; seed untouched | `stage.py --live DIR --gpu-bundle BUNDLE --installed-trust <base trust>` → `build-esp.py --layer DIR` (uses the layer's trustcache) |
| RAM image | Bundle inside the seed packed into the single image | `build-ram-images.py --seed S --trust T` packs FD + kernel + ADT + trustcache + seed |

- **Volatile RAM boot (`data-persist=0`)**: the seed and bundle are
  packed into the single RAM image — no extra file or partition
  needed. `build-ram-images.py` picks `data-persist=0` automatically
  for any seed that is not the installed one.
- **candidate-r2 / fix14-21g**: fix14-21g's trustcache
  (`0c8fc418…`) differs from the base (`c5b6ebad…`), consistent with
  a layer trustcache (base + one module) rather than a restaged seed.
  The exact candidate-r2 layer invocation was not re-verified in this
  pass (its `run-image.sh` lives in a parallel checkout) — see gap
  list. The GPU bundle CDHash on the candidate is `f92c9d32…`.

### 13.4 Minimal reproducible path for open source

Users generate the seed from their own IPSW download, then inject
our bundle and trustcache:

| Step | Script exists? |
|---|---|
| IPSW 27.0.1 → Data volume input seed (`out/inputs/scratch-data.img`) | **Missing** — no script; one-off manual install/extract (DroidVM-lineage) |
| Stage bundle + userland into a seed copy (APFS mount) | Yes — `tooling/k27/stage-soft-metal.py`, `tooling/userland/stage.py` (macOS only for the APFS mount) |
| Stage as ESP layer (Debian-compatible, no APFS mount) | Yes — `tooling/userland/stage.py --live` + `tooling/persist/build-esp.py --layer` |
| Pin seed + trustcache | Yes — `tooling/persist/base-seed.py pin` |
| Build RAM image / ESP | Yes — `tooling/bootimg/build-ram-images.py`, `tooling/persist/build-esp.py` |

Comparable approaches (prior-art, not verified line-by-line):
Droid-VM/macOS-DroidVM ports UniXNU to crosvm/Gunyah and ships
encrypted kernelcache binaries — the seed's `org.droidvm.run.0` boot
job originates from this lineage; X1's `install.md` uses the same
ESP + trustcache pattern. The missing piece unique to piano is the
IPSW→input-seed extraction script.

### 13.5 Gaps (seed & bundle)

1. **IPSW → input-seed script missing (HIGH).** 27.0.1 install and
   Data-volume extraction were one-off manual steps; a first-time
   teammate cannot reproduce `out/inputs/scratch-data.img` from the
   repo alone.
2. **APFS seed staging on Linux (RESOLVED).** Superseded by
   `tooling/userland/make-k273-data-seed-linux.sh` (`mkapfs` + `apfs-dkms`) and
   `tooling/userland/stage.py`; macOS is no longer required for Data seed
   creation or staging (only legacy `stage-soft-metal.py` still requires macOS).
3. **candidate-r2 layer invocation unrecorded (MEDIUM).** Whether
   candidate-r2/fix14-21g used `--layer` or a restaged seed is not
   in the current checkout's records.
4. **Base seed byte-reproduction impossible (LOW, by design).**
   APFS metadata churn; only functional reproduction is possible.
   Documented in `data-store.md` §9.1.


### 公共构建审计改动

`inventory.json` 的 `oss_audit_source_changes` 记录从公开基线重新整理的构建和验证输入。
每个条目包含旧 SHA-256、新 SHA-256、来源提交、类别 A 及状态。可执行位由 Git 记录。
Linux 全链路和设备验证仍须使用相应构建产物的独立清单。

### 21 GiB 窗口、120Hz v2 profile 与运行时同步改动

monorepo 公开 main 基线上的交付同步进 `inventory.json` 的 `oss_audit_source_changes`（来源统一记为 `public-main`）：

- 更新既有登记项的新 SHA-256：`tooling/bootimg/build-ram-images.py`、
  `tooling/firmware/build-fd.sh`、`tooling/userland/make-k273-data-seed-linux.sh`、
  `configs/k27-adt.toml`、`tooling/native/piano-policy-agent/piano-policy-agent.sh`。
- 登记本次修改的其余源文件：`configs/k273-adt.toml`、`configs/userland.toml`、
  `firmware/patches/unixnu/0002-devicetree-owned-memory-up-to-13-GiB.patch`、
  `tooling/adt/check-ram-window.py`、`tooling/adt/make-piano-adt.py`、`tooling/persist/common.py`。
- 登记新增源文件（旧 SHA 为空）：`configs/profiles/piano-120hz-v2.toml`、
  `tooling/adt/profile_args.py`、`tooling/native/piano-persist/piano-persist.sh`、
  `tooling/native/piano-persist/org.piano.persist.plist`、`tooling/userland/sync-runtime.sh`、
  `drivers/PianoThermal/thermald/piano-thermald.c`、`drivers/PianoThermal/thermald/ThermalNotifyMap.h`、
  `drivers/PianoThermal/thermald/org.piano.thermald.plist`、
  `firmware/patches/darwinboot/0004-DarwinBoot-window-up-to-21-GiB.patch`、
  `firmware/patches/optional/mu-silicium-v6.2/0010-pianoPkg-coverkbd-backlight-v6.2.patch`、
  `docs/archive/firmware/cover-keyboard-backlight.md`、`tools/tests/test_profile_and_userland.py`。

内存窗口现为可选 9/13/21 GiB 档（默认仍 13 GiB），`check-ram-window.py` 与
`build-fd.sh` 的 DarwinBoot 上界检查同步到 0x540000000；`make-piano-adt.py` 在请求超过
13 GiB 时把临时 dtb 的 `/memory` 节点与 `payload.dram_size` 扩到 0x540000000 后再生成。
公开 profile 不含设备 LBA、序列号或 MAC；`data-store-lba` 由构建期环境变量提供
（`check_store_size` 仅在显式给出 `PIANO_MACOS_PART_LAST` 时强制精确窗口）。
Linux 全链路和设备验证仍须使用相应构建产物的独立清单。

2026-12-20(k273 补丁系列与 OSS parity 门禁回迁):`patches/k27` 0080/0081、`patches/k273` 0002–0007、`tools/check-oss-parity.py` 与 `tools/tests/test_oss_parity.py` 共 10 个新增公开文件已录入 `oss_audit_source_changes`(旧 SHA-256 为 null,即新增);`AGENTS.md`、`tools/check-kc-gates.py`、`tools/tests/test_kc_gates.py` 三条既有跟踪条目已同步为当前内容哈希。`python3 -B tools/repro-check.py --public` 退出 0。

### 2026-12-22 XNU `k273` Series (`0008`–`0014`) & `k273-kc/0001` Reproducible Sync
- `k27/patches/k273/0011-bsd-vm-code-signing-text-fixups-from-chosen.patch`: `null` -> `bc09801c371145bb15d9f76d860e07c1368319bb464fc3663bbb11cee9a69fad` (Class A, `committed`)
- `k27/patches/k273/0012-bsd-sandbox-sysctlbyname-vmm-rebind-and-pagesize-read.patch`: `null` -> `8ab518ecacff15376fbe7b2d8146c35535eccd70f935bc488ec62102da578279` (Class A, `committed`)
- `k27/patches/k273/0013-arm64-oryon-ssbs-isar0-ccidx-inner-shareable-pipt-wc-and-idle-pop.patch`: `null` -> `79f40c09888341f81948c7dd1e48d4544149d147e1995000fb1883aa702d5f90` (Class A, `committed`)
- `k27/patches/k273/0014-sched-amp-fast-spill-ecore-stickiness-and-ui-critical-tg.patch`: `null` -> `c03a3bcd40e43e9e9e1a9b162661456cb07aac6c9a2b68f5ed5cc32719b14a84` (Class A, `committed`)
- `k27/patches/k273/0015-arm64-piano-cpuidle-quick-return-wfi-and-residency-gate.patch`: `null` -> `e807588e389ad6f035442224c15b0a33c3b1aa5a5ce3ebcd7f242173a4910dad` (Class A, `committed`)
- `k27/patches/k273/0016-config-strip-dev-assertions-and-ubsan-codegen-keep-abi.patch`: `null` -> `0072f44b639a061df2c7ca9ada7418f958270b815c7cecc3e0244062ee4ce720` (Class A, `committed`)
- `k27/patches/k273/0017-arm64-sched-ecore-affinity-ssbs-toggle-and-el0-timebase-fast-trap.patch`: `null` -> `54fc5aa507aae42236e8f5a2bd8d77a14f63e5c89fa33ebe4170e6dd1fc299af` (Class A, `committed`)
- `k27/patches/k273-kc/0001-kc-the-27.3-mac17j-collection-as-the-base.patch`: `e93b43c33e8a8000ed23d2b2aaa6c9840d0527d628a0d0a53288d53d64710378` -> `c93568ae0d7765af55422aa68dc6c3df27d7e3dfab1f94d5a3de7e863b8cae0d` (Class A, `committed`)
- `k27/patches/k273/README.md`: `de0adc977750d51124095e1f4ad038f7ff26bbb7869f58af2e56c9d69fbd7b30` -> `fb7252e224b289d6b6fea8c1e63d9ea7e9e7633ceaaabdc6bf563aa4e7c06a78` (Class A, `committed`)

### 2026-12-22 Thermal/Touch/A830 KMD & 120Hz Profile Reproducible Sync
- `tooling/k27/build-native-piano-touch.sh`: `9e7ffb555e3acedc8bc18f6683f80ae455a440fb6ce20e22c2d5e791eba63837` -> `75a1afb9e2c454b49280874f94ee87c3cb576b0a284a2f49c46b8be6302730bf` (Class A, `committed`)
- `tools/check-kc-gates.py`: `8932e70dfd6163eb8d7a9f44b98fe5ad141826bd78a1aa6d436a635333708d9e` -> `eecbe69a4b15fe1994aee94d2118d58a09bdd76c12be0022bb80249fcbc032c5` (Class A, `committed`)
- `tooling/adt/make-piano-adt.py`: `a99fef6cb718c19c9bf15a35be7daf2e515fe6e23039055ce0e2fbab300f53d9` -> `255ad7deb53f6db08fcb7ea471fa8afc4069b5baf7899f93ccf3fb8cd9700b11` (Class A, `committed`)
- `configs/profiles/piano-120hz-v2.toml`: `4f4c8bf76d3df048904eeffc226bec26a01e6fd5d9dfd915af6ddbcaaadd2868` -> `7fae46acc14bd48935e2283c6afcc828d3472ca93b62ad935113556eb062a2f1` (Class A, `committed`)
- `header.kernel.NativeAdrenoMemory.h (drivers/PianoA830/adreno830/NativeAdrenoMemory.h)`: `763e6e2b3bef68a7cb193a77f73691cfd1a1dda752eed8d4772728f686d3ca23` -> `a135fa37eda86618afa98afa50e01d0f6b78e04f93627f7080f9ea866476e2f2` (Class A, `committed`)
- `header.kernel.NativeAdrenoSubmit.h (drivers/PianoA830/adreno830/NativeAdrenoSubmit.h)`: `9bf9bd2e2bc2446ec7dbed090771294ed37c540164abf8a1fe3b9619d716c6b8` -> `02d743df4810c306366c4de0d9cbfd45f6c25708f75b0dd70ba7f29680233620` (Class A, `committed`)
- `gate.check-kc-gates.py (tools/check-kc-gates.py)`: `d0c92b7da83c0224272928f8f1b3abb0c24f731aef9a96b3a3b770753cc5a6ce` -> `eecbe69a4b15fe1994aee94d2118d58a09bdd76c12be0022bb80249fcbc032c5` (Class A, `committed`)
- `drivers/NativeGopDisplay/tests/gop_host.cpp`: `7418f6f58f734ec08f4e83a934ff4c40b2aef9852d00c027f2a9f65802936e0b` -> `45a08e3e23d9e86dec3cde72506026aea8a493333996c63bac1005bb7de89995` (Class A, `committed`)

### 2026-12-22 Compositor Scheduling, Scanout Anti-Flicker, DMA4 Cursor Park & 120Hz Profile Sync
- `items[kernel.src.NativeAdrenoSubmit.cpp]` (`drivers/PianoA830/adreno830/NativeAdrenoSubmit.cpp`): `c11e061902340a02eb9c15e7acc178d81be199c8d2ebfa24efa514a3527cf8f9` -> `99cfbe58d7e6e5dc2a229256628e208c1bd5ce8b661edaf05b9aa8886b52decb` (Class A, `committed`)
- `items[today.NativeAdrenoSubmit.cpp]` (`drivers/PianoA830/adreno830/NativeAdrenoSubmit.cpp`): `c11e061902340a02eb9c15e7acc178d81be199c8d2ebfa24efa514a3527cf8f9` -> `99cfbe58d7e6e5dc2a229256628e208c1bd5ce8b661edaf05b9aa8886b52decb` (Class A, `committed`)
- `items[test.kernel.test_submit.cpp]` (`drivers/PianoA830/adreno830/tests/test_submit.cpp`): `67b16fe932dfae1f6952f9fde2fd8e549aeac4d5d7478e5510fd3f0e255ec2df` -> `6494b1c281357bf5f6623538c449d4293dcd79afebdd4ff687987b9009630393` (Class A, `committed`)
- `items[header.kernel.NativeAdrenoSubmit.h]` (`drivers/PianoA830/adreno830/NativeAdrenoSubmit.h`): `02d743df4810c306366c4de0d9cbfd45f6c25708f75b0dd70ba7f29680233620` -> `c8192d441d1d7bb251b0dcd5a4719cafa03b1eb33489eca6b41d7b0acafd9add` (Class A, `committed`)
- `oss_audit_source_changes[drivers/NativeGopDisplay/tests/gop_host.cpp]` (`drivers/NativeGopDisplay/tests/gop_host.cpp`): `45a08e3e23d9e86dec3cde72506026aea8a493333996c63bac1005bb7de89995` -> `b2d74c1e4fa3fcf02d43333861b92e28298a71ec6c93ed80e376b8af7f0e41b7` (Class A, `committed`)
- `oss_audit_source_changes[configs/profiles/piano-120hz-v2.toml]` (`configs/profiles/piano-120hz-v2.toml`): `2db17fe45a2fdda83781d2c5d7f69e9269cd4507fe73f02b5bc6d1e6a1f786ad` -> `4bc8490bda465aa132905b61eb26c3492a0fc684b2db16d342a045e9f2719fe0` (Class A, `committed`)

### 2026-12-22 Linear Scanout Flex, Guarded DMA4 Cursor, Touch Firmware Packaging & Default Threshold Sync
- `oss_audit_source_changes[drivers/NativeGopDisplay/tests/gop_host.cpp]` (`drivers/NativeGopDisplay/tests/gop_host.cpp`): `b2d74c1e4fa3fcf02d43333861b92e28298a71ec6c93ed80e376b8af7f0e41b7` -> `cf9a5187b22638b1ac04c54c414a4a0a30c24cb2b66bb2f1fb73689c493d3ed4` (Class A, `committed`)
- `oss_audit_source_changes[tooling/k27/build-native-piano-touch.sh]` (`tooling/k27/build-native-piano-touch.sh`): `75a1afb9e2c454b49280874f94ee87c3cb576b0a284a2f49c46b8be6302730bf` -> `b48b482c8634443f61a89b1a063a7ce5965c594dd269d590f93ebdd1d3c3900c` (Class A, `committed`)
- `oss_audit_source_changes[configs/profiles/piano-120hz-v2.toml]` (`configs/profiles/piano-120hz-v2.toml`): `4bc8490bda465aa132905b61eb26c3492a0fc684b2db16d342a045e9f2719fe0` -> `6337f41a7ff0057c1dcf6939fe6fe2fca0d66b9ea0a5da5481f887d9968c07a5` (Class A, `committed`)
- `oss_audit_source_changes[configs/profiles/piano-120hz-v2.toml]` (`configs/profiles/piano-120hz-v2.toml`): `6337f41a7ff0057c1dcf6939fe6fe2fca0d66b9ea0a5da5481f887d9968c07a5` -> `740c4ce6fd15c93fd5464fe058f5725272584ecdd8de231edcfc7a994b5caf97` (Class A, `committed`)
- `oss_audit_source_changes[configs/profiles/piano-120hz-v2.toml]` (`configs/profiles/piano-120hz-v2.toml`): `740c4ce6fd15c93fd5464fe058f5725272584ecdd8de231edcfc7a994b5caf97` -> `9a6d884a6b35f88324ac670f5e49629c35e1c20e413fce10de77c696b4d88864` (Class A, `committed`)
- `oss_audit_source_changes[tooling/native/piano-policy-agent/piano-policy-agent.sh]` (`tooling/native/piano-policy-agent/piano-policy-agent.sh`): `501bee49bbd56e58570b0aca4a7223e94c0dba21e1be0a90406522d7895ef71b` -> `7ac65e652533450e550c11344890942e78a6ffe0c714c408ef5281e058ae3daf` (Class A, `committed`)
- `oss_audit_source_changes[configs/userland.toml]` (`configs/userland.toml`): `43cd6f3ff7873f04aeb4f9c0e05e3875bb870fca8b9b06c83d6508af41d32b7a` -> `e642f23710b1b47173b337dbbb1689101f7ab8dacd2a47d20587c88fcf8d9300` (Class A, `committed`)
- `oss_audit_source_changes[tooling/userland/sync-runtime.sh]` (`tooling/userland/sync-runtime.sh`): `41634a8a0d4058db9159222157faf83cc0c579c183bdbc76d03a3e3f6c361359` -> `6eb1e1a6dbbef1a14f2ccdb0f9d1d05086b297e8f7076bb0a7bce4808c7f1b9c` (Class A, `committed`) — install Bluetooth path1 launcher & LaunchDaemon plist alongside runtime sync

### 2026-12-22 Linux Zero-KDK k27 Bootstrap, Portable Toolchain & CI Artifacts Sync
- `configs/unixnu.lock`: `3aaf953eb27a76a7c7e5432cab6219f52266ce68bc7720e712acfb8dc8ef7888` -> `14092589576238da471a684da59f16f02bfa78beaed9a173533f956578d07eec` (Class A, `committed`)
- `docs/BUILD-GUIDE.md`: `b14e6fd190bba587c4093f6607db8265adbb1f235f71437723ac40109007eac6` -> `d38e8622b22da8cbe141ebd2eeb508cf923e2d7f9850f43aca38cfde82eeb5e6` (Class A, `committed`)
- `metal-v2/bin/darwin-a830-cc`: `5e73a26f4f345d57146757c35ec4d9cc189cea2b299e13e3418ddb9e59dbf9cc` -> `5953a92c35d498de4d66f7331947327ab87e6428e427516829d8da86580d7272` (Class A, `committed`)
- `metal-v2/bin/darwin-a830-cxx`: `a9f0dbb83fdf42beefaea87c96e83ac16e04c711647fce1a313330fac835b196` -> `1ec777c5c2d406fb457dec141b93d3bd9bb1a6e246283fa5c61e00f11d887897` (Class A, `committed`)
- `metal-v2/bin/darwin-a830-ld`: `39dfe5f06d56894a69aff09d50f21751ad0b73e8335b466e3c15986a89796196` -> `333cddab1f5a508a7821fb611989abb8980725bf01a15383a9bbecd54584d133` (Class A, `committed`)
- `metal-v2/build-bundle-f1-a830-debian.sh`: `4c2f03a4e224b1d797bd675b7d1a4bd8fcc68ff9bf2c7d6db94998aab1cbee64` -> `48d6eed930765fd4a6b75db752509956cd4c31c789e7b64344106b94d6944363` (Class A, `committed`)
- `tooling/ci/k27-kernel.sh`: `5c5c5523855a09745c93769839ac5afef49801f209bcaa04fa966cf9fd40309f` -> `94dee3ec9a90123e909d6a704ad809becc3d2540566e5df3443dc7806e3d7084` (Class A, `committed`)
- `tooling/firmware/build-fd.sh`: `70fffd0ee9a02e7ce6db4f44868af47c3bb181d9db2f7821b6d6cd4a17014690` -> `5a78111066ad65c760ecc31bdb4022cbce27608f25f0fe0cbb744fef99439f95` (Class A, `committed`)
- `tooling/k27/build-native-gop-display.sh`: `0465d552120a530b4b76128f142abf8d197b2892aae47c6534ca8e3a62e95019` -> `4c0b64322cd8ed6dcfa63257d81ccc48cacf7db0f121df13ded02b6f048071b8` (Class A, `committed`)
- `tooling/k27/build-native-image.sh`: `de53387b5e1fe4f53aa6806403de7135c174ca670b80a9ca4d10506846401156` -> `b2ede3ca09edd85c072c847719d3e123cb3e310eacd74283018d97fa98253c7f` (Class A, `committed`)
- `tooling/k27/build-native-piano-a830.sh`: `f7a6ac3f07a5019e43ee0b44137c3b4deaedd472eb8dfab390c5bf016e1e43f9` -> `b3806278248ed374fdb681234645c87a00fa188a7cec75185209c2412ab041fe` (Class A, `committed`)
- `tooling/k27/build-native-piano-keyboard.sh`: `4f6cc9a35921e89c34f932dace76095eb354b1767463593394dca8410d39f460` -> `0ed6424985a8bbbe6dbfeb6c7d95531039b880ca5db744151293b9f08b7dfad0` (Class A, `committed`)
- `tooling/k27/build-native-piano-touch.sh`: `b48b482c8634443f61a89b1a063a7ce5965c594dd269d590f93ebdd1d3c3900c` -> `187f67385271f0c251dd4a6ffdc8a807785f7978aac401e4b967f21ecba70cec` (Class A, `committed`)
- `tooling/kc/build-kc-k27.sh`: `8eb5ca712eea1551a6ee1ff0ab7b58245ff9b6c11489f61863c3be6816dc56dc` -> `e3b80931da8c15ae2212e30882a95e76e053d47d93f2239c1f29f099b56a916a` (Class A, `committed`)
- `tooling/userland/make-k273-data-seed-linux.sh`: `bb7e824ff1235372680d5fd7839a8c5ebf8e9cb4e8d4a95801fae7f4ac5c7585` -> `506e02529492dd13296dcf08fed2503f0f2afdd7615246f87e11aaf8f8f33893` (Class A, `committed`)
- `k27/patches/k27-tree/0003-build-k27-piano-linux-toolchain-and-optional-kdk.patch`: `null` -> `9a9cbac2cf9ca3d5fc4be730c80de48311380c793a5e7c220c19d70ffefbe591` (Class A, `committed`)
- `tooling/lib/portable.sh`: `null` -> `0c927f14e52c545608b241a9d95e66b7e38b990d20a2c38bdc43575f1f44f1d8` (Class A, `committed`)
- `tooling/linux/bootstrap-k27-linux.sh`: `null` -> `0dd8a82e1b6a0808a037a24ed1642fdf9666445ac5ff7994a7a0b7925d9b6dc4` (Class A, `committed`)
- `container/Containerfile`: `null` -> `1fcc03fc94c46c48dedf4fb47a3eda8cd4c76ee1ebca29afde395a14f202d80c` (Class A, `committed`)
- `.github/workflows/build-container.yml`: `null` -> `2ba237de218a06066c1b6f1fb1290488fb5195ccc5606fb6b193bf9924bbdbc4` (Class A, `committed`)
- `.github/workflows/build-artifacts.yml`: `null` -> `a4ede25ee0008d6bb18e5db686987c7ad1f682cd706181b07bacd0728105e1f6` (Class A, `committed`)
- `tools/tests/test_linux_bootstrap_and_ci.py`: `null` -> `83c3d701a73b0bb5acb296e8e3cd70650d89d9768d57f06ac225dc3568f155b6` (Class A, `committed`)
| `tooling/k27/build-native-kext.py` | `3ed3231a067d` | `39b66c3e224e` | `feat/linux-build-and-ci` | A | committed |

- `.github/workflows/build-artifacts.yml`: `a4ede25ee0008d6bb18e5db686987c7ad1f682cd706181b07bacd0728105e1f6` -> `ce23dc40d4079fc8e0a354d42e16a9404f43bec91d0c749d6c232fa9cc9974c8` (Class A, `committed`) — prebuilt/bottle/cached Metal V2 macOS deps with arm64e lld smoke check
- `tools/tests/test_linux_bootstrap_and_ci.py`: `83c3d701a73b0bb5acb296e8e3cd70650d89d9768d57f06ac225dc3568f155b6` -> `cac7c4c301d34bb5992a39084eed74e80f4c4be5747ea3f94db81c54cfd8cd4c` (Class A, `committed`) — prebuilt/bottle/cached Metal V2 macOS deps with arm64e lld smoke check


### 2026-12-23 Linux Build & Install Guide + Build-Time 3-Code CLI Sync
- `tools/gen-identity.py`: `34972c5ac14c3788d975700a2589e3c1854028aca755e4123635f266b46af63f` -> `2b14a158c8c9134bc95d1a029a8b4b897e117c348aea1b481d868e0e845b29d4` (Class A, `committed`)
- `tools/tests/test_identity_and_en0.py`: `d85adb721ae35db39fe41ac4326eae8eac9cd35758bafed52747e56912b9b90a` -> `a8c102a44b8ea834a64c158ade076e7e53f8d76fd192fc9e052e13ee8c6e65b3` (Class A, `committed`)
- `docs/zh-CN/build-and-install.md`: `None` -> `7efb0e1d4b217550826c546036144173b70812e60b238844aaa51d62b2ecdff3` (Class A, `committed`)
- `docs/BUILD-GUIDE.md`: `d38e8622b22da8cbe141ebd2eeb508cf923e2d7f9850f43aca38cfde82eeb5e6` -> `e8537e825f72e85dc7ed6cae22e0b16fe61a90716764d349ef517a5e303dcd80` (Class A, `committed`)
- `README.md`: `9f2c4dc3a33a46674b096054d2d27c8635596da1cd48b86fe754d4bb9f2440b5` -> `35c15b6d5da744b2051059ff19cf319bd61380ac74de7b12628a0e469cfcaa69` (Class A, `committed`)

### 2026-12-23 v0.7.1 Gate 6B BT MAC Allowlist Sync
- `tools/check-kc-gates.py`: `eecbe69a4b15fe1994aee94d2118d58a09bdd76c12be0022bb80249fcbc032c5` -> `b346e13cc7a3440b796f742706bb278239652bca0007a5d760a6bcf93f67a485` (Class A, `committed`) — add per-machine `/arm-io/piano-bt:bt-address` to `DEFAULT_ADT_DIFF_ALLOW`

### 2026-12-23 XNU 4K Desktop VM Parity, Shared Fixed-PAC AUTH Cache & GPU Memory Accounting Sync
- `items[kernel.src.NativeAdrenoVm.cpp]` (`drivers/PianoA830/adreno830/NativeAdrenoVm.cpp`): `ab856a2060867b7240253f50268ccbae488d6de2a1a97c7a06993b79c083b647` -> `53a93297282c07dd16853e721bdad3942cb22cfe700e00323a4294aeaba0b458` (Class A, `committed`)
- `items[test.kernel.test_userclient.cpp]` (`drivers/PianoA830/adreno830/tests/test_userclient.cpp`): `e11d9b848beb9e78975318c6ff4049492bedb6ad39957e123c248aca7e6f325c` -> `70d6b9999d7a27daf59ce2cd7b6ae9760a0780e73234d676c32b8e0614ecf041` (Class A, `committed`)
- `items[test.kernel.run-host-tests.py]` (`drivers/PianoA830/adreno830/tests/run-host-tests.py`): `b7aba3ba8674b9d246b1316fac4acb4ff6befd41736ea53372c8540061cd3a42` -> `12eb14e140a1e3669e61f4bf00ad46e6f61fd2d3ebdd1be53a15af4f48a29153` (Class A, `committed`)
- `items[header.kernel.NativeAdrenoVm.h]` (`drivers/PianoA830/adreno830/NativeAdrenoVm.h`): `ead18060b91dc840d8abd2744e03f17c3f6b6f7c49082f3b2681ec15e9ba8e09` -> `8d8ddd7c94c7f748a8e61e452007dda2affe567dae99aeb32bab00c424a3c03b` (Class A, `committed`)
- `docs/kb/runbooks/memory-diagnostics.md`: `None` -> `4fe3e70428bfb4d01e4088a7f9f1a85a853dfe7ce0a126cf483cb0a7e433c0ee` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoMapLines.h`: `f90da3ce59a050abf637fbdac469f7d7f3dfbc7630c34d0baad94885a6474e56` -> `529b0a90733be7ff04e52d497e7588dfc717fcdd3727d7382b0bce029e8c962a` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoPublish.cpp`: `502958ec766a9b565091537f08cad9bd1f0426df050c4b0a37454dd9788ba394` -> `1d4d9fc9fb299cd3de2d8dfb317eb1fbb5f4735d59d6ef8d47c3bce0f37edec3` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoUserClient.cpp`: `a4c97f6fd0f1e6a099c2dd616a85522411caf49ab0a7f0f11eed925aa3c99b31` -> `d791dccfae54143c93e6aa7789db5ecca9c8422860dd002898ade3e8424b37a0` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoUserClient.h`: `b2616fd7766ee3ea2a342038d59e0f0043ded1b1cbb6ed173b8159f97a7e94ff` -> `b79a37aed76094cfeb044379a264ca6f0ffa352f7a77d4dec4cc889a494a90ec` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoVm.cpp`: `ab856a2060867b7240253f50268ccbae488d6de2a1a97c7a06993b79c083b647` -> `53a93297282c07dd16853e721bdad3942cb22cfe700e00323a4294aeaba0b458` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoVm.h`: `ead18060b91dc840d8abd2744e03f17c3f6b6f7c49082f3b2681ec15e9ba8e09` -> `8d8ddd7c94c7f748a8e61e452007dda2affe567dae99aeb32bab00c424a3c03b` (Class A, `committed`)
- `drivers/PianoA830/adreno830/tests/run-host-tests.py`: `b7aba3ba8674b9d246b1316fac4acb4ff6befd41736ea53372c8540061cd3a42` -> `12eb14e140a1e3669e61f4bf00ad46e6f61fd2d3ebdd1be53a15af4f48a29153` (Class A, `committed`)
- `drivers/PianoA830/adreno830/tests/test_pagedvm.cpp`: `86d6b0214172fd22cd952dce1e9e832c5949d25bf56391ad8dbd734f7ed91c75` -> `544dadee501570cb22b02c3ab3f6513a1c08f15a4d32f9bdaea2dcd53de5d40f` (Class A, `committed`)
- `drivers/PianoA830/adreno830/tests/test_userclient.cpp`: `e11d9b848beb9e78975318c6ff4049492bedb6ad39957e123c248aca7e6f325c` -> `70d6b9999d7a27daf59ce2cd7b6ae9760a0780e73234d676c32b8e0614ecf041` (Class A, `committed`)
- `drivers/PianoA830/board/PianoA830.cpp`: `611290d34fc8c098b78de14de5e3584115a6a9fb9529ff233e6d0d5b6aa95f58` -> `1350c10da214eeef41e9991829beae181b44b7eab46ec99f04b544ca57904b97` (Class A, `committed`)
- `k27/patches/k273/0018-vm-4k-free-page-and-compressor-reserve-parity.patch`: `None` -> `d4b075f14e8e806b1fbe74a9390ea58438d756989d2ab3bd9374466b154bbcc3` (Class A, `committed`)
- `k27/patches/k273/0019-vm-share-authenticated-cache-mappings-fixed-pac.patch`: `None` -> `c95fb4fd3f0b8778befad1df490860502e2a7521388d563d6ca953405c364c95` (Class A, `committed`)
- `k27/patches/k273/0020-vm-desktop-sizing-and-kva-bounded-compressor.patch`: `None` -> `8a60e7039880c601d902af8a37d20655e9e748a505e84683195f184764ac962c` (Class A, `committed`)
- `k27/patches/k273/README.md`: `fae34e502913f3f75fd7b3a532fb66af332f297cfb7ea6a12f9a7521bf2ce79c` -> `f1c41dad3fd86fc3c00d118417d61919c7a29253d7633f82ff60e8afcfd04828` (Class A, `committed`)
- `tooling/k27/vm-kva-policy/vm_compressor_kva_policy.h`: `None` -> `e00870bc650a2fb90278b66399cebba6b6ec39969a36d0b72c34b38bbb668a4c` (Class A, `committed`)
- `tools/tests/test_vm_kva_policy.py`: `None` -> `e33d4620ba8030399cc49ab58246a51b8374aa38701c8c8310d7a440a0d8edf8` (Class A, `committed`)

### 2026-12-23 Adopted 22 GiB + Region0 Outside DRAM, SMMU L2 Block BBM Promotion & Camera Lazy Raw Buffer Sync
- `drivers/PianoA830/adreno830/NativeAdrenoMemory.cpp`: `55ede4e995533934792b637c25202f2b2150624e7242af78345a456be9a3f2f2` -> `2ecfd888c044a28351314a11ad7ed34a574f3967753d71961d8174908fd1f74a` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoPagedLine.h`: `42aeb5424750e3284b4ec774c23a1c4af7cc4a9c50b9617c74b60d398fd76869` -> `2b3cbbba4369250bded8dfc4ee5a3acc51dd3fad75cd05ae3fd097b87cc5eb61` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoVm.cpp`: `53a93297282c07dd16853e721bdad3942cb22cfe700e00323a4294aeaba0b458` -> `53a93297282c07dd16853e721bdad3942cb22cfe700e00323a4294aeaba0b458` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoVm.h`: `8d8ddd7c94c7f748a8e61e452007dda2affe567dae99aeb32bab00c424a3c03b` -> `8d8ddd7c94c7f748a8e61e452007dda2affe567dae99aeb32bab00c424a3c03b` (Class A, `committed`)
- `drivers/PianoA830/adreno830/tests/test_vm_paged2m.cpp`: `5d2a75e1a54d026ae7a2e7cd8d0ce2fa2eb2e52066bfbc7084430dc552bd34cf` -> `0c00c7e3fdab3167962ef5928f67f98176f3a06ef909710cea90920eff9778d9` (Class A, `committed`)
- `drivers/PianoA830/board/PianoA830.cpp`: `1350c10da214eeef41e9991829beae181b44b7eab46ec99f04b544ca57904b97` -> `1350c10da214eeef41e9991829beae181b44b7eab46ec99f04b544ca57904b97` (Class A, `committed`)
- `drivers/PianoA830/kits/ArmSmmu4K/ArmSmmu4KPaged.c`: `b23ef3f669583d851c77fe3ca2cbb3d7fe48b66e28508495b233f20cdbf2484f` -> `53092e697657a1ac46a1ecf6773a03d6626377d90c1c259c65d35bc3dd9f5903` (Class A, `committed`)
- `drivers/PianoA830/kits/ArmSmmu4K/ArmSmmu4KPaged.h`: `465cbb77b85694b9a21c9379a25a09d9003f7e843c5767e8cb5b80a78c66197e` -> `a94f9903a8f82cd6dea5ff479365d3792a612304896aa7c77381ced8d6b3340f` (Class A, `committed`)
- `drivers/PianoCamera/PianoCamera.cpp`: `ca62978512bd7c9ec8c7383ab3e16a529c84866c4b6e7b32cbdc3f5c2cea756f` -> `a4606bde7c2a0d37200d535e826b35bcef63bfeb6b49209cca354dbb1b2dc988` (Class A, `committed`)
- `firmware/patches/darwinboot/0005-DarwinBoot-22g-excluded-and-region0-outside-adoption.patch`: `None` -> `31e3026c4f8e48cf6a5e2a3049f9a0dd0e96c77911801bfb412c07aed2ce771f` (Class A, `committed`)
- `k27/patches/k273/0021-vm-adopt-outside-dram-and-excluded-region1-holes.patch`: `None` -> `bfffae805c8ec4ee7c3a3301248c137d54cf5320537d29ae33698ba7f6ef4e92` (Class A, `committed`)
- `k27/patches/k273/README.md`: `f1c41dad3fd86fc3c00d118417d61919c7a29253d7633f82ff60e8afcfd04828` -> `c761e8ba599f61d105c8790214ae91b73a3beed2e1ed6b547e1902b2d79e79a3` (Class A, `committed`)
- `tooling/adt/adt_extra_ram.py`: `0ffbd797dc59790824d7014d9b59c61a95c08bc36d5ceff61f5f7cc9f0616a02` -> `622b70f758ca49efa21b0e2217996cbc3e7b7db20125c178e901d3cdfdd3234c` (Class A, `committed`)
- `tooling/adt/check-ram-window.py`: `a5c20753231baf5964766476d1d4525424dc88b68ecf5a3cbb984c8ea5c77bc6` -> `a5c20753231baf5964766476d1d4525424dc88b68ecf5a3cbb984c8ea5c77bc6` (Class A, `committed`)
- `tooling/adt/make-piano-adt.py`: `255ad7deb53f6db08fcb7ea471fa8afc4069b5baf7899f93ccf3fb8cd9700b11` -> `2fcb56f08071977620bf59e3551f346a791b39eda8d556f7d096f67d1e139f8e` (Class A, `committed`)
- `tools/check-kc-gates.py`: `04f6970c0f14745acaa4a1e02b76f0e6652a02b5713aec2bec81e7ca4ece703d` -> `3108011a7eb645d502b7e559aa118591f602c7c370213a6542a2332427efdf4b` (Class A, `committed`)
- `tools/tests/test_gpu_camera_memory_invariants.py`: `None` -> `65f52c8e287d415bfb3dbe0d210a1151fd8352815123cc45a4cca38a6cb7df45` (Class A, `committed`)
- `tools/tests/test_memory_adoption_geometry.py`: `None` -> `589b3ab0a1b236f547050aa4672bbfff11f2fb2a2d3e8d811e72f20e69b72908` (Class A, `committed`)

### 2026-12-23 K273 VM Patch Guard & 8 GiB Zone VA Sync
- `k27/patches/k273/0019-vm-share-authenticated-cache-mappings-fixed-pac.patch`: `c95fb4fd3f0b8778befad1df490960502e2a7521388d563d6ca953405c364c95` -> `cf8af12a6b250a51fa52f3717a6e3d8f8a6471551f9525c02d631e9a76ce394b` (Class A, `committed`)
- `k27/patches/k273/0020-vm-desktop-sizing-and-kva-bounded-compressor.patch`: `8a60e7039880c601d902af8a37d20655e9e748a505e84683195f184764ac962c` -> `d5d540e0b90171846933f535efdeb29d06482d3c366ec2d5294c905be5588855` (Class A, `committed`)
- `k27/patches/k273/README.md`: `f1c41dad3fd86fc3c00d118417d61919c7a29253d7633f82ff60e8afcfd04828` -> `8cccc5068b849ce5dc58bb3776b6a47297106e994391aba8543cfd16d8b99ce4` (Class A, `committed`)
- `tools/tests/test_vm_kva_policy.py`: `e33d4620ba8030399cc49ab58246a51b8374aa38701c8c8310d7a440a0d8edf8` -> `af901b32766ad917a570517e614f1311f8bfb29f746a9c4e18d6c04cb5d61299` (Class A, `committed`)

### 2026-12-23 Pure-Linux Zero-Mac Install Chain & Legacy macOS Script Cleanup (BUILD-003)
- `configs/k27-identity/piano.toml`: `7c6d6cb4ab167ceb6d0712145e792369a4b25f45dd73df640ecb0d493c01eff5` -> `e509567b175fb197ee39d6c531bcf31f1791b2edfeb3d4dbb0bda00e7f7c5f46` (Class A, `committed`)
- `configs/k273-adt.toml`: `71dac7a76608fa31c84753f325a7e42ae33fd56067f6f509c635c73ecfb17841` -> `ba52631d8cc4551cfbdbbcc477516056e7a76de8e98c113231cdf2de4939aea8` (Class A, `committed`)
- `docs/BUILD-GUIDE.md`: `a9e9e7a58f274f06ade843e6d0380003e2dd4e5bbc62edac22fe12ccb64c2c3d` -> `0d1db20fc73fd7834bf7245e559911e99c1699d6b8b008889f81b5565b73e068` (Class A, `committed`)
- `docs/kb/current-state.md`: `adabd3c07d5450970ae61593837798903064f8eeea72e9f6c3e1c6472665b79f` -> `6e1947a1dc5c10cdd69e863d08d43183512c06587e64812e5c0aea249ea92f02` (Class A, `committed`)
- `docs/kb/issues.json`: `a341ec3fda6d1f8492ae95c4214fd570a9df20693bd2f3f71c60211310bf2b72` -> `628b9b1fe68785bafdce4dafdc120fa89ef86d81155475abc7ab496d31bb7976` (Class A, `committed`)
- `docs/kb/runbooks/linux-clean-room-build.md`: `df1e1a02d25944cce37b95f3ffd94d1e492d28f8c2387dff134feaca04018a49` -> `1b053571996de21f765fa884d4cad1aa07acc5222bb1a7056206724a2dfa4e86` (Class A, `committed`)
- `docs/kb/v0.7.1-20261223/issues/build/BUILD-003-pure-linux-zero-mac-install-chain-and-legacy-cleanup.md`: `None` -> `b7d2e81dd52555023209d5887caaad5bc6204f423d8212ddac81249a6b9f3b37` (Class A, `committed`)
- `docs/zh-CN/build-and-install.md`: `e86f45944715756747ceef99ae027fa45de1f096d6a3ddc8abcdae55f636b14a` -> `4ff8b12b61c4bb5b893f4bb5542f283d9aa4d03177c9d0ff502c8ee0d43069b6` (Class A, `committed`)
- `docs/zh-CN/install.md`: `ba1379fdde27fe932fec3758a10567e1c9d8e4ea37772eda417bccfea4635e07` -> `ffd9ecbb890e61d172ce63c489498d8e96eefa867e8b8d9107fccdd613db7e0d` (Class A, `committed`)
- `tooling/bootimg/build-ram-images.py`: `577a7ac05f05bf178f7c728c201975564edcf56f5d50ee3e30859edba8fbc031` -> `d9f8d429d65c15f90de2c556191b56ee57301ede6f2a1afa858d4c96c08429d1` (Class A, `committed`)
- `tooling/ci/build-kexts.sh`: `76c1fce720666d02595ce9595d6de2c9e50648942b7f07df2e718637422181ab` -> `05cd38e695966fa00cdfb75b4951b2659abd5a393a92c894436d67d11a7d91ec` (Class A, `committed`)
- `tooling/k27/build-native-image.sh`: `b2ede3ca09edd85c072c847719d3e123cb3e310eacd74283018d97fa98253c7f` -> `a54c4c87dbb3e89449ab00dc96ee752013f6b0a792a1e896a1222a489f8d1057` (Class A, `committed`)
- `tooling/k27/build-piano-rotated.sh`: `4f2375963c3901e862875b8694d9fd338007031901af7892819bda7da458760b` -> `442e322d7745f83633e6a446c1112d71231aa905d48dd1c47f603e565ae3b505` (Class A, `committed`)
- `tooling/k27/build-soft-metal-plugin.sh`: `b046af491584382fd7f371cb18c2b06a7436b3aa139f4b2b5bae4310712f716c` -> `a36f36535fccaa927706e0868466cd7ad2f77e094ca40678a5ef1c35bc7673ae` (Class A, `committed`)
- `tooling/k27/cpu-reports.sh`: `4fb815c0daf3f61f958b4bd23a9d2b6f9088528d80ab458e91d02f2217cf3e9d` -> `535a4c144d8bf9459f3594c2b8cebd52ab0773f4082b36401da8777188ecfb7c` (Class A, `committed`)
- `tooling/k27/desk-dev-NetworkInterfaces.plist`: `e5c22d68218ca3151e42d6e3b2707ff7d6483340a4e31cbe10ddfb3f5745354c` -> `be65dbcbfa17e106a5470efa229739b38f9b872622435653cd1fba8512c84d85` (Class A, `committed`)
- `tooling/k27/desk-dev.sh`: `bd3a8f7382666bd93b4ffb75b0674a48fe3485dd60c4dfd092ad8805c8b6471e` -> `3a26b55849715fa840af71cc279c13c7ae2a8c6afee36a6f466141761e177ebc` (Class A, `committed`)
- `tooling/k27/desk-reports.sh`: `8b6d55753d1f80aaa55ba76d81be84f31406fec531eef410b412e79caec449d7` -> `1e49f90a826a2f1771ecb23259191766b6d60f9015034c5515244e76a7e1b2b2` (Class A, `committed`)
- `tooling/k27/still-wallpaper.sh`: `2ca5f1cb2aab6481ff852b8d6f3d050aa36b4af5bf9a27ca792a09abaa1fb91d` -> `6f5cd36dc28d9a14aa1c8ba52aeec5bbe9b9b7455f2362b022dc592c0bdd7891` (Class A, `committed`)
- `tooling/k27/test-bootargs-adt-boundaries.py`: `f95672c44974a82164f5776ca6659eef7620023d785bd539fe0990888c66c976` -> `303f2e470a3f7f93a60b1ea465e3d6a4874a079502a96e7c594f003edc7be6ba` (Class A, `committed`)
- `tooling/k27/trust_helpers.py`: `None` -> `dfaa1b16e945e2ca333afb4a8c3f855bc7fc9eafc3c63615b821a85377639bcb` (Class A, `committed`)
- `tooling/k273/apfs-file-flags.py`: `a2e9d92e165b021e399236cc2d217741d1b1ac3b40017f74ff827080dcd2177a` -> `e6ea8c93ba96a9c76fbd651c6f874ed1521d2e0833fb945719e05116a62a6b8f` (Class A, `committed`)
- `tooling/k273/build-k273-image.sh`: `4fdf905e4a063ff821e57e1c1b24d44e918fc03ab6a7dd75ff21fd870c1baddf` -> `5c349bad67a736adabff8c588a9963afbcd54b5b84ccc4cdf9e8b5f7d6883e34` (Class A, `committed`)
- `tooling/k273/decompress-kernelcache.py`: `98dc618240b503fe58d150bccfb1ffbf1631be91596b79c1b540aacb82ef3117` -> `35a35b2cac14d391545d19c7eaaf8dc9e928efe3ab73c86acdc42e0cd42867bf` (Class A, `committed`)
- `tooling/k273/decrypt-aea.py`: `dc5521713c3cd8f072fab4a328c03c88bbc618a532e360ac26021e926ca92edd` -> `ee33a4b78605db95e0dd3c7de357375619a27391cc9d56cb9a8e37e1dcd65575` (Class A, `committed`)
- `tooling/k273/make-root-image.sh`: `dd601b844d5a0a3d3f31b4a2b727615596d61a4c51be91fde8c97e4c739ffbda` -> `9bde554f6e12422974bc1f3bdaee4c975435237b2cdf511e6e7b9bf4c51b02a8` (Class A, `committed`)
- `tooling/k273/make-systemos-linux.sh`: `None` -> `0b3e54e7733a5135a33dabcb6b4bdd9bf1bacf64a2233ad88c25e57c8ac5d125` (Class A, `committed`)
- `tooling/k273/make-trust.py`: `4b2b1c3d01b65d8587a0291129593277a0bb7d7e845a652ac9723c73c9bbfd32` -> `9d68124d1b382da02f9dcfaf1168b46ecb3d489122bd6db67a9176dbf31de332` (Class A, `committed`)
- `tooling/linux/bootstrap-k27-linux.sh`: `0dd8a82e1b6a0808a037a24ed1642fdf9666445ac5ff7994a7a0b7925d9b6dc4` -> `029706cc8b16fd7b3d2cf5b223ced84151047091a656b7e2307e77c2444802a1` (Class A, `committed`)
- `tooling/linux/build-all-linux.sh`: `None` -> `5e8db4bc4fc18df87a15a004073d8fa1153280d5353b7064d00a84481b80b2e1` (Class A, `committed`)
- `tooling/linux/extract-macos-sdk.py`: `None` -> `4545aebbd1178a62f41ae4e4cd3d1aba2d75508382f8ca537ba38c7720da916e` (Class A, `committed`)
- `tooling/linux/gpt-layout.py`: `None` -> `937409077651aeace7f9bda8b8950f5f3baa29ae61e9bc8d893931b5d5cb299a` (Class A, `committed`)
- `tooling/linux/install-host-deps.sh`: `None` -> `31a906ab5cffb2ea75e7cc516b01a69ab7e43c452766e6b25f3aa1e427b5462a` (Class A, `committed`)
- `tooling/metal/build-turnip-a830.sh`: `2073c0ece0f8e2fdaf2ad26871a65e8873fbf2660e997e1ef60c0f8a26459333` -> `a390ff6b1cda65887b162020024f9445550644a6a7925ff0f9475387bed4b2ee` (Class A, `committed`)
- `tooling/native/desk-ssh.sh`: `53c90e0f6c767e9bb9b3c730b72fbeed61576b96374574ef83d23489c0fafa17` -> `a85312ea8ac7c8cbd924ebba3af1fa3b66557536b932b4ba9f6004821031c18f` (Class A, `committed`)
- `tooling/persist/build-esp.py`: `aa715424b410874e92cb2f6c3b492eaf964e820d1d344812d3d3c8d287be662c` -> `aa715424b410874e92cb2f6c3b492eaf964e820d1d344812d3d3c8d287be662c` (Class A, `committed`)
- `tooling/persist/maint-session.py`: `15312d135f8bf29c557fa9db897a8a539795915c17f64ab16963d7e5f907462c` -> `6ceeb90b2b97d248b733565add7abddb72161e2d2413a415439b6bef3e78fb59` (Class A, `committed`)
- `tooling/persist/test-data-store.py`: `4b8c122d3de81a1c61fc6d3f888313499f3ba14e0a9cb7a3b2f56a8fd274bfce` -> `57076eaab414c17ed15da8e382cc19155f3c432acc34f9ac1b813de230832ef3` (Class A, `committed`)
- `tooling/repro/fetch-ipsw.py`: `cf5bfe65286a34de8461408d6b997b8118cb30b224d8b376863952648e207470` -> `bf722f9ac2ba30bfcf1a587bf62ac1a2fb25a7b6b1dd925649e634a11dde4ac4` (Class A, `committed`)
- `tooling/repro/pins.json`: `b6a16d2b367992e821d3c717c5327f98ece20d358c5cc04e50e56a0f26897f36` -> `66d0987f78ed3942191532945f3c88d49a32e4c7b866227ae33f99f1e1668414` (Class A, `committed`)
- `tooling/repro/test-repro.py`: `da14a79e5a952c62d4da59b208e7b524b11ba45c1c0ee0e3f2f9c9aceeca29ed` -> `35353d37b89463cbc2f7cad18acf8b9c5503b71d548788df7a9e80103c57055d` (Class A, `committed`)
- `tooling/repro/verify-root.py`: `e4d360108bbb06b0b3153ff30544862b00e33b0d2e207b337b6c68c8ef74e49d` -> `c4d333d1c697debffd2ea5379f7ce17dfaf63531d22875b40156736084d5002d` (Class A, `committed`)
- `tooling/repro/volume-manifest.py`: `24f464fc65ad085c4044038a34446083dfb9fcd4af54cb48353a505f6c7f202a` -> `03d8e0462d876d759d00f2896160785acb897cc506fa6ce9fc9a35ed5991951b` (Class A, `committed`)
- `tooling/userland/make-k273-data-seed-linux.sh`: `506e02529492dd13296dcf08fed2503f0f2afdd7615246f87e11aaf8f8f33893` -> `89ca0556e11ebc7fe8e8998b63703b8266ac78c390d21c82d51a059a47a886c2` (Class A, `committed`)
- `tooling/userland/stage.py`: `0a53a081aa124d7634960b84e9aab2653fd40fc968f240ac9ba5a6d7f884242d` -> `0a53a081aa124d7634960b84e9aab2653fd40fc968f240ac9ba5a6d7f884242d` (Class A, `committed`)
- `tooling/userland/test-stage.py`: `71cfea32f214c747c3be2686fc60a4c42399b3130c76884831811255097be080` -> `bee88d005a12d41a03bb702fec7d6533eb618608aea67de9022ef04ae33a8e0f` (Class A, `committed`)
- `tools/check-oss-buildability.py`: `51c7b3df05c985be9fe387a275bbbebbf332fdb1d07feb7db12aa138defd0b33` -> `1c1f633220cebe27d8fdde60d4d01ea848ed410639231a2f31ec489c6be1c9fb` (Class A, `committed`)
- `tools/doctor.sh`: `cf1d95c8ad75cae42db1f71ed940ebf25d1ad6eb37d75207c77c762357ea1a19` -> `488c2e0350f056513d53000d27285b5b731c5a3bbcc9a25474bf9bf13802f202` (Class A, `committed`)
- `tools/tests/test_linux_bootstrap_and_ci.py`: `cac7c4c301d34bb5992a39084eed74e80f4c4be5747ea3f94db81c54cfd8cd4c` -> `e6a9c87a45d638ed6562eb2d8d06e202748f3abf02b7ba2a295db3c35d7ddd1c` (Class A, `committed`)
- `tools/tests/test_linux_zero_mac_install.py`: `None` -> `ff6854842b82901be1be139b828195f975c12080ff78ffb71fe53bde0790a835` (Class A, `committed`)
- `tooling/ci/k27-kernel.sh`: `94dee3ec9a90123e909d6a704ad809becc3d2540566e5df3443dc7806e3d7084` -> `DELETED` (legacy macOS-only host script removed)
- `tooling/k27/build-desktop-images.sh`: `8ca7e68e906418184ef1078d2627e3681c3b007050c059908b91dced3298d3ab` -> `DELETED` (legacy macOS-only host script removed)
- `tooling/k27/build-gfx-test-images.sh`: `9f50b35b6e8d56af0d22d998040729a6ab176cbf420ff495f7d6a01bdd0ecedf` -> `DELETED` (legacy macOS-only host script removed)
- `tooling/k27/build-p9-test-images.sh`: `9966ce84c33bec49c093af5dc012b6fa1ea2f71b889999cfc10e25d597d89895` -> `DELETED` (legacy macOS-only host script removed)
- `tooling/k27/compact-seed.py`: `aa7df1b59692da0ad0d8de762216df9718a04c94a2178856ebed621179205f3c` -> `DELETED` (legacy macOS-only host script removed)
- `tooling/k27/stage-boot-run.py`: `913c5d3fc85028812374fc4a884f1223c7937174fbf927829e870391d38ee853` -> `DELETED` (legacy macOS-only host script removed)
- `tooling/k27/stage-soft-metal.py`: `66e79a3ec6c1131ef252892b61488d022bc593085ae627ff52dbedfa430c7cb6` -> `DELETED` (legacy macOS-only host script removed)
- `tooling/k27/test-warm-seed.py`: `1f463593586cf9dec49bf4342551a3873d80729babd16c89f0833d6d2480b8af` -> `DELETED` (legacy macOS-only host script removed)
- `tooling/k27/warm-seed.py`: `394561967af81d46fc901e507b1969ce4904deb8036cc0e291a6bef1bd4bd03a` -> `DELETED` (legacy macOS-only host script removed)
- `tooling/k273/disk-of.py`: `7308e9e668197f659b26efe37ebbc618f34fd035c0680d2fcbeb93e8da72319f` -> `DELETED` (legacy macOS-only host script removed)
- `tooling/k273/make-systemos-variant.sh`: `d6c03c08319b3552faa2e1a788e57a054672e8bb32f736ddc32a11f3efb0e22d` -> `DELETED` (legacy macOS-only host script removed)
- `tooling/k273/make-systemos.sh`: `fc38b5f3a5b718728335a9146fda2d8e75398e2ef1cc1d1bafb0a6993eb782d1` -> `DELETED` (legacy macOS-only host script removed)
- `tooling/pool/fidelity-proof.sh`: `c353204c4ffcaa1567e21d658f5f9a458b63adaffac0c642a12058937cabaef5` -> `DELETED` (legacy macOS-only host script removed)
- `tooling/pool/rehearse-capture-archive.sh`: `8b0c0881cf5146c346fac2dc3d7dc3b04c46cc154390d5896a4168d905b767aa` -> `DELETED` (legacy macOS-only host script removed)
- `tooling/repro/check-host.sh`: `426ab60f15d21ee76bcef422d39b44ca96959d577b370258a3d54dd46d777409` -> `DELETED` (legacy macOS-only host script removed)
- `tooling/repro/fetch-and-build.sh`: `e3ac43a00c9ff279bbe5fb39d6653dae9009e6f8f56b612f4e618bfbeb6ca4bb` -> `DELETED` (legacy macOS-only host script removed)
### 2026-12-23 Linux Zero-Apple-ID MacOSX.sdk CDN Fetch Sync
- `tooling/linux/extract-macos-sdk.py`: `4545aebbd1178a62f41ae4e4cd3d1aba2d75508382f8ca537ba38c7720da916e` -> `e9a17de8f8f9b74ab3bdab636a8c35d141f369f97d4168288378c3d55916b477` (Class A, `committed`)
- `tooling/linux/build-all-linux.sh`: `5e8db4bc4fc18df87a15a004073d8fa1153280d5353b7064d00a84481b80b2e1` -> `67e5df27c74cebe6deace84658535ad95410d714414a441e14a65fd9f10dcda6` (Class A, `committed`)
- `docs/zh-CN/build-and-install.md`: `4ff8b12b61c4bb5b893f4bb5542f283d9aa4d03177c9d0ff502c8ee0d43069b6` -> `273cfa6e6c2efa83af9d5d725be90d45b880da4cbb9544a98e22317fced00323` (Class A, `committed`)
- `docs/BUILD-GUIDE.md`: `0d1db20fc73fd7834bf7245e559911e99c1699d6b8b008889f81b5565b73e068` -> `018ebd6f3feef14683e2d852f875677cbf9691116f8296a5c5acad9831709178` (Class A, `committed`)
- `docs/kb/runbooks/linux-clean-room-build.md`: `1b053571996de21f765fa884d4cad1aa07acc5222bb1a7056206724a2dfa4e86` -> `6d843517e49c0f1a803160d53e878caf72c7bc12fa6cb0fa2dbf5e5a2fcb6aa7` (Class A, `committed`)
- `tools/tests/test_linux_zero_mac_install.py`: `ff6854842b82901be1be139b828195f975c12080ff78ffb71fe53bde0790a835` -> `886cdb771c83ba754066f1ea6e8b70b341feba51ed052e8ea804edcef08decab` (Class A, `committed`)
### 2026-12-24 Clean-Clone Ubuntu 26.04 Blocker Fixes Sync
- `tooling/linux/install-host-deps.sh`: `31a906ab5cffb2ea75e7cc516b01a69ab7e43c452766e6b25f3aa1e427b5462a` -> `42b175ceb9c78f5d041c599886e601137cb1ba3b4dd606604a02833ede857d0e` (Class A, `committed`)
- `tooling/repro/volume-manifest.py`: `03d8e0462d876d759d00f2896160785acb897cc506fa6ce9fc9a35ed5991951b` -> `2ec9394adb03bbd7414a5ebd7e427fae8243ceaaa54e9b03763e1e1485818fd6` (Class A, `committed`)
- `tooling/userland/make-k273-data-seed-linux.sh`: `89ca0556e11ebc7fe8e8998b63703b8266ac78c390d21c82d51a059a47a886c2` -> `efe2f71e9a14e082ea57b2e856a1c613614d20ed29e98d2bb52b24a8e93dff56` (Class A, `committed`)
- `k27/patches/k27/0078-k27-macos-gpu-bundles-sandbox-map.patch`: `2eebe3466651a50c9e553a5bec2af366371d937c2ea843d196c52aa40bd2ad90` -> `ed61214c492d89a30befed9fe0eb07c631de5a748b8672efa7cb3294b0bd5523` (Class A, `committed`)
- `tooling/k273/prepare-k27-tree.sh`: `77fa7e4c640382d3baf3cc3bd65c5acdae6cf465ffcb4898bb979c7255506e02` -> `be2dfb45b902cb509bb5b381d031945b02a2982234755b055eaf89eb03058968` (Class A, `committed`)
- `tooling/k27/stage-piano-gpu-firmware.py`: `eb4ecc11601811d168891a3024089967ce0fd93d1fefb7863e3485b02d66f78f` -> `a3ee1a90dd559ef0d106bfba8d50b85afd62d18bf061806742dc4c584192f024` (Class A, `committed`)
- `docs/zh-CN/build-and-install.md`: `273cfa6e6c2efa83af9d5d725be90d45b880da4cbb9544a98e22317fced00323` -> `8baffa5a590a7cae35af42929710facd5729ee057a365d91f0e7734cd3b93ff5` (Class A, `committed`)
- `tools/tests/test_linux_zero_mac_install.py`: `886cdb771c83ba754066f1ea6e8b70b341feba51ed052e8ea804edcef08decab` -> `6adb58accfd5250068c42d257370ed2dac2fc2491decda863193aecc478d80a6` (Class A, `committed`)
- `firmware/patches/darwinboot/0004-DarwinBoot-window-up-to-21-GiB.patch`: `6b5cd2423306983baa0212734b240af16a8c8faea552cdac9caeb88194dc3b68` -> `8d030cbcc3b2468588e3aed079442b3b4c44e8ad15b153142f9dfa624002288f` (Class A, `committed`)
### 2026-12-24 Clean-Clone Blocker Closure Sync
- `configs/unixnu.lock`: `14092589576238da471a684da59f16f02bfa78beaed9a173533f956578d07eec` -> `904849b6a9fe1306e4605502ff5f339531029538c15130f8f483435fabc8657d` (Class A, `committed`)
- `configs/userland.toml`: `e642f23710b1b47173b337dbbb1689101f7ab8dacd2a47d20587c88fcf8d9300` -> `efbd16db3899020afc3af57594d3724ff13061892120901aa4e37b59c6a98679` (Class A, `committed`)
- `docs/zh-CN/build-and-install.md`: `8baffa5a590a7cae35af42929710facd5729ee057a365d91f0e7734cd3b93ff5` -> `3e7cb583d73437bce5a5939a88cc0da3db2ef45f5f11d8f9b9c4c57049d43335` (Class A, `committed`)
- `drivers/PianoA830/adreno830/tests/run-host-tests.py`: `12eb14e140a1e3669e61f4bf00ad46e6f61fd2d3ebdd1be53a15af4f48a29153` -> `12eb14e140a1e3669e61f4bf00ad46e6f61fd2d3ebdd1be53a15af4f48a29153` (Class A, `committed`)
- `drivers/PianoA830/board/tests/test_gpu_qualification_top.cpp`: `ae8c3bac650e3e681e94429a7989669736dd79e21c6e89d434fa01d426fd4381` -> `d0c8bf0485c46fe3ea0384d25062721b6b8951d3e0e5c083fcc4359bd872eb96` (Class A, `committed`)
- `k27/patches/k273/README.md`: `8cccc5068b849ce5dc58bb3776b6a47297106e994391aba8543cfd16d8b99ce4` -> `76f590f05da39bffd97de8113940b200f77c5ed8f98493a09bec5664f80e3716` (Class A, `committed`)
- `metal-v2/build-bundle-f1-a830-debian.sh`: `48d6eed930765fd4a6b75db752509956cd4c31c789e7b64344106b94d6944363` -> `8226956c95c43b294595b0963978c5168c6470235263195ba19b7ce83f2ef2a6` (Class A, `committed`)
- `tooling/adt/make-piano-adt.py`: `255ad7deb53f6db08fcb7ea471fa8afc4069b5baf7899f93ccf3fb8cd9700b11` -> `ecfd952b8ee9345a6936a0dc5a7b83b8f6f69445b65420458d8aaf0af34ede47` (Class A, `committed`)
- `tooling/k27/build-native-gop-display.sh`: `4c0b64322cd8ed6dcfa63257d81ccc48cacf7db0f121df13ded02b6f048071b8` -> `75835f557b4340b3d5e530800b6bc2eb19f55bb86ca73f2e37fbbf137bac394a` (Class A, `committed`)
- `tooling/k27/build-native-kext.py`: `39b66c3e224e404ba68324088ba17bb8a61791933d04e93492f96bb0c1b3be16` -> `e07426859fb8fb4ca459b9487ef0a1bf5d01eadb8214b8de0d72c65cf2c8a86d` (Class A, `committed`)
- `tooling/k27/build-native-piano-dwc3.sh`: `38c91bcb289231f90cd62051444112e3aa909f4586155bf7393898005bf6a26d` -> `bd8aff40a8ccf16513ca99276c31a358cf2eb00eddc5c9bedcde71d250dc958f` (Class A, `committed`)
- `tooling/k27/build-native-piano-usbhost.sh`: `6b5655555cd7398922fc60f84db1505c031bb0bd6769a8adc35eb3484bc28505` -> `d483489c34a78b078297fb8847f819b58a5c87964998ac7be5e09b7e34685dce` (Class A, `committed`)
- `tooling/k27/build-piano-rotated.sh`: `442e322d7745f83633e6a446c1112d71231aa905d48dd1c47f603e565ae3b505` -> `c97a819f131d05cb037d98033de34684ad324a1876390f90e26659bf86eeef62` (Class A, `committed`)
- `tooling/kc/build-kc-k27.sh`: `e3b80931da8c15ae2212e30882a95e76e053d47d93f2239c1f29f099b56a916a` -> `8eb5ca712eea1551a6ee1ff0ab7b58245ff9b6c11489f61863c3be6816dc56dc` (Class A, `committed`)
- `tooling/linux/bootstrap-k27-linux.sh`: `029706cc8b16fd7b3d2cf5b223ced84151047091a656b7e2307e77c2444802a1` -> `a489e2cedf96d91714da4b3b7b13d33edd502b742abfc77b0aa263d19369ba12` (Class A, `committed`)
- `tooling/linux/install-host-deps.sh`: `42b175ceb9c78f5d041c599886e601137cb1ba3b4dd606604a02833ede857d0e` -> `03b5a3c6a51ff56dc45346787aa159a8a9f7021d37d50153b8df0c58a58012fd` (Class A, `committed`)
- `tooling/repro/fetch-ipsw.py`: `bf722f9ac2ba30bfcf1a587bf62ac1a2fb25a7b6b1dd925649e634a11dde4ac4` -> `436c86816e6280ab3af1e9d77613c1856a54c7d52fb5f8749d97a81786dc9b6c` (Class A, `committed`)
- `tools/check-kc-gates.py`: `b346e13cc7a3440b796f742706bb278239652bca0007a5d760a6bcf93f67a485` -> `b346e13cc7a3440b796f742706bb278239652bca0007a5d760a6bcf93f67a485` (Class A, `committed`)
- `tools/tests/test_adt_boot_gate.py`: `e49abed7037cdff5495a7fa02ecfdb35e9179423fa49fddef747a16cec727ef8` -> `99944680ffaed940006242975c5553c4e2dbda9a861dabbf58223a7ef3b3faa8` (Class A, `committed`)
- `tools/tests/test_kc_gates.py`: `69027ba11850284ffde98e14203628c8aadf93dac440820a1e1787e4a39e32c1` -> `69027ba11850284ffde98e14203628c8aadf93dac440820a1e1787e4a39e32c1` (Class A, `committed`)
- `tools/tests/test_linux_bootstrap_and_ci.py`: `e6a9c87a45d638ed6562eb2d8d06e202748f3abf02b7ba2a295db3c35d7ddd1c` -> `2301ea24c3a0ddf7f94801dfe55286b6e07fea04c79614399486cc38e412e223` (Class A, `committed`)
- `tools/tests/test_linux_clean_clone_build.py`: `e7762628b06b9df5f32db359fbd5f226657d80019a96f2000f273f9defcff241` -> `36b7446c552484f3738574745ffb8c622cfcfb5104aca11314d962ee52a2266a` (Class A, `committed`)
- `tools/tests/test_profile_and_userland.py`: `54952e3664fceac4ad7e6a9122094dbd5ca7056df0f39704bbfd0de6f0ce0579` -> `6e639b8bfd3d8999b21d3ccbc2c7b33918969ff1560dd5bc9eda8c5a9b3b8348` (Class A, `committed`)
### 2026-12-24 TrustCache Secondary-Chain And KC-Keep Re-Cut Sync
- `configs/unixnu.lock`: `904849b6a9fe1306e4605502ff5f339531029538c15130f8f483435fabc8657d` -> `8da524912699baa42eb87964687f2830d4f4bbfa89eed611bbd3afbb5916efe1` (Class A, `committed`)
- `k27/patches/k273/README.md`: `76f590f05da39bffd97de8113940b200f77c5ed8f98493a09bec5664f80e3716` -> `aaad7b518ca97d8f10191e372fb05e555cc1b8333e00aedc2457b326cf2e0dbf` (Class A, `committed`)
- `tools/tests/test_linux_bootstrap_and_ci.py`: `2301ea24c3a0ddf7f94801dfe55286b6e07fea04c79614399486cc38e412e223` -> `7b22a81b24e49a393efe0ce5f8c1668a0e327104f479af2f6ba12fc3caddfb5f` (Class A, `committed`)
- `tools/tests/test_linux_clean_clone_build.py`: `36b7446c552484f3738574745ffb8c622cfcfb5104aca11314d962ee52a2266a` -> `d61a596f3ccc7f4dfc37c9e15dffbdb0a603fa90a24bdb7d83109bae4e619285` (Class A, `committed`)
### 2026-12-23 Dynamic UEFI Region1 Adopted Window Planner & 22 GiB Tooling/SMMU Alignment Sync
- `drivers/PianoA830/kits/ArmSmmu4K/ArmSmmu4KPaged.c`: `53092e697657a1ac46a1ecf6773a03d6626377d90c1c259c65d35bc3dd9f5903` -> `74c049ca58ce5789328ff367c3e3aa6986b8a69ca80b83743c62b6f5117ee49d` (Class A, `committed`)
- `firmware/patches/darwinboot/0004-DarwinBoot-window-up-to-21-GiB.patch`: `6b5cd2423306983baa0212734b240af16a8c8faea552cdac9caeb88194dc3b68` -> `8d030cbcc3b2468588e3aed079442b3b4c44e8ad15b153142f9dfa624002288f` (Class A, `committed`)
- `firmware/patches/darwinboot/0005-DarwinBoot-22g-excluded-and-region0-outside-adoption.patch`: `31e3026c4f8e48cf6a5e2a3049f9a0dd0e96c77911801bfb412c07aed2ce771f` -> `2639a37b5485ae38816071b8ed08ad431817faaebd84254c5c3f0bc56861bc36` (Class A, `committed`)
- `firmware/patches/unixnu/0002-devicetree-owned-memory-up-to-13-GiB.patch`: `455e4571edeb6b238fd75b5febbd10474dc5d5a181a047066b938612f9205bb0` -> `455e4571edeb6b238fd75b5febbd10474dc5d5a181a047066b938612f9205bb0` (Class A, `committed`)
- `tooling/adt/boot_args.py`: `20eeb9f6dba985902d353c990ce1ddd1f32ba10175672f51b6887dae62042118` -> `e81fcdd2c5cd8c877d27254ea97e68bc32ded732c6d0b5c91ec8f63a3106cb89` (Class A, `committed`)
- `tooling/firmware/build-fd.sh`: `5a78111066ad65c760ecc31bdb4022cbce27608f25f0fe0cbb744fef99439f95` -> `5a78111066ad65c760ecc31bdb4022cbce27608f25f0fe0cbb744fef99439f95` (Class A, `committed`)
- `tools/tests/test_memory_adoption_geometry.py`: `589b3ab0a1b236f547050aa4672bbfff11f2fb2a2d3e8d811e72f20e69b72908` -> `44d119814da8bc596c8d78f338e01ee4ec2dbc743cb98d2e4856826575ce0536` (Class A, `committed`)

### 2026-12-23 Combined Integration Sync (Memory Batch 2 Dynamic Region1 + UFS 4.0 M1-M4 Boot Fix)
- `drivers/NativeUfs/NativeUfs.cpp`: synced to `c194f8f1e4364b62234b3ab0e1bf04efd0f9fbaa0eda50a369bb750f533bf04a` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoVm.cpp`: `53a93297282c07dd16853e721bdad3942cb22cfe700e00323a4294aeaba0b458` -> `53a93297282c07dd16853e721bdad3942cb22cfe700e00323a4294aeaba0b458` (Class A, `committed`)
- `tooling/bootimg/build-ram-images.py`: `5ea73759451b798d904b233c79032731c91c8ad1490b64c35894b7893610ba45` -> `577a7ac05f05bf178f7c728c201975564edcf56f5d50ee3e30859edba8fbc031` (Class A, `committed`)
- `tooling/k27/build-native-image.sh`: `73ac925186b50a40ce56d01f19b93dde2e3edb8f3072607f5b2998dbf410faab` -> `b2ede3ca09edd85c072c847719d3e123cb3e310eacd74283018d97fa98253c7f` (Class A, `committed`)
- `tooling/kc/build-kc-k27.sh`: `5cbcb8b574674c9e4a5ed33260382e59fbc373601c7a0fe122e8603ba8c14874` -> `e3b80931da8c15ae2212e30882a95e76e053d47d93f2239c1f29f099b56a916a` (Class A, `committed`)
- `tooling/k27/kext/PianoUsbHostStackA2.json`: `09100160bb1cf3a66df67bbb16415dbb1e0bb38a04490a3bb9542f9dc7231f3b` -> `8fa84fd621e84866478e418ac8185fb521b292db1d7a2152bd33304857fc9ec7` (Class A, `committed`)
- `tooling/k27/kext/PianoXhciHost.json`: `7edef622ad0e4c327c19285ade50c7a65d4f99873d977a1b7ed1a55249a16887` -> `a4e93b1aa54b6ef2149922150c73a0d38d5f43cd3e41bbe76712ae88a4e8ad0f` (Class A, `committed`)
- `drivers/PianoA830/adreno830/tests/test_userclient.cpp`: `70d6b9999d7a27daf59ce2cd7b6ae9760a0780e73234d676c32b8e0614ecf041` -> `d9e1f802e7d675bd6dd3c7a32e610242d7aa4a592981e0d78727c69689a39409` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoVm.h`: `8d8ddd7c94c7f748a8e61e452007dda2affe567dae99aeb32bab00c424a3c03b` -> `8d8ddd7c94c7f748a8e61e452007dda2affe567dae99aeb32bab00c424a3c03b` (Class A, `committed`)
- `tooling/adt/boot_args.py`: `e81fcdd2c5cd8c877d27254ea97e68bc32ded732c6d0b5c91ec8f63a3106cb89` -> `20eeb9f6dba985902d353c990ce1ddd1f32ba10175672f51b6887dae62042118` (Class A, `committed`)
- `tools/check-kc-gates.py`: `04f6970c0f14745acaa4a1e02b76f0e6652a02b5713aec2bec81e7ca4ece703d` -> `3108011a7eb645d502b7e559aa118591f602c7c370213a6542a2332427efdf4b` (Class A, `committed`)

### 2026-12-24 DarwinBoot Per-Run Post-EBS Cache Flush (Skip Excluded Holes) & MemorySizeActual Sync
- `firmware/patches/darwinboot/0005-DarwinBoot-22g-excluded-and-region0-outside-adoption.patch`: `2639a37b5485ae38816071b8ed08ad431817faaebd84254c5c3f0bc56861bc36` -> `cc0e745d1e0208ea72a0fcc65a3664d0b78b4e198cd404c2ca12fa85a0044b7f` (Class A, `committed`)
- `tools/tests/test_memory_adoption_geometry.py`: `44d119814da8bc596c8d78f338e01ee4ec2dbc743cb98d2e4856826575ce0536` -> `117e698eb7a0d7ec4cede4af1335126d7cf71617b3edbe4591e379c1d015f071` (Class A, `committed`)

### 2026-12-23 Stage-1 SMMU Alignment + Kernel SPI Mask + Deferred Engine Init Sync
- `drivers/NativeUfs/NativeUfs.cpp`: `ccafbc2c3f7826a94aeb799a5149fbd5616682f590c77b52b75835e67a3dde4f` -> `c194f8f1e4364b62234b3ab0e1bf04efd0f9fbaa0eda50a369bb750f533bf04a` (Class A, `committed`)
- `tooling/k27/kext/NativeUfs.json`: `643f5e9a3073cab7533ad33f97d1d3274a30536562861059f03de1aaa9ea755f` -> `1b4c405319b9ebab6fa134fc6b2698fcaeba1ebc71d3b91d6d3b72463aed4838` (Class A, `committed`) — the kext descriptor declares the apps-SMMU owner library

### 2026-12-24 UFS 4,000 MB/s PRDT + Write-Policy Sync
- `drivers/NativeUfs/NativeUfs.cpp`: `c194f8f1e4364b62234b3ab0e1bf04efd0f9fbaa0eda50a369bb750f533bf04a` -> `7181864ab5254c1302e1db1338494b803ac525ebb8deba932c09228d08b30cea` (Class A, `committed`)

### 2026-12-24 Mu-Silicium Entry-Arg HOB Live ABL FDT Lookup & Reusable CMA Parsing Sync
- `firmware/patches/darwinboot/0005-DarwinBoot-22g-excluded-and-region0-outside-adoption.patch`: `cc0e745d1e0208ea72a0fcc65a3664d0b78b4e198cd404c2ca12fa85a0044b7f` -> `247bc4029208908b5f608e68a010cfbee3113eb6fb4caaf58164df1eb44082a5` (Class A, `committed`)
- `tools/tests/test_memory_adoption_geometry.py`: `117e698eb7a0d7ec4cede4af1335126d7cf71617b3edbe4591e379c1d015f071` -> `fdd54742b9c974921a29549c00f9d2d5250285b87f2c5a2a42eb1b0bd166b873` (Class A, `committed`)

### 2026-12-24 Clean-Clone Kernel Build-Chain Fixes Sync
- `k27/patches/k273/README.md`: `aaad7b518ca97d8f10191e372fb05e555cc1b8333e00aedc2457b326cf2e0dbf` -> `2c7a69d048b3698de6cadf35b42f06fd117297fe957db62fbfccfeb6219c5980` (Class A, `committed`) — 0024 union tag bit row now 1ULL << 62
- `tooling/k273/prepare-k27-tree.sh`: `be2dfb45b902cb509bb5b381d031945b02a2982234755b055eaf89eb03058968` -> `4ae3e60800a962496e921ddbb46b9e4a40eecd78a7d71c31da8e1dbabc941b21` (Class A, `committed`) — three-phase patch order: k27 <=0076, k273, k27 >0076
- `tooling/k27/build-piano-rotated.sh`: `c97a819f131d05cb037d98033de34684ad324a1876390f90e26659bf86eeef62` -> `2113a1b5b35f61a008c3e9b94bf908c1c3f0a4fcf5ae40fc7b04002d8671d130` (Class A, `committed`) — signs piano-rotated with --identifier com.unixnu.piano-rotated
- `tooling/bootimg/build-ram-images.py`: `d9f8d429d65c15f90de2c556191b56ee57301ede6f2a1afa858d4c96c08429d1` -> `cdf531d0f04edc43110b761280c2eed5ceda474c7c17be7af1577ac68aeab657` (Class A, `committed`) — mkbootimg pin refreshed to the tracked script; live guard excludes replace/scratch
- `tools/tests/test_linux_zero_mac_install.py`: `6adb58accfd5250068c42d257370ed2dac2fc2491decda863193aecc478d80a6` -> `a333cd20578544dab540c6695293b8f74bc7a8d869f0e45285226f7ec0f01ebc` (Class A, `committed`) — regression guards for the pins-file override, clang default, identifier, mkbootimg pin and live guard

### 2026-12-24 Clean-Clone Userland Closure (wallpaper opt-in, GPU restricted-flag kick, Linux build chain)
- `configs/userland.toml`: `efbd16db3899020afc3af57594d3724ff13061892120901aa4e37b59c6a98679` -> `3096233b514f00d6289607258de72fa7398397821dea8b3856924065429f589d` (Class A, `committed`)
- `tooling/k27/build-native-image.sh`: `a54c4c87dbb3e89449ab00dc96ee752013f6b0a792a1e896a1222a489f8d1057` -> `9fb87d887789dea1421ae04958dc179b2c462d33c9f07130e1af0c471e0fcc1d` (Class A, `committed`)
- `tooling/linux/build-all-linux.sh`: `67e5df27c74cebe6deace84658535ad95410d714414a441e14a65fd9f10dcda6` -> `b2cd78735896e3133298ecffd61373ac86d349a25c68dbb7498bdf9fe502d082` (Class A, `committed`)
- `tooling/linux/gpt-layout.py`: `937409077651aeace7f9bda8b8950f5f3baa29ae61e9bc8d893931b5d5cb299a` -> `b0afcbfab5c7c8f68f5308a7faf8d6c2177aa6989de3f7b49f62f9f9ce309212` (Class A, `committed`)
- `tooling/userland/stage.py`: `0a53a081aa124d7634960b84e9aab2653fd40fc968f240ac9ba5a6d7f884242d` -> `2826f6479b4cd45162612693260d3f67c0bd38bcdfe54802908e7a1bae340df9` (Class A, `committed`)
- `tooling/userland/test-stage.py`: `bee88d005a12d41a03bb702fec7d6533eb618608aea67de9022ef04ae33a8e0f` -> `ddfe24aecda44e416c3e579bd33667b147d49f9f7a74e45716a1cd219723e0cc` (Class A, `committed`)

### 2026-12-24 OS DMG Probe Hardening + Clean-Clone Dry-Run Guard (review follow-up)
- `tooling/k273/prepare-k27-tree.sh`: `4ae3e60800a962496e921ddbb46b9e4a40eecd78a7d71c31da8e1dbabc941b21` -> `a8cf7b0878a44d4bc158e10bdd99d76d7f00b7e5cd56134fb49ebe5fa6286b46` (Class A, `committed`)
- `tooling/userland/stage.py`: `2826f6479b4cd45162612693260d3f67c0bd38bcdfe54802908e7a1bae340df9` -> `16cd63ba0bb77dde80d920bfff3008d21df9c56047ed45ea0f1eeb2422f5d0dd` (Class A, `committed`)
- `tooling/userland/test-stage.py`: `ddfe24aecda44e416c3e579bd33667b147d49f9f7a74e45716a1cd219723e0cc` -> `bb4c4c5ccb69dfb3dee251bd36bd5b4c88ddd402c63ead710af196a07959bc77` (Class A, `committed`)

### 2026-12-24 KB Backfill v0.7.2-rc1/v0.7.2/v0.7.2.1 + check-kb-sync Gate
- `docs/kb/current-state.md`: `6e1947a1dc5c10cdd69e863d08d43183512c06587e64812e5c0aea249ea92f02` -> `cd56c31ad1e3c21bb6671ce231b38eee90de4d2f129ed8badb79876b2e7e64e2` (Class A, `committed`)
- `docs/kb/issues.json`: `628b9b1fe68785bafdce4dafdc120fa89ef86d81155475abc7ab496d31bb7976` -> `baac4357386b8ad8a5bf78f7754e82cdb061ebe08045f0b1b98ae30929a32928` (Class A, `committed`)

### 2026-12-24 CI Relink Dir Fix + Trilingual Support-Matrix Gate (same commit as the KB backfill)
- `README.md`: `070dccdd3acaff6df242726bed72bc52307472f2bb29d5eca04960c1858be835` -> `4f230b0d8bd6c2c745025beac2243be91e05e1cc3092046961ffe9ea790f4a37` (Class A, `committed`)
- `tooling/k273/prepare-k27-tree.sh`: `a8cf7b0878a44d4bc158e10bdd99d76d7f00b7e5cd56134fb49ebe5fa6286b46` -> `1351866a9cdbb278999a4619839d81d05c5ce1cd8c6e7bb8a583ba22fd64e04c` (Class A, `committed`)
- `tools/tests/test_linux_zero_mac_install.py`: `a333cd20578544dab540c6695293b8f74bc7a8d869f0e45285226f7ec0f01ebc` -> `fe4be449c956e2b3910185ccbb6f48b5dcaa52cd22baea4237492e1242ec7230` (Class A, `committed`)
- `.github/workflows/build-artifacts.yml`: `ce23dc40d4079fc8e0a354d42e16a9404f43bec91d0c749d6c232fa9cc9974c8` -> `e9ddc06a1771b88988393a777fe58cf31e12384d79091ea8c50f5fec16194aeb` (Class A, `committed`)

### 2026-12-24 Switch Build Artifacts Metal V2 Runner Default to macos-26
- `.github/workflows/build-artifacts.yml`: `e9ddc06a1771b88988393a777fe58cf31e12384d79091ea8c50f5fec16194aeb` -> `559ad118ebf054171e430176b645a3d30c0a00f79e267f7798143fe1a5cdcf88` (Class A, `committed`)

### 2026-12-24 Unified Parity Release Sync (AUDIO-003 + Stencil8 + FairPlay UID1 + lifs IOBSD + Gate 4 A2 + Single-Volume Parity)
- `configs/profiles/piano-120hz-v2.toml`: `9a6d884a6b35f88324ac670f5e49629c35e1c20e413fce10de77c696b4d88864` -> `13e462f0085229488b4be2fc61d8b237dfca69d7d8e452e8f4299c126504ad18` (Class A, `committed`)
- `tooling/k27/build-native-image.sh`: `9fb87d887789dea1421ae04958dc179b2c462d33c9f07130e1af0c471e0fcc1d` -> `3df4a8e9ba22e615ca079ea622dbcbccdb6d6064aba7ae20bf0820deff7e008f` (Class A, `committed`)
- `tooling/k27/kext/PianoUsbHostStackA2.json`: `8fa84fd621e84866478e418ac8185fb521b292db1d7a2152bd33304857fc9ec7` -> `3463b823260a5219fb7568f138de0efa7fa00fe5da040d1269bc8da29904abfa` (Class A, `committed`)
- `tooling/k273/build-k273-image.sh`: `5c349bad67a736adabff8c588a9963afbcd54b5b84ccc4cdf9e8b5f7d6883e34` -> `6fe37821996363b97e4e226d33ab58151f0b6d42eccf3fef5f5e0c1848d6d0af` (Class A, `committed`)
- `tooling/linux/build-all-linux.sh`: `b2cd78735896e3133298ecffd61373ac86d349a25c68dbb7498bdf9fe502d082` -> `1815e47bdc250e0dc86146a75df30de27b65c15ce15c14616528b9ff4f5cef98` (Class A, `committed`)
- `tools/check-kc-gates.py`: `b346e13cc7a3440b796f742706bb278239652bca0007a5d760a6bcf93f67a485` -> `1a5df35d13d293f0a97f08916f6641424609550b054fde0de5eb1bf57a79201a` (Class A, `committed`)
- `tools/tests/test_kc_gates.py`: `69027ba11850284ffde98e14203628c8aadf93dac440820a1e1787e4a39e32c1` -> `d8ee86410cdb5b4b5862c4f3c2760b9a44c5d6a1601ec065864e24f58abc4f21` (Class A, `committed`)

### 2026-12-24 Still Wallpaper Login-Window Default, GPU Bundle Parent Stamp, Linux Firmware Fallback & Rebuild-Chain Sync
- `drivers/PianoA830/board/tests/test_gpu_qualification_top.cpp`: `d0c8bf0485c46fe3ea0384d25062721b6b8951d3e0e5c083fcc4359bd872eb96` -> `e3731c4444a83ceba271adc0adfe14e930351fa7724bde532ac64665a9deaafc` (Class A, `committed`)
- `tooling/bootimg/build-ram-images.py`: `cdf531d0f04edc43110b761280c2eed5ceda474c7c17be7af1577ac68aeab657` -> `43d3023b47acabcb17387dadb297e81c42b134967a84fce911f1cd92709c8f23` (Class A, `committed`)
- `tooling/k27/build-native-image.sh`: `3df4a8e9ba22e615ca079ea622dbcbccdb6d6064aba7ae20bf0820deff7e008f` -> `3bcc7430d85838c0b219ccadebf6a70d2002e030fad27b50292d1499aa2417bf` (Class A, `committed`)
- `configs/userland.toml`: `3096233b514f00d6289607258de72fa7398397821dea8b3856924065429f589d` -> `ec32f08cca9d28d23829fe765e2c63194e5a0c8e1e25772f8d3e21e7c170e192` (Class A, `committed`)
- `tooling/k27/still-wallpaper.sh`: `6f5cd36dc28d9a14aa1c8ba52aeec5bbe9b9b7455f2362b022dc592c0bdd7891` -> `f5247d00eaa7cb09d8eab0a724599691f2ebba061230dc6b21ff1fb1a671c35f` (Class A, `committed`)
- `tooling/linux/build-all-linux.sh`: `1815e47bdc250e0dc86146a75df30de27b65c15ce15c14616528b9ff4f5cef98` -> `43964efa3cc2858fe480723b07e9743317f03df93aee2dcf3875268886b2673b` (Class A, `committed`)
- `tooling/userland/test-stage.py`: `bb4c4c5ccb69dfb3dee251bd36bd5b4c88ddd402c63ead710af196a07959bc77` -> `e28b8bea392085a2be909082b05c68765fc768ec2295177b19653598e6a30943` (Class A, `committed`)
- `items[script.build-ram-images.py.current]` (`tooling/bootimg/build-ram-images.py`): `d9f8d429d65c15f90de2c556191b56ee57301ede6f2a1afa858d4c96c08429d1` -> `43d3023b47acabcb17387dadb297e81c42b134967a84fce911f1cd92709c8f23` (Class A, `committed`)
- `items[script.build-native-image.sh]` (`tooling/k27/build-native-image.sh`): `3df4a8e9ba22e615ca079ea622dbcbccdb6d6064aba7ae20bf0820deff7e008f` -> `3bcc7430d85838c0b219ccadebf6a70d2002e030fad27b50292d1499aa2417bf` (Class A, `committed`)
- `tools/tests/test_linux_clean_clone_build.py`: `d61a596f3ccc7f4dfc37c9e15dffbdb0a603fa90a24bdb7d83109bae4e619285` -> `e6ed2020db5b113bff81c1deb136a3a01a4b848fe7b4d215168fa8b2a98552a3` (Class A, `committed`)

### 2026-12-24 Kext Host-Test CC/CXX Clang Default + AndroidBrightness Ternary Cast
- `tooling/linux/build-all-linux.sh`: `43964efa3cc2858fe480723b07e9743317f03df93aee2dcf3875268886b2673b` -> `76d89ef865434237db9ff9779a0cda99e55f3b34f903f1357ffe7a59ba2ccf25` (Class A, `committed`)

### 2026-12-24 Scope Kext Host-Test CC/CXX to step_kexts Env
- `tooling/linux/build-all-linux.sh`: `76d89ef865434237db9ff9779a0cda99e55f3b34f903f1357ffe7a59ba2ccf25` -> `005e4412fad2ea54540eaa9f9224c9c9408681ab2d398e9ab01286eb89506f61` (Class A, `committed`)

### 2026-12-24 Volatile Boot Reserve 512 MiB Cap & step_image Zero-Arg Automation
- `configs/profiles/piano-120hz-v2.toml`: `13e462f0085229488b4be2fc61d8b237dfca69d7d8e452e8f4299c126504ad18` -> `d8accd421c97b2f328e10d12c2b2ced775ce3e3c559addcd50ae763b770ea3ae` (4807 bytes, Class A, `committed`)
- `tooling/k27/build-native-piano-audio.sh`: `87324825a0395520554abcbbb0f990f640b253482cbd6fb45f3c0480d4f055d7` -> `dcc983c1e815fd8bc449b6d4e586f8c05fb1d120648657e8ea4de4158c320e7f` (11790 bytes, Class A, `committed`)
- `tooling/linux/build-all-linux.sh`: `005e4412fad2ea54540eaa9f9224c9c9408681ab2d398e9ab01286eb89506f61` -> `94cff54904da5e1793058c729053cedfbb7072e791d0b74871d20620f42ddf8f` (18349 bytes, Class A, `committed`)
- `tools/tests/test_linux_clean_clone_build.py`: `e6ed2020db5b113bff81c1deb136a3a01a4b848fe7b4d215168fa8b2a98552a3` -> `62c1f8dd5a8a1ab548c73b681c184894b5e9edb6bcf6f7ad8b7d0f256737623f` (26813 bytes, Class A, `committed`)
- `tools/tests/test_oss_ecosystem_defaults.py`: `d39fc9a5ea759ea0d9fa25d3586ffc4ec687685aaa9851e07bb596c4d361afd3` -> `7949744817d219b77d9e58c440b66e1887c5e9a50beb9b940eff48c91637845c` (19206 bytes, Class A, `committed`)

### 2026-12-24 PianoDpu Adopted 22 GiB Pages, DisplayVendorID-610 HiDPI Overrides & Probe Fixes
- `tooling/userland/stage.py`: `16cd63ba0bb77dde80d920bfff3008d21df9c56047ed45ea0f1eeb2422f5d0dd` -> `97915d4dc9d4c7dbca9b84d6ac603953a2f89485794403516ccce89435fd18ef` (101827 bytes, Class A, `committed`)
- `tooling/userland/test-stage.py`: `e28b8bea392085a2be909082b05c68765fc768ec2295177b19653598e6a30943` -> `81e503ba688416c1f8d2a867d7cbb310a6f25e6f2494b50f8df0cbcd4b4432fd` (89241 bytes, Class A, `committed`)

### 2026-12-24 FD 0003 Skip ESP Loader, USB Adopted DRAM + UCSI Grace, Touch Latch & EMA
- `tooling/firmware/build-fd.sh`: `5a78111066ad65c760ecc31bdb4022cbce27608f25f0fe0cbb744fef99439f95` -> `98d6a7a79fa60a098b990f88d33a5967b36a475dd82165cdd019c00a80b12ddd` (2981 bytes, Class A, `committed`)
- `tools/tests/test_oss_ecosystem_defaults.py`: `7949744817d219b77d9e58c440b66e1887c5e9a50beb9b940eff48c91637845c` -> `b5f331a4fd36dee04fc560842e9176e9115eb27bf5d96f8f1f17284c8b4abd49` (19853 bytes, Class A, `committed`)
- `firmware/patches/0003-pianoPkg-bds-unixnu-skip-esp-loader.patch`: `None` -> `5ad5f93b0fcb1b6685440df5997493c2cbd6b4ac34197a4feafa70cf53496800` (2795 bytes, Class A, `committed`)

### 2026-12-24 Probe Strictness (#09/#12), Display Override Parent chmod & Stage Ledger Sync
- `tooling/userland/stage.py`: `97915d4dc9d4c7dbca9b84d6ac603953a2f89485794403516ccce89435fd18ef` -> `02630d8e9cf29feb98ca7dddaa930cb34e70f40400c1180cab47cf5250ffe3ac` (102014 bytes, Class A, `committed`)
- `items[seed.stage-userland]` (`tooling/userland/stage.py`): `16cd63ba0bb77dde80d920bfff3008d21df9c56047ed45ea0f1eeb2422f5d0dd` -> `02630d8e9cf29feb98ca7dddaa930cb34e70f40400c1180cab47cf5250ffe3ac` (102014 bytes, Class A, `committed`)

### 2026-12-25 ArmDTPlatform excludeList ('options') Patch & Gate 4 Check
- `tooling/linux/bootstrap-k27-linux.sh`: `a489e2cedf96d91714da4b3b7b13d33edd502b742abfc77b0aa263d19369ba12` -> `4f7fd8ce1a692a206e87fe22703e816ad1dc342f50a30b7f6d7420665a905ee1` (26807 bytes, Class A, `committed`)
- `tools/check-kc-gates.py`: `1a5df35d13d293f0a97f08916f6641424609550b054fde0de5eb1bf57a79201a` -> `f556c1f9c87e2e6f2b10d2f6f1da344afd8edd3f554bea522202efa2c9ce83f7` (46141 bytes, Class A, `committed`)
- `items[gate.check-kc-gates.py]` (`tools/check-kc-gates.py`): `1a5df35d13d293f0a97f08916f6641424609550b054fde0de5eb1bf57a79201a` -> `f556c1f9c87e2e6f2b10d2f6f1da344afd8edd3f554bea522202efa2c9ce83f7` (46141 bytes, Class A, `committed`)
- `tools/tests/test_kc_gates.py`: `d8ee86410cdb5b4b5862c4f3c2760b9a44c5d6a1601ec065864e24f58abc4f21` -> `1c4ce38ed4854b30def038032de34aa9688664d61fd2f5b421007938078436dc` (24936 bytes, Class A, `committed`)
- `items[gate.test_kc_gates.py]` (`tools/tests/test_kc_gates.py`): `d8ee86410cdb5b4b5862c4f3c2760b9a44c5d6a1601ec065864e24f58abc4f21` -> `1c4ce38ed4854b30def038032de34aa9688664d61fd2f5b421007938078436dc` (24936 bytes, Class A, `committed`)
- `k27/patches/platform/0001-armdt-exclude-options.patch`: `None` -> `e4e011d9b7eeb9916e25bbd7d1e53ef1ef236575fb769bd49fbfaf3b583395d2` (349 bytes, Class A, `committed`)

### 2026-12-25 Touch IRQ Priority & Missed-Frame EMA, Video 10-bit Fallback, Scaled Dirty Rects & Seed Guard
- `drivers/NativeGopDisplay/tests/gop_host.cpp`: `cf9a5187b22638b1ac04c54c414a4a0a30c24cb2b66bb2f1fb73689c493d3ed4` -> `fe1af4c50f896b6a05055df6b23e63b2a4725098c3d37fa3668f4137e2c94416` (136122 bytes, Class A, `committed`)
- `tooling/linux/build-all-linux.sh`: `94cff54904da5e1793058c729053cedfbb7072e791d0b74871d20620f42ddf8f` -> `805c7e6f537bf08e1f52553232ce9685b83c8d4b33f7a99307e8e4ee063927dc` (19890 bytes, Class A, `committed`)
- `tools/tests/test_linux_clean_clone_build.py`: `62c1f8dd5a8a1ab548c73b681c184894b5e9edb6bcf6f7ad8b7d0f256737623f` -> `752e2fe9c5a1d9a69b5ee39ba36ebe07971600ce9ebff6585c5f52911666f2d8` (30563 bytes, Class A, `committed`)

### 2026-12-25 Touch Connected-Domain Centroid, Live Wi-Fi en0 / No-nohup Update & Base-Seed Dump Guard
- `items[seed.stage-userland]` (`tooling/userland/stage.py`): `02630d8e9cf29feb98ca7dddaa930cb34e70f40400c1180cab47cf5250ffe3ac` -> `82bfb035e4940507ad2bccd75855ac1c6066d97c000bf70717290dd3e5fe3330` (102008 bytes, Class A, `committed`)
- `tooling/userland/stage.py`: `02630d8e9cf29feb98ca7dddaa930cb34e70f40400c1180cab47cf5250ffe3ac` -> `82bfb035e4940507ad2bccd75855ac1c6066d97c000bf70717290dd3e5fe3330` (102008 bytes, Class A, `committed`)
- `tooling/userland/test-stage.py`: `81e503ba688416c1f8d2a867d7cbb310a6f25e6f2494b50f8df0cbcd4b4432fd` -> `e2bab08ec869a888a6deaf295d08742f86b9f94d7bd85364e04421923422a52f` (89556 bytes, Class A, `committed`)
- `tooling/linux/build-all-linux.sh`: `805c7e6f537bf08e1f52553232ce9685b83c8d4b33f7a99307e8e4ee063927dc` -> `334a37c2cbf061ec7c0b83abef274854ccbd25d37d668afbf5d03036152dba96` (20409 bytes, Class A, `committed`)
- `items[script.build-native-image.sh]` (`tooling/k27/build-native-image.sh`): `3bcc7430d85838c0b219ccadebf6a70d2002e030fad27b50292d1499aa2417bf` -> `8eb5533a8a0c6d5d20fc4f0d5293eabe9c289141eeb60c5b288cd6165b73c48d` (21986 bytes, Class A, `committed`)
- `tooling/k27/build-native-image.sh`: `3bcc7430d85838c0b219ccadebf6a70d2002e030fad27b50292d1499aa2417bf` -> `8eb5533a8a0c6d5d20fc4f0d5293eabe9c289141eeb60c5b288cd6165b73c48d` (21986 bytes, Class A, `committed`)
- `tools/tests/test_linux_clean_clone_build.py`: `752e2fe9c5a1d9a69b5ee39ba36ebe07971600ce9ebff6585c5f52911666f2d8` -> `20dffe06cec4ff02331616ca5608977eab6a1e745ae97b1f65277c49bb83e483` (31378 bytes, Class A, `committed`)

### 2026-12-25 v0.7.4 Track A: Region 0 Kernel/Modem PIL Reclaim (+530 MiB) & Hexagon V79 CDSP/FastRPC/Live Text (pil-tail 70 MiB Blacklisted)
- `configs/profiles/piano-120hz-v2.toml`: `d8accd421c97b2f328e10d12c2b2ced775ce3e3c559addcd50ae763b770ea3ae` -> `21323a0ad856f7f8e85de5fb00ced7e9cff7246c52e978c632f7eab4977ab595` (5054 bytes, Class A, `committed`)
- `items[kernel.src.NativeAdrenoVm.cpp]` (`drivers/PianoA830/adreno830/NativeAdrenoVm.cpp`): `53a93297282c07dd16853e721bdad3942cb22cfe700e00323a4294aeaba0b458` -> `2f922e71d4b2e5f0c3bd58777535fbdf7b0a0df98e7fe0ba01260ae3c07b90f0` (107701 bytes, Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoVm.cpp`: `53a93297282c07dd16853e721bdad3942cb22cfe700e00323a4294aeaba0b458` -> `2f922e71d4b2e5f0c3bd58777535fbdf7b0a0df98e7fe0ba01260ae3c07b90f0` (107701 bytes, Class A, `committed`)
- `drivers/PianoA830/adreno830/tests/test_pagedvm.cpp`: `ad910da0250d9e3fc1e586908a3c41f3b9374cdbbde10994bee04ca707f44047` -> `f45558a5b04a91bb59320395de77c7a3d32f54aa0765a298d4890d1e11802f09` (63068 bytes, Class A, `committed`)
- `firmware/patches/darwinboot/0005-DarwinBoot-22g-excluded-and-region0-outside-adoption.patch`: `247bc4029208908b5f608e68a010cfbee3113eb6fb4caaf58164df1eb44082a5` -> `3797cf41ec539d38042943d0f37afe264b1f6f193ea4e788300df558167764c6` (111213 bytes, Class A, `committed`)
- `k27/patches/k273/0021-vm-adopt-outside-dram-and-excluded-region1-holes.patch`: `bfffae805c8ec4ee7c3a3301248c137d54cf5320537d29ae33698ba7f6ef4e92` -> `502d99a6746257f128e53b1e07d00de056785413298fdfd1e01a64b630dd511a` (49276 bytes, Class A, `committed`)
- `k27/patches/k273/README.md`: `2c7a69d048b3698de6cadf35b42f06fd117297fe957db62fbfccfeb6219c5980` -> `cf69999c2df8e527da7553f0f074acd0a80e00a1b5f8c5d6d3e51f0d672f158d` (26303 bytes, Class A, `committed`)
- `items[script.boot_args.py]` (`tooling/adt/boot_args.py`): `20eeb9f6dba985902d353c990ce1ddd1f32ba10175672f51b6887dae62042118` -> `64a139e77a83056f4a53eb859a3e5d7ba2f683a6279cbe2325fdfc5b932632d9` (27223 bytes, Class A, `committed`)
- `tooling/adt/check-ram-window.py`: `a5c20753231baf5964766476d1d4525424dc88b68ecf5a3cbb984c8ea5c77bc6` -> `552ae61cd4193a805df8f33c711b27710763de3d53285c79732f4a0397e51069` (8670 bytes, Class A, `committed`)
- `items[script.build-native-image.sh]` (`tooling/k27/build-native-image.sh`): `8eb5533a8a0c6d5d20fc4f0d5293eabe9c289141eeb60c5b288cd6165b73c48d` -> `395a468bb292a2e0775498c3714a19a23e8ac2cba3e13bf2b4f69f2b95b3b57b` (22013 bytes, Class A, `committed`)
- `tooling/k27/build-native-image.sh`: `8eb5533a8a0c6d5d20fc4f0d5293eabe9c289141eeb60c5b288cd6165b73c48d` -> `395a468bb292a2e0775498c3714a19a23e8ac2cba3e13bf2b4f69f2b95b3b57b` (22013 bytes, Class A, `committed`)
- `tooling/k27/build-native-piano-video.sh`: `c658655cd7f38b0cccf5fe4e3575bfd9a49c627293f2c34719e222baff39e679` -> `384983d6fca9e5e9629f3d3b875cba6ecb062924592287b1852b1b34929c912b` (8004 bytes, Class A, `committed`)
- `tools/tests/test_gpu_camera_memory_invariants.py`: `65f52c8e287d415bfb3dbe0d210a1151fd8352815123cc45a4cca38a6cb7df45` -> `06a588c42d0273efb003df9890b507d8f85b055a62078995fe7fac85c9ce2e32` (9627 bytes, Class A, `committed`)
- `tools/tests/test_memory_adoption_geometry.py`: `fdd54742b9c974921a29549c00f9d2d5250285b87f2c5a2a42eb1b0bd166b873` -> `32ef636c6af4b9118e96f4fa99c8afb1b00c84f99962919d4ee0e19b5f0cb26b` (61556 bytes, Class A, `committed`)
- `tools/tests/test_profile_and_userland.py`: `6e639b8bfd3d8999b21d3ccbc2c7b33918969ff1560dd5bc9eda8c5a9b3b8348` -> `b9fd2745ab4d474c24bdc014e2863f162105a5661e193b6d31ba1d60caf8c1c4` (21627 bytes, Class A, `committed`)

### 2026-12-25 v0.7.4 Track B: Auto-Brightness Sensor Pack (sunuefi_esp, --ubuntu-dir, Auto-Stage, piano-backlight-auto=1)
- `tooling/linux/build-all-linux.sh`: `334a37c2cbf061ec7c0b83abef274854ccbd25d37d668afbf5d03036152dba96` -> `e8dde1f3ea3aafcd713a8d8648515e3623037f3ac4a3df11aee51c545a2f0d31` (22290 bytes, Class A, `committed`)
- `configs/profiles/piano-120hz-v2.toml`: `21323a0ad856f7f8e85de5fb00ced7e9cff7246c52e978c632f7eab4977ab595` -> `02aa32e3012e36784bb83936486d0f114d55c3a78ea3b3ec6dd25507fecde8bf` (5083 bytes, Class A, `committed`)
- `tools/tests/test_profile_and_userland.py`: `b9fd2745ab4d474c24bdc014e2863f162105a5661e193b6d31ba1d60caf8c1c4` -> `0aadf4ce214ba88925277165b380212471669b24bb4ec54bf9c161a95c53d7d8` (21675 bytes, Class A, `committed`)

### 2026-12-25 v0.7.4 Track C: Universal 3/4-OS ESP Auto-Installer & Read-Only Adaptive GPT Wizard
- `docs/zh-CN/build-and-install.md`: `28b3ce38f95a5f90c98434b4e06bc66a3fb343d50a0c72ec8eb9d2d2d2a2f3d1` -> `4867b6c1bed136ea9eeecdc04c6b03209b126add2b33214bc8aa525f98b2bc03` (45755 bytes, Class A, `committed`)
- `tooling/linux/gpt-layout.py`: `b0afcbfab5c7c8f68f5308a7faf8d6c2177aa6989de3f7b49f62f9f9ce309212` -> `773337af61d703adc930128640f3ba220817464eb79b1bdd4e30a06d65a1668e` (27030 bytes, Class A, `committed`)

### 2026-12-25 v0.7.4 Review Hardening: FastRPC Overflow Checks & Minor Script Guards
- `tooling/linux/build-all-linux.sh`: `e8dde1f3ea3aafcd713a8d8648515e3623037f3ac4a3df11aee51c545a2f0d31` -> `072d8e44478295afb66c9e243df04a3085610950e0feff3e37d9b4354b4c0cea` (22290 bytes, Class A, `committed`)
- `tooling/linux/gpt-layout.py`: `773337af61d703adc930128640f3ba220817464eb79b1bdd4e30a06d65a1668e` -> `a4593060d30f39260b46933c513d4fdf5cdb8c0b39be5f582a22cd018878f782` (27164 bytes, Class A, `committed`)

### 2026-12-25 v0.7.4 Linux Host Test & Compiler Fixes
- `firmware/patches/darwinboot/0005-DarwinBoot-22g-excluded-and-region0-outside-adoption.patch`: `3797cf41ec539d38042943d0f37afe264b1f6f193ea4e788300df558167764c6` -> `74a7bb0ecea73485b198167b716e18633625f8c361eea4cee86fc7b3c65d804d` (111408 bytes, Class A, `committed`)

### 2026-12-25 v0.7.4-rc2: Fail-Closed Region0 Adoption, bindfs_vget Guard & RamBlock Telemetry
- `configs/profiles/piano-120hz-v2.toml`: `02aa32e3012e36784bb83936486d0f114d55c3a78ea3b3ec6dd25507fecde8bf` -> `2d1982e1576713d85a71496505d0347415cdd53de0e1609164cddf66b34ff44a` (5026 bytes, Class A, `committed`)
- `tools/tests/test_profile_and_userland.py`: `0aadf4ce214ba88925277165b380212471669b24bb4ec54bf9c161a95c53d7d8` -> `c0f2df8067ae849f4aeee20b328adb838a5bdf8d430d9679fc3d21c59bb9640c` (21824 bytes, Class A, `committed`)
- `firmware/patches/darwinboot/0005-DarwinBoot-22g-excluded-and-region0-outside-adoption.patch`: `74a7bb0ecea73485b198167b716e18633625f8c361eea4cee86fc7b3c65d804d` -> `a8b64a7b88c23b574dbc73375fc1c7362328e723932bb8e4cf8884e2c048441b` (111470 bytes, Class A, `committed`)
- `tools/tests/test_memory_adoption_geometry.py`: `32ef636c6af4b9118e96f4fa99c8afb1b00c84f99962919d4ee0e19b5f0cb26b` -> `e6c97da9b2aa50ea945a82f468006d6d6357c630db6e23a4b8f0d78ada252ab5` (61570 bytes, Class A, `committed`)

### 2026-12-25 v0.7.4-rc2: Zero-Click Camera SystemExtension Baking & PianoCameraCapture Trustcache
- `items[seed.stage-userland]` (`tooling/userland/stage.py`): `82bfb035e4940507ad2bccd75855ac1c6066d97c000bf70717290dd3e5fe3330` -> `f9f76e0b34fa864a63889e328b082473087b3a458aff1d629f191d24dec2c0cb` (103760 bytes, Class A, `committed`)
- `tooling/userland/stage.py`: `82bfb035e4940507ad2bccd75855ac1c6066d97c000bf70717290dd3e5fe3330` -> `f9f76e0b34fa864a63889e328b082473087b3a458aff1d629f191d24dec2c0cb` (103760 bytes, Class A, `committed`)

### 2026-12-25 v0.7.4-rc2: Idempotent start-sysextd.sh & 0005 Comment Sync
- `firmware/patches/darwinboot/0005-DarwinBoot-22g-excluded-and-region0-outside-adoption.patch`: `a8b64a7b88c23b574dbc73375fc1c7362328e723932bb8e4cf8884e2c048441b` -> `82f35e8a3f14d63a278e5a5e461cebd97c2592f7071a5923355d5f4e1f9bdbba` (111435 bytes, Class A, `committed`)

### 2026-12-25 v0.7.4-rc3: NativeUfs Snapshot Async Callback & Context Before hostSlotGive
- `drivers/NativeUfs/NativeUfs.cpp` (`nativeufs.cpp.current`): `7181864ab5254c1302e1db1338494b803ac525ebb8deba932c09228d08b30cea` -> `6d187192e325eda5d986969ca7b2685cae13fa3b272741f4430fef9e99f039d7` (232332 bytes, Class A, `committed`)

### 2026-12-25 v0.7.4 Hexagon V79 CDSP/NPU & Fail-Safe ANE Out-of-Box
- `items[seed.stage-userland]` (`tooling/userland/stage.py`): `f9f76e0b34fa864a63889e328b082473087b3a458aff1d629f191d24dec2c0cb` -> `c21ab0489aca99a2f603f275ae321ca4091072621f06013124262310b3445d5c` (108570 bytes, Class A, `committed`)
- `configs/profiles/piano-120hz-v2.toml`: `2d1982e1576713d85a71496505d0347415cdd53de0e1609164cddf66b34ff44a` -> `1a32da60711a30cf737518b49781e36555add260599bfda9fddd86fd6adedf75` (5045 bytes, Class A, `committed`)
- `tooling/linux/build-all-linux.sh`: `072d8e44478295afb66c9e243df04a3085610950e0feff3e37d9b4354b4c0cea` -> `360f49a92ed94845d804e8f6d4f2b7efb073f81b815ae63c41d9abd3abd78269` (25226 bytes, Class A, `committed`)
- `tooling/userland/stage.py`: `f9f76e0b34fa864a63889e328b082473087b3a458aff1d629f191d24dec2c0cb` -> `c21ab0489aca99a2f603f275ae321ca4091072621f06013124262310b3445d5c` (108570 bytes, Class A, `committed`)

### 2026-12-25 v0.7.4 Native PianoAlsService Auto-Brightness Toggle & +530 MiB Region0 Reclaim
- `tooling/k27/build-native-piano-sensors.sh`: `2321984a1e8818177f87ee008a243fbc404d680c370923b6fd838a7e64f6fb2a` -> `1e5fe7eda4c3eddf2f927f3975185d34b16833a13948bfde2885f1e869614979` (3972 bytes, Class A, `committed`)
- `configs/profiles/piano-120hz-v2.toml`: `1a32da60711a30cf737518b49781e36555add260599bfda9fddd86fd6adedf75` -> `31c2021001df13894cdd57148b93c0aa9431c3fdf1867962d0111d7f819ba3ab` (5073 bytes, Class A, `committed`)
- `tools/tests/test_profile_and_userland.py`: `c0f2df8067ae849f4aeee20b328adb838a5bdf8d430d9679fc3d21c59bb9640c` -> `d07777e88ba3b47d1d2b8d390176d7c7e71886f137b7d8ab707b007d4d0472a9` (21686 bytes, Class A, `committed`)
- `firmware/patches/darwinboot/0005-DarwinBoot-22g-excluded-and-region0-outside-adoption.patch`: `82f35e8a3f14d63a278e5a5e461cebd97c2592f7071a5923355d5f4e1f9bdbba` -> `74a7bb0ecea73485b198167b716e18633625f8c361eea4cee86fc7b3c65d804d` (111408 bytes, Class A, `committed`)
- `tools/tests/test_memory_adoption_geometry.py`: `e6c97da9b2aa50ea945a82f468006d6d6357c630db6e23a4b8f0d78ada252ab5` -> `32ef636c6af4b9118e96f4fa99c8afb1b00c84f99962919d4ee0e19b5f0cb26b` (61556 bytes, Class A, `committed`)
- `drivers/PianoSensors/IOKit/hid/IOHIDEvent.h`: `6126eebe62108e9b0083194ee069a724e3bb3d814371b622680cf843b14d6c6a` (667 bytes, Class A, `committed`)
- `drivers/PianoSensors/PianoSensors.cpp`: `be1f1e7c47d73bca620bed9f77f073a460984fed32afd72f0b705e5aa2dee9e6` (71737 bytes, Class A, `committed`)
- `tooling/k27/kext/PianoSensors.json`: `5d753f3302d7c7d67fc28d99577aff7bdd4701b391f3d275e209324e14d50c34` (1112 bytes, Class A, `committed`)

### 2026-12-25 v0.7.4-rc4: Sensors Graphics Includes & Linux LLD/Hexagon Toolchain Auto-Probe
- `tooling/k27/build-native-piano-sensors.sh`: `1e5fe7eda4c3eddf2f927f3975185d34b16833a13948bfde2885f1e869614979` -> `7caf7f0b02d226daaf764ce2df6aa16c0ee70cdeaf7f31a3a6409a027e42151e` (4038 bytes, Class A, `committed`)
- `tooling/linux/build-all-linux.sh`: `360f49a92ed94845d804e8f6d4f2b7efb073f81b815ae63c41d9abd3abd78269` -> `ccc23b83a0e4d426ffda3729f255748fc8cb97e0d3644ba1f9b329d284c35de9` (25735 bytes, Class A, `committed`)

### 2026-12-25 v0.7.4 Release Docs, Trilingual README Sync, KB Snapshot & README Freshness Gate
- `README.md`: `ccb81f5be72408b49e3fc841df0b73fe07c686785e68e1b031a47356ccecbf46` -> `8af1d5722a2be21079d40bd591080fc23a136d8441e4aee79b949e45b707f506` (17257 bytes, Class A, `committed`)
- `docs/kb/current-state.md`: `fee53cd08050e4970e8d18481e6240f81b3fd923cf126eacbae65a97fd08eefe` -> `36f147ee2ba150c79f1f860c429504e79b1c011b5f8bd8dac5992225d4b12c57` (4987 bytes, Class A, `committed`)
- `docs/kb/issues.json`: `f044b777893f2a958da99070dc851d7728479fdf56901f5ca3c298a1810691c6` -> `b4612eab4d13f75ed264a5c46ab269bf3f13c86f33fa96a835c1b614b2615926` (17122 bytes, Class A, `committed`)

### 2026-12-25 On-Device `installer.img` & Native APFS Volume Group (`installer_img_feasibility`, M0–M5)

#### Architectural Retirements & Transitions
- **Retired `NativeRamBlock` & 6 Data-Store Boot-Args (M1)**: `configs/k27-native-kexts.txt` removes `NativeRamBlock` (`30 -> 29` default bundles; reference source kept in `drivers/NativeRamBlock/`). `configs/k273-adt.toml` sets `packed_data_ramdisk = false` while keeping `persistent_data = true`. `configs/profiles/piano-120hz-v2.toml`, `tooling/adt/profile_args.py`, `tooling/bootimg/build-ram-images.py`, `tooling/linux/deploy-esp-multiboot.py`, and `tools/check-kc-gates.py` retire `data-persist`, `data-store-lba`, `data-volatile-mib`, `data-volatile-reserve-mib`, `data-store-concurrent`, and `data-store-write-back` in favor of native APFS Volume Group (`PianoSystem (S)` + `Data (D)`) published RW via `NativeUfs` (`NXSB`).
- **Runtime Firmware Decoupling (M0)**: `PianoTouch`, `PianoKeyboard`, and `PianoA830` load firmware at runtime from `EFI/UniXNU/firmware/<Kext>/<file>` via `piano_fw_load_any()` and `PianoEspFind.h` (`macos_esp` -> `esp` -> `sunuefi_esp` -> GPT EFI System Partition GUID `{C12A7328-F81F-11D2-BA4B-00A0C93EC93B}`); Touch calibration migrates to ADT `/chosen/piano-touch-calibration` (`PTCHCAL1`) preserving `TOUCH-002` and `kUnitCalibration` fallback.
- **Deferred Target-Host / Real-Tablet Gates**: `piano-debian` execution of `tools/installer-build`, `tools/installer-pack`, `apfs-tools` loopback `apfsck`, and full built KC `check-kc-gates.py` 6/6 remain deferred until `piano-debian` is online; real-tablet `boot_a` / partition writes remain gated on explicit user authorization.

#### External Locked Inputs (`pins/installer.lock.toml` & `pins/installer-ui.lock.toml`)
- **Class A/External UI Build-Time Pins (`pins/installer-ui.lock.toml`, fetched into `out/installer-ui-cache/` only)**:
  - `lvgl` `v9.2.2` (commit `7f07a129e8d77f4984fff8e623fd5be18ff42e74`, MIT): SHA-256 `129b4e00e06639fa79d7e8a6cab3c1ecce2445b1a246652ccd34f22e7b17ad6f`
  - `cJSON` `v1.7.18` (commit `acc76239bee01d8e9c858ae2cab296704e52d916`, MIT): SHA-256 `3aa806844a03442c00769b83e99970be70fbef03735ff898f4811dd03b9f5ee5`
  - `NotoSansCJKsc-Regular.otf` `Sans2.004` (commit `523d033d6cb47f4a80c58a35753646f5c3608a78`, OFL-1.1): SHA-256 `2c76254f6fc379fddfce0a7e84fb5385bb135d3e399294f6eeb6680d0365b74b`
- **Class A/B Installer Initramfs External Pins (`pins/installer.lock.toml`, zero binaries in Git; Ubuntu `noble` arm64 `.deb`s, `ipsw` `v3.1.763`, `avbtool` `1.3.0`, and `xiaomipad-8pro-mainline` `v1.6.7` boot zip SHA-256 digests populated; remaining compiled/extracted binary hashes filled on Linux build host)**:
  - `xiaomipad-8pro-mainline` Linux `7.4` (`ref = v1.6.7`, commit `804841bd64b24bd43413d79a8b53fa06c73eb6ca`, `piano-ubuntu-v1.6.7-boot.zip` SHA-256 `1e14b0afbe35e693fcd7921c4de5e1f63a5232c2b692fc7fbe182a1931a9d679`): `Image`, `boot/piano-boot.dtb`, `linux-headers-7.4-piano.tar.zst`, `piano-thp`, `socinfo.ko`
  - `linux-apfs/linux-apfs-rw` (commit `9b5630a00531b96db73a3fee9dcae1011ed24ff6`, `apfs.ko`) & `linux-apfs/apfsprogs` (commit `b9c4cb404f88ffab6c4f260bbab29a8fb4784907`, `mkfs.apfs`, `apfsck`)
  - Native `linux/arm64` ELF/Python tools: `blacktop/ipsw` (`v3.1.763`, SHA-256 `86565e70f600e0dd198ef7249896cf114259f2e6b8267f406356ec96fdd2124d`), `lzfse` (commit `e634ca58b4821d9f3d560cdc6df5dec02ffc93fd`), `avbtool.py` (`1.3.0`, SHA-256 `e5a664a38db623da00f080219bc0ee60a640a9dc4a872803616fae4938ac749b`)
  - Ubuntu `24.04` (`noble`, `arm64`) `.deb`s (all 15 SHA-256 digests pinned): `busybox-static`, `gdisk`, `e2fsprogs`, `dosfstools`, `util-linux`, `device-tree-compiler`, `wpasupplicant`, `zstd`, `tar`, `cpio`, `ca-certificates`, `python3.12-minimal`, `libpython3.12-minimal`, `libpython3.12-stdlib`, `python3-cryptography`

#### Updated & Added Source Files (`oss_audit_source_changes`, Class A, `committed`)
| Path | Old SHA-256 | New SHA-256 | Source | Class | Status |
|---|---|---|---|---|---|
| `.agents/skills/piano-linux-build/SKILL.md` | `8585c7bb30b475476b08c0fb36dc27f9d4ca21633f8ee3c166d82998fcc3896d` | `7fcedfdff7977b29a6d75303e1839febc1a3f92dda4080fbf1abc0fcfd20f9f8` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `.github/workflows/build-artifacts.yml` | `a4ede25ee0008d6bb18e5db686987c7ad1f682cd706181b07bacd0728105e1f6` | `f9d6419cf42d79a4659a9a384682876cb21f59221c80fe8a4a03b8e8c7972338` | `first-party Linux bootstrap & CI artifact pipeline` | A | committed |
| `.github/workflows/build-container.yml` | `null` (new) | `2ba237de218a06066c1b6f1fb1290488fb5195ccc5606fb6b193bf9924bbdbc4` | `first-party Linux bootstrap & CI artifact pipeline` | A | committed |
| `.github/workflows/build-installer.yml` | `null` (new) | `6f9f65467aec3fa08e8cf8ed9009224556add03a407e94825f1527c5dcbf09e4` | `installer_img_feasibility` | A | committed |
| `AGENTS.md` | `e413b908f3e41983254e8817c244c14a661e8e3752d502a51b5e3e85de99eef0` | `2b97b16c6d83ba8732a1d95c734f182a1c111ce4d8dea563f1acf37174f585d9` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `ARCHITECTURE.md` | `ad4d38084990bed9f4b9e388d6242ab40de7aaeb928f0d8f7caf058cf6aba2fd` | `ec25cb521022cfcd6b0090af93b4e1b35671d58338c6f9e39513e3151214a1a9` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `CLAUDE.md` | `75089cbe47759eb35cc730db7adf9c7c4385ff8b1a60b8a429f8f547d735d39f` | `c83fdb02f0fb9c4de0bed9ea5d35ec72be2893cbf5d0ff816db9c500c6deadc3` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `README.md` | `ccb81f5be72408b49e3fc841df0b73fe07c686785e68e1b031a47356ccecbf46` | `f1fe0da10ec9005da956b9ac0ebe5226d25ee0f295dacbde3ab4b5021c60a0c6` | `feat/linux-build-and-ci` | A | committed |
| `boot/installer/device` | `null` (new) | `d6e1bc0d6a7655f8a5025a7e7ea653c1841f4bc3a7ee1367ff73c8e30313db8a` | `installer_img_feasibility` | A | committed |
| `boot/installer/extract-stock.py` | `null` (new) | `3b333575573a9fe9d7811f6b19c0e34c20c268f6ee8a5603d8db67c28f4fac72` | `installer_img_feasibility` | A | committed |
| `boot/installer/init` | `null` (new) | `47cecb85be6695c85177f677c370390be84850c5609923fa15675154956361f3` | `installer_img_feasibility` | A | committed |
| `boot/installer/piano-net` | `null` (new) | `8e1efeaac73675e4c6fab21ffc3b47f1fd78c3e8a00a9099a4a3735c7f595507` | `installer_img_feasibility` | A | committed |
| `boot/installer/piano-self-image` | `null` (new) | `919a46a929a0cc4734e2569cf8326e5b4da8c9d184bacdf0eeb1d58d081c9ed1` | `installer_img_feasibility` | A | committed |
| `boot/installer/server` | `null` (new) | `80cf20e63446c17fadab6729c90cef35f877b429cdd1e0471dad4a46db70a207` | `installer_img_feasibility` | A | committed |
| `boot/installer/ui/README.md` | `null` (new) | `040cf03383990b1074c0186686488fe649fd5417f66111f8e2a0e3a6dc988564` | `installer_img_feasibility` | A | committed |
| `boot/installer/ui/build` | `null` (new) | `d1cd285cde593f617e9f1d2fb9ffb58ca3e5d21e017442e4ab80fbc86899bcf9` | `installer_img_feasibility` | A | committed |
| `boot/installer/ui/lv_conf.h` | `null` (new) | `7c857db361e85d2b2912fb4da8015bb55610d4ff56672ffbbb3f7c8681bb31c4` | `installer_img_feasibility` | A | committed |
| `boot/installer/ui/main.c` | `null` (new) | `4a84a5a90fcd98187aef613af2ed6b7667f364459cdaacea13b2874add114366` | `installer_img_feasibility` | A | committed |
| `boot/installer/ui/ui.c` | `null` (new) | `426109ed7bbba7eca0187faee0e8de7240fcce82aed0d1cae849d128938295f7` | `installer_img_feasibility` | A | committed |
| `boot/installer/ui/ui.h` | `null` (new) | `b215b8e43105b80521695507c80a974cccffc0936dc7dab7ae5f492951472bc4` | `installer_img_feasibility` | A | committed |
| `configs/k27-adt.toml` | `cdeb5fe6caadffcd42a0ee710e2db2c233d7916cf4d07aab3f0c5ed9dce2ba56` | `fddbcf3ee36b2f66e081f1a6aa12f510348aaf8b4e911cbe72c642ad739661e8` | `public-main` | A | committed |
| `configs/k27-identity/piano.toml` | `7c6d6cb4ab167ceb6d0712145e792369a4b25f45dd73df640ecb0d493c01eff5` | `e509567b175fb197ee39d6c531bcf31f1791b2edfeb3d4dbb0bda00e7f7c5f46` | `public-main` | A | committed |
| `configs/k27-native-kexts.txt` | `5a17f5c71392d1502cd785a48fdb92636a2ccf7330915279a2c7ab154108d641` | `57c240feb6ff80f7cfa2ac94f376d4c67226990d6ba5bbba3a8266c5c4dfc1a0` | `installer_img_feasibility` | A | committed |
| `configs/k273-adt.toml` | `ba52631d8cc4551cfbdbbcc477516056e7a76de8e98c113231cdf2de4939aea8` | `b57def0545f08b243a7d3c86574c518ac2f68c45d6563c7855c0a380c3804939` | `installer_img_feasibility` | A | committed |
| `configs/profiles/piano-120hz-v2.toml` | `31c2021001df13894cdd57148b93c0aa9431c3fdf1867962d0111d7f819ba3ab` | `d2f0c8dffdb5f840439103989eb6bebeff04698f10cad3e41e081a6f08ab1db2` | `installer_img_feasibility` | A | committed |
| `configs/unixnu.lock` | `904849b6a9fe1306e4605502ff5f339531029538c15130f8f483435fabc8657d` | `8da524912699baa42eb87964687f2830d4f4bbfa89eed611bbd3afbb5916efe1` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `configs/userland.toml` | `e642f23710b1b47173b337dbbb1689101f7ab8dacd2a47d20587c88fcf8d9300` | `ec32f08cca9d28d23829fe765e2c63194e5a0c8e1e25772f8d3e21e7c170e192` | `public-main` | A | committed |
| `container/Containerfile` | `null` (new) | `1fcc03fc94c46c48dedf4fb47a3eda8cd4c76ee1ebca29afde395a14f202d80c` | `first-party Linux bootstrap & CI artifact pipeline` | A | committed |
| `docs/BUILD-GUIDE.md` | `0d1db20fc73fd7834bf7245e559911e99c1699d6b8b008889f81b5565b73e068` | `018ebd6f3feef14683e2d852f875677cbf9691116f8296a5c5acad9831709178` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `docs/archive/firmware/cover-keyboard-backlight.md` | `null` (new) | `a0f3917f1156e0cc849df1e3e9fc51b2d7f2310d872ccdc41958712c64264d43` | `public-main` | A | committed |
| `docs/archive/legacy/README-workspace.md` | `fc724671c1f34abbf8b071e8297f0839704374109fa804708b65bf90ecf72a7b` | `b846eba3e1a54687ae2e7ffe1845829a7bf24d18c644994c1a53e0bc96f4323c` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `docs/archive/usb-host-hdmi/SAFETY-ROLLBACK-PROTOCOL.md` | `402af94a587be95fe9ba00786ef7cf57be8d40e5d0aa2f2509e42bdf27231e88` | `df67d6f106c17341681e79a4efe94efbd1e1b114f91dad5aeee2cf9df147d10b` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `docs/kb/current-state.md` | `36f147ee2ba150c79f1f860c429504e79b1c011b5f8bd8dac5992225d4b12c57` | `6fca46dc9d6398a7a76aa3fb47917c5fe8bf179a60516aebecf579f25d3a42e6` | `installer_img_feasibility` | A | committed |
| `docs/kb/issues.json` | `f044b777893f2a958da99070dc851d7728479fdf56901f5ca3c298a1810691c6` | `b4612eab4d13f75ed264a5c46ab269bf3f13c86f33fa96a835c1b614b2615926` | `public-main` | A | committed |
| `docs/kb/runbooks/installer-img.md` | `null` (new) | `32d71134cbc351b0214e5d198982ac3f34af8d93d8907cf341f8e196b11c82d4` | `installer_img_feasibility` | A | committed |
| `docs/kb/runbooks/linux-clean-room-build.md` | `1b053571996de21f765fa884d4cad1aa07acc5222bb1a7056206724a2dfa4e86` | `6d843517e49c0f1a803160d53e878caf72c7bc12fa6cb0fa2dbf5e5a2fcb6aa7` | `public-main` | A | committed |
| `docs/kb/runbooks/memory-diagnostics.md` | `null` (new) | `4fe3e70428bfb4d01e4088a7f9f1a85a853dfe7ce0a126cf483cb0a7e433c0ee` | `public-main` | A | committed |
| `docs/kb/v0.7.1-20261223/issues/build/BUILD-003-pure-linux-zero-mac-install-chain-and-legacy-cleanup.md` | `null` (new) | `b7d2e81dd52555023209d5887caaad5bc6204f423d8212ddac81249a6b9f3b37` | `public-main` | A | committed |
| `docs/plans/installer-img-feasibility-and-plan.md` | `null` (new) | `9bebdbae1a63774c8358a9474b79c013db6e640e564314c140861211d3ee464a` | `installer_img_feasibility` | A | committed |
| `docs/zh-CN/build-and-install.md` | `28b3ce38f95a5f90c98434b4e06bc66a3fb343d50a0c72ec8eb9d2d2d2a2f3d1` | `4867b6c1bed136ea9eeecdc04c6b03209b126add2b33214bc8aa525f98b2bc03` | `feat/linux-build-and-ci` | A | committed |
| `docs/zh-CN/install.md` | `ba1379fdde27fe932fec3758a10567e1c9d8e4ea37772eda417bccfea4635e07` | `ffd9ecbb890e61d172ce63c489498d8e96eefa867e8b8d9107fccdd613db7e0d` | `public-main` | A | committed |
| `drivers/NativeGopDisplay/tests/gop_host.cpp` | `cf9a5187b22638b1ac04c54c414a4a0a30c24cb2b66bb2f1fb73689c493d3ed4` | `fe1af4c50f896b6a05055df6b23e63b2a4725098c3d37fa3668f4137e2c94416` | `public-main` | A | committed |
| `drivers/NativeUfs/NativeUfs.cpp` | `6d187192e325eda5d986969ca7b2685cae13fa3b272741f4430fef9e99f039d7` | `657b924b51e702fb03b7de6c569c98d93a84fa911214df29d317be5744e4dd0a` | `installer_img_feasibility` | A | committed |
| `drivers/NativeUfs/RootLayout.h` | `5e5e8b304cd6dbc46c3b7e582cc9f7f668efe153272829fd8828538b4e9b1264` | `b541b1fd45d76cc68e6c20b0aebc45f1004105beed4dfd096e0cd8e289398fa2` | `installer_img_feasibility` | A | committed |
| `drivers/NativeUfs/RootPublication.h` | `3c289b44f4d7c082b3f214eda2d4225f53860dd007f4a89402bdc910f268aeda` | `a25f124f09efffdab4c13ea2859ec65abe3b31db9db0ee88c80da350289019bd` | `installer_img_feasibility` | A | committed |
| `drivers/NativeUfs/tests/run-tests.sh` | `5a92b956f3f6ae6c8f2a142b34f9edf7f7af5d2628e1e62475e8b47a0d684f8d` | `bdf689e88b4817789b78bf275e43ab0aa14f7683b5030e685785078474adffd5` | `installer_img_feasibility` | A | committed |
| `drivers/PianoA830/adreno830/Adreno830Start.cpp` | `bb088e98f943d27d8b3748620db44713490782261b90949616fbc9f55dc1a9d1` | `36d57224d31504b2237482e553736dd69a52adda99f9798a75b95b8b6066a7f2` | `installer_img_feasibility` | A | committed |
| `drivers/PianoA830/adreno830/NativeAdrenoFirmware.cpp` | `0a2c553465d6fa093aaf0b58c32c9006b7b88fbcb56cd2d41c24f9b693856293` | `388abeb47924da0485f8f7f167416cdfc5b369b5e1feeb8ac6b250b3a5995476` | `installer_img_feasibility` | A | committed |
| `drivers/PianoA830/adreno830/NativeAdrenoFirmware.h` | `ca6d66abb8819c92640ccc021f0f4cae15a4ffcffcef7594dfd11a6913b3f9a1` | `3fe48e6db18eec8969ff91413b71b325524ca8168581b028b12d6ef58c89e883` | `installer_img_feasibility` | A | committed |
| `drivers/PianoA830/adreno830/NativeAdrenoFirmwareDefaults.cpp` | `651439f6eba9e5d5011195498a7a5faad7ae945226b5f92529e2166f72e17a86` | `7a8f6ab5885be028e96015ec49d1e8934e6c0b3221bb5840e4ffc7b3b8170a66` | `installer_img_feasibility` | A | committed |
| `drivers/PianoA830/adreno830/NativeAdrenoMapLines.h` | `f90da3ce59a050abf637fbdac469f7d7f3dfbc7630c34d0baad94885a6474e56` | `529b0a90733be7ff04e52d497e7588dfc717fcdd3727d7382b0bce029e8c962a` | `public-main` | A | committed |
| `drivers/PianoA830/adreno830/NativeAdrenoMemory.cpp` | `55ede4e995533934792b637c25202f2b2150624e7242af78345a456be9a3f2f2` | `2ecfd888c044a28351314a11ad7ed34a574f3967753d71961d8174908fd1f74a` | `public-main` | A | committed |
| `drivers/PianoA830/adreno830/NativeAdrenoPagedLine.h` | `42aeb5424750e3284b4ec774c23a1c4af7cc4a9c50b9617c74b60d398fd76869` | `2b3cbbba4369250bded8dfc4ee5a3acc51dd3fad75cd05ae3fd097b87cc5eb61` | `public-main` | A | committed |
| `drivers/PianoA830/adreno830/NativeAdrenoPublish.cpp` | `502958ec766a9b565091537f08cad9bd1f0426df050c4b0a37454dd9788ba394` | `1d4d9fc9fb299cd3de2d8dfb317eb1fbb5f4735d59d6ef8d47c3bce0f37edec3` | `public-main` | A | committed |
| `drivers/PianoA830/adreno830/NativeAdrenoUserClient.cpp` | `a4c97f6fd0f1e6a099c2dd616a85522411caf49ab0a7f0f11eed925aa3c99b31` | `d791dccfae54143c93e6aa7789db5ecca9c8422860dd002898ade3e8424b37a0` | `public-main` | A | committed |
| `drivers/PianoA830/adreno830/NativeAdrenoUserClient.h` | `b2616fd7766ee3ea2a342038d59e0f0043ded1b1cbb6ed173b8159f97a7e94ff` | `b79a37aed76094cfeb044379a264ca6f0ffa352f7a77d4dec4cc889a494a90ec` | `public-main` | A | committed |
| `drivers/PianoA830/adreno830/NativeAdrenoVm.cpp` | `53a93297282c07dd16853e721bdad3942cb22cfe700e00323a4294aeaba0b458` | `2f922e71d4b2e5f0c3bd58777535fbdf7b0a0df98e7fe0ba01260ae3c07b90f0` | `public-main` | A | committed |
| `drivers/PianoA830/adreno830/NativeAdrenoVm.h` | `ead18060b91dc840d8abd2744e03f17c3f6b6f7c49082f3b2681ec15e9ba8e09` | `8d8ddd7c94c7f748a8e61e452007dda2affe567dae99aeb32bab00c424a3c03b` | `public-main` | A | committed |
| `drivers/PianoA830/adreno830/tests/run-host-tests.py` | `c3a61b1db374e7a555e2ab5a0a147f3d5171e38e139faabd7f0e1a5bac3e118f` | `12eb14e140a1e3669e61f4bf00ad46e6f61fd2d3ebdd1be53a15af4f48a29153` | `public-main` | A | committed |
| `drivers/PianoA830/adreno830/tests/test_pagedvm.cpp` | `ad910da0250d9e3fc1e586908a3c41f3b9374cdbbde10994bee04ca707f44047` | `f45558a5b04a91bb59320395de77c7a3d32f54aa0765a298d4890d1e11802f09` | `public-main` | A | committed |
| `drivers/PianoA830/adreno830/tests/test_userclient.cpp` | `70d6b9999d7a27daf59ce2cd7b6ae9760a0780e73234d676c32b8e0614ecf041` | `d9e1f802e7d675bd6dd3c7a32e610242d7aa4a592981e0d78727c69689a39409` | `public-main` | A | committed |
| `drivers/PianoA830/adreno830/tests/test_vm_paged2m.cpp` | `5d2a75e1a54d026ae7a2e7cd8d0ce2fa2eb2e52066bfbc7084430dc552bd34cf` | `0c00c7e3fdab3167962ef5928f67f98176f3a06ef909710cea90920eff9778d9` | `public-main` | A | committed |
| `drivers/PianoA830/board/PianoA830.cpp` | `611290d34fc8c098b78de14de5e3584115a6a9fb9529ff233e6d0d5b6aa95f58` | `1350c10da214eeef41e9991829beae181b44b7eab46ec99f04b544ca57904b97` | `public-main` | A | committed |
| `drivers/PianoA830/board/PianoA830Board.cpp` | `418585b78742debebf9541635222692617fe7df0700df27170e9322aa418dfb1` | `b16d900aaacf35e0a87e009bf44c93d260777d8979f357bbf729a5dddcc16db4` | `installer_img_feasibility` | A | committed |
| `drivers/PianoA830/board/piano-gpu-firmware.json` | `9c615b8871b675c69bcd16ccb44b9b9c23f6fca436a7f6ac99b5aa69ef791362` | `1bdcae0fb196978518258bb9f787d11b05502a1fcaeed7288ee1f37ed5d94612` | `installer_img_feasibility` | A | committed |
| `drivers/PianoA830/board/tests/test_gpu_qualification_top.cpp` | `ae8c3bac650e3e681e94429a7989669736dd79e21c6e89d434fa01d426fd4381` | `e3731c4444a83ceba271adc0adfe14e930351fa7724bde532ac64665a9deaafc` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `drivers/PianoA830/kits/ArmSmmu4K/ArmSmmu4KPaged.c` | `53092e697657a1ac46a1ecf6773a03d6626377d90c1c259c65d35bc3dd9f5903` | `74c049ca58ce5789328ff367c3e3aa6986b8a69ca80b83743c62b6f5117ee49d` | `public-main` | A | committed |
| `drivers/PianoA830/kits/ArmSmmu4K/ArmSmmu4KPaged.h` | `465cbb77b85694b9a21c9379a25a09d9003f7e843c5767e8cb5b80a78c66197e` | `a94f9903a8f82cd6dea5ff479365d3792a612304896aa7c77381ced8d6b3340f` | `public-main` | A | committed |
| `drivers/PianoAudio/AudioBoard.cpp` | `af0cd771b11ace51b7da1dcc2a2c8afffdbd676718220fbdc53718b2f4cd4cbe` | `a732c993800043a3a12ec0d2958dea9d75d0398b6c37dbba0e9cf99bb32123fb` | `installer_img_feasibility` | A | committed |
| `drivers/PianoAudio/AudioPreset.h` | `ae8b09ee180a1db313e9adde3e2afea4224b155c8f419dde5fd2a66bd6870ec5` | `aca2c3a04b1cead6015bf75ed4698cf7d2e0576c99ed97aaada80bb89601cae3` | `installer_img_feasibility` | A | committed |
| `drivers/PianoCamera/PianoCamera.cpp` | `ca62978512bd7c9ec8c7383ab3e16a529c84866c4b6e7b32cbdc3f5c2cea756f` | `a4606bde7c2a0d37200d535e826b35bcef63bfeb6b49209cca354dbb1b2dc988` | `public-main` | A | committed |
| `drivers/PianoDpu/tests/dpu_cursor_yield_host.cpp` | `ea99a94e962487e4a028619166ffd7a184eb80b85a7b557fc08285496f8f0c6b` | `018e2ba65301c41d7d77fd45d86e10af57fcc09d2b9f6edaafb688c0f884dbaa` | `installer_img_feasibility` | A | committed |
| `drivers/PianoKeyboard/PianoKeyboard.cpp` | `d8aad954fdb1c73f50111619e9d299221f880613fbf3e8af1e0d81ba9d2ff23e` | `f267548546d41bb008612a94f0af4bb8e09123b6810f2727f9db5dee234eaa00` | `installer_img_feasibility` | A | committed |
| `drivers/PianoKeyboard/tests/keyboard_host.cpp` | `41237f2a6394190a034cc69585ef1060dd2ced90ac1f59b7d71896c341949e58` | `d30f970e08eaabebd491c5df9a05ff2d26482ccb19a32f399f508d008bb00f9d` | `installer_img_feasibility` | A | committed |
| `drivers/PianoSensors/PianoSensors.cpp` | `be1f1e7c47d73bca620bed9f77f073a460984fed32afd72f0b705e5aa2dee9e6` | `a77e6dd31e1124f9d9f9939b45e6a5f7f8a83edb11f3c3d7c265110d43c9cffc` | `installer_img_feasibility` | A | committed |
| `drivers/PianoSensors/SensorsLoad.h` | `8e75402822846c38095cd2a6c216358f74757fe3270aa213b167ecf76b58be51` | `888d6edffa2d60503807de07df12321bbaec989dbb00e5047977c159de9f37d8` | `installer_img_feasibility` | A | committed |
| `drivers/PianoThermal/thermald/ThermalNotifyMap.h` | `null` (new) | `ffffb11fb141881438cc2fb1e1afb2304a24548da35ec9e8d7894f0b456b3f97` | `public-main` | A | committed |
| `drivers/PianoThermal/thermald/org.piano.thermald.plist` | `null` (new) | `6b20e740000312cb4d1f578c1f44e333c27df4100f74d8854c2131a006ba9d62` | `public-main` | A | committed |
| `drivers/PianoThermal/thermald/piano-thermald.c` | `null` (new) | `8670417b7a14587ca09d9b5626b2b10ef816f30ec4f7b99ec88bdea47763464c` | `public-main` | A | committed |
| `drivers/PianoTouch/PianoTouch.cpp` | `8eb6e60673e5fcfeb4954a9891402b82b5b6830da009419b2130d1f42047c0b4` | `53ef2c70c531853813f10322615c6e88191ce4bb907087c9945c13d65e275e9c` | `installer_img_feasibility` | A | committed |
| `drivers/PianoTouch/TouchMatrix.h` | `ac9d683b8ffee0f3981fc1e9e38bfe5ce73de0af7b203cd09d08c45a20eff75f` | `8933d4850df4e8b4ebadfe672f284545eff6d519e6d32a626fa04d1f435d3eaf` | `installer_img_feasibility` | A | committed |
| `drivers/PianoTouch/tests/touch_host.cpp` | `d69f3de0ea8f0baa186e7ed81733b175d4c97934d851123b9af972c81097aad0` | `069925bcdabc441930620dce3b6864fa86301bf391d122576497f491776735c9` | `installer_img_feasibility` | A | committed |
| `drivers/PianoTouch/tests/touch_mt_host.cpp` | `6b9bb9afa51975289553a6ac2802d21575267a2b787b7df3f45ac2b9d7d64eeb` | `3326248e86361db7d310413f0d6212de3c98e17b1547a4354a059ab5e562ce3a` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `drivers/PianoTouch/tests/touch_native_host.cpp` | `51ee8165cb596a96250da71f078b03a9bc35d98b2857ca50668c89820f82724b` | `f82095feaccd33044431c98d57284b7ea2982cf1ad9ae815e45823a7e98ab502` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `drivers/common/PianoFirmware.cpp` | `c09add0f4869c07c596520ef6e984913e1d85b45f9be948d9f9dccd553b0e4be` | `be471e30a06dfbc46826807dd108588e984dbbe0c0e363426b6a3168e6c54d27` | `installer_img_feasibility` | A | committed |
| `drivers/common/PianoFirmwareCore.c` | `ae8a09023d3bfe6eabef89a4bec4c99f53af6f162ac31cc8a7c9351cd9ac4ddb` | `5c1b6bb07ffb9effb1e6d956f22969cd8585bed6a13d043520472d66dfcfe4ea` | `installer_img_feasibility` | A | committed |
| `drivers/common/PianoFirmwareCore.h` | `c56b8ea6b8246617d0f5ba722ac9e69739a7bfe326c8cdbdca2dfda272da6da9` | `ed65cb68090b94fdbbeb85e4efcf55a12d55bd3b633638d1f857b5d2c2de038f` | `installer_img_feasibility` | A | committed |
| `drivers/common/tests/run-firmware-tests.py` | `ba6b4e86e178c45a59136ce36f680e386758bbd962793398edd402b705891256` | `3b7fdad556ba753ba078fab7200ce5842b86bd884f169939a140817fa84ff7cf` | `installer_img_feasibility` | A | committed |
| `drivers/include/PianoEspFind.h` | `null` (new) | `b81a603c174a45ca113a3271a6771ad335fc14e92b328c2a016f58466fb5cdbf` | `installer_img_feasibility` | A | committed |
| `drivers/include/PianoFirmware.h` | `3c9a12fad9bcb0cbb89301309beb445743ec55146b4c0678dd279a88924c7cd1` | `f6bdfd3d739472197cf07c2b88eeb5f4cdfd9fa6a7be47a13c7305e074682bb3` | `installer_img_feasibility` | A | committed |
| `drivers/include/tests/run.sh` | `e39959c971b98a725e796615eedfe23dc45e4c92ef88d465dc520029725d87c0` | `e39959c971b98a725e796615eedfe23dc45e4c92ef88d465dc520029725d87c0` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `firmware/patches/0003-pianoPkg-bds-unixnu-skip-esp-loader.patch` | `null` (new) | `5ad5f93b0fcb1b6685440df5997493c2cbd6b4ac34197a4feafa70cf53496800` | `public-main` | A | committed |
| `firmware/patches/darwinboot/0004-DarwinBoot-window-up-to-21-GiB.patch` | `6b5cd2423306983baa0212734b240af16a8c8faea552cdac9caeb88194dc3b68` | `8d030cbcc3b2468588e3aed079442b3b4c44e8ad15b153142f9dfa624002288f` | `public-main` | A | committed |
| `firmware/patches/darwinboot/0005-DarwinBoot-22g-excluded-and-region0-outside-adoption.patch` | `82f35e8a3f14d63a278e5a5e461cebd97c2592f7071a5923355d5f4e1f9bdbba` | `74a7bb0ecea73485b198167b716e18633625f8c361eea4cee86fc7b3c65d804d` | `public-main` | A | committed |
| `firmware/patches/optional/mu-silicium-v6.2/0010-pianoPkg-coverkbd-backlight-v6.2.patch` | `null` (new) | `f293431c09395a3db94e68f96fcd0f8eff14b529e6aae288907a04b8487419d0` | `public-main` | A | committed |
| `firmware/patches/unixnu/0002-devicetree-owned-memory-up-to-13-GiB.patch` | `1b8e50da63aaa94b8eafe7ba8ae691b7f49fcdf3a1c5ac9fa26cf1370b6a476e` | `455e4571edeb6b238fd75b5febbd10474dc5d5a181a047066b938612f9205bb0` | `public-main` | A | committed |
| `k27/patches/k27-tree/0003-build-k27-piano-linux-toolchain-and-optional-kdk.patch` | `null` (new) | `9a9cbac2cf9ca3d5fc4be730c80de48311380c793a5e7c220c19d70ffefbe591` | `first-party Linux bootstrap & CI artifact pipeline` | A | committed |
| `k27/patches/k27/0078-k27-macos-gpu-bundles-sandbox-map.patch` | `2eebe3466651a50c9e553a5bec2af366371d937c2ea843d196c52aa40bd2ad90` | `ed61214c492d89a30befed9fe0eb07c631de5a748b8672efa7cb3294b0bd5523` | `public-main` | A | committed |
| `k27/patches/k27/0079-k27-mockfs-small-typenum.patch` | `null` (new) | `fa450e5ab6d8231afc35bd7fd4129df2a197959ae3176763ce676ecd3f518131` | `public-main` | A | committed |
| `k27/patches/k27/0080-k27-work-interval-instance-ops-6-7-8-succeed-without-a-performance-controller.patch` | `null` (new) | `d8ccb4cf5e490f10dae1bc097597ac254f81fcc88470f6d10495d65ccd06e031` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `k27/patches/k27/0081-k27-user-armable-pmic-sdam-restart-reason-with-the-spmi-windows-mapped-once.patch` | `null` (new) | `0bd146b3be11e6a5a7a9ec294731dd6e40a4fca4ec37a4f13cbd7f679eb14aec` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `k27/patches/k273-kc/0001-kc-the-27.3-mac17j-collection-as-the-base.patch` | `e93b43c33e8a8000ed23d2b2aaa6c9840d0527d628a0d0a53288d53d64710378` | `c93568ae0d7765af55422aa68dc6c3df27d7e3dfab1f94d5a3de7e863b8cae0d` | `public-main` | A | committed |
| `k27/patches/k273/0002-k27-single-volume-pianosystem.patch` | `null` (new) | `de900e62c89ef9222d25e503542b77068fe21cb9fe40d0a4a2c14510783389d4` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `k27/patches/k273/0003-necp-evaluate-SIGNING_IDENTIFIER-independently-of-APP_ID.patch` | `null` (new) | `5cca312f2defe36721b20b545539a095023c7dc4e63f457acb2e0ec65d872595` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `k27/patches/k273/0004-k273-pipe2-retval-abi.patch` | `null` (new) | `570cd5fc9f441a555fa48f544f75bd684ddcc242ce11a286d10e5d502422a654` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `k27/patches/k273/0005-k273-pipe2-clofork.patch` | `null` (new) | `bc3f39432c2b8fee685bee2b8644d8a7f37fe64c66ca7f002aea44f0fb5f9275` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `k27/patches/k273/0006-bsd-complete-darwin26-clofork-and-at-syscall-semantics.patch` | `null` (new) | `99153c045c0724b00a369dde1d82406f3ea80009196f97129f5f8a7033c3e810` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `k27/patches/k273/0007-vfs-enable-CONFIG_VOLFS-and-traverse-union-mounts-in-volfs.patch` | `null` (new) | `d46f6faba61885b1463fb701e8ff3ca06f59726e1163194dfcbcd7a780d1f3d6` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `k27/patches/k273/0011-bsd-vm-code-signing-text-fixups-from-chosen.patch` | `null` (new) | `bc09801c371145bb15d9f76d860e07c1368319bb464fc3663bbb11cee9a69fad` | `public-main` | A | committed |
| `k27/patches/k273/0012-bsd-sandbox-sysctlbyname-vmm-rebind-and-pagesize-read.patch` | `null` (new) | `8ab518ecacff15376fbe7b2d8146c35535eccd70f935bc488ec62102da578279` | `public-main` | A | committed |
| `k27/patches/k273/0013-arm64-oryon-ssbs-isar0-ccidx-inner-shareable-pipt-wc-and-idle-pop.patch` | `null` (new) | `79f40c09888341f81948c7dd1e48d4544149d147e1995000fb1883aa702d5f90` | `public-main` | A | committed |
| `k27/patches/k273/0014-sched-amp-fast-spill-ecore-stickiness-and-ui-critical-tg.patch` | `null` (new) | `c03a3bcd40e43e9e9e1a9b162661456cb07aac6c9a2b68f5ed5cc32719b14a84` | `public-main` | A | committed |
| `k27/patches/k273/0015-arm64-piano-cpuidle-quick-return-wfi-and-residency-gate.patch` | `null` (new) | `e807588e389ad6f035442224c15b0a33c3b1aa5a5ce3ebcd7f242173a4910dad` | `public-main` | A | committed |
| `k27/patches/k273/0016-config-strip-dev-assertions-and-ubsan-codegen-keep-abi.patch` | `null` (new) | `0072f44b639a061df2c7ca9ada7418f958270b815c7cecc3e0244062ee4ce720` | `public-main` | A | committed |
| `k27/patches/k273/0017-arm64-sched-ecore-affinity-ssbs-toggle-and-el0-timebase-fast-trap.patch` | `null` (new) | `54fc5aa507aae42236e8f5a2bd8d77a14f63e5c89fa33ebe4170e6dd1fc299af` | `public-main` | A | committed |
| `k27/patches/k273/0018-vm-4k-free-page-and-compressor-reserve-parity.patch` | `null` (new) | `d4b075f14e8e806b1fbe74a9390ea58438d756989d2ab3bd9374466b154bbcc3` | `public-main` | A | committed |
| `k27/patches/k273/0019-vm-share-authenticated-cache-mappings-fixed-pac.patch` | `c95fb4fd3f0b8778befad1df490960502e2a7521388d563d6ca953405c364c95` | `cf8af12a6b250a51fa52f3717a6e3d8f8a6471551f9525c02d631e9a76ce394b` | `public-main` | A | committed |
| `k27/patches/k273/0020-vm-desktop-sizing-and-kva-bounded-compressor.patch` | `8a60e7039880c601d902af8a37d20655e9e748a505e84683195f184764ac962c` | `d5d540e0b90171846933f535efdeb29d06482d3c366ec2d5294c905be5588855` | `public-main` | A | committed |
| `k27/patches/k273/0021-vm-adopt-outside-dram-and-excluded-region1-holes.patch` | `bfffae805c8ec4ee7c3a3301248c137d54cf5320537d29ae33698ba7f6ef4e92` | `502d99a6746257f128e53b1e07d00de056785413298fdfd1e01a64b630dd511a` | `public-main` | A | committed |
| `k27/patches/k273/README.md` | `cf69999c2df8e527da7553f0f074acd0a80e00a1b5f8c5d6d3e51f0d672f158d` | `e99eb4cf2aad4506c749a43780fb9689c1b55afeba784cc3fe8e211d9c496460` | `installer_img_feasibility` | A | committed |
| `k27/patches/platform/0001-armdt-exclude-options.patch` | `null` (new) | `e4e011d9b7eeb9916e25bbd7d1e53ef1ef236575fb769bd49fbfaf3b583395d2` | `public-main` | A | committed |
| `metal-v2/MESA-PIN.md` | `9975e062aaeda1ac647bbe058853b35de67c2759e208fdb2a9b9f8e4f1d6fa85` | `af566bd6f4bb622df622b51877ed0343d196607981937344fc09422f3b12df82` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `metal-v2/bin/darwin-a830-cc` | `5e73a26f4f345d57146757c35ec4d9cc189cea2b299e13e3418ddb9e59dbf9cc` | `5953a92c35d498de4d66f7331947327ab87e6428e427516829d8da86580d7272` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `metal-v2/bin/darwin-a830-cxx` | `a9f0dbb83fdf42beefaea87c96e83ac16e04c711647fce1a313330fac835b196` | `1ec777c5c2d406fb457dec141b93d3bd9bb1a6e246283fa5c61e00f11d887897` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `metal-v2/bin/darwin-a830-ld` | `39dfe5f06d56894a69aff09d50f21751ad0b73e8335b466e3c15986a89796196` | `333cddab1f5a508a7821fb611989abb8980725bf01a15383a9bbecd54584d133` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `metal-v2/build-bundle-f1-a830-debian.sh` | `48d6eed930765fd4a6b75db752509956cd4c31c789e7b64344106b94d6944363` | `8226956c95c43b294595b0963978c5168c6470235263195ba19b7ce83f2ef2a6` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `metal-v2/f1-tools/check_bundle_macho.py` | `null` (new) | `5a997d100451c423a78d28377b5d6c9882ec76c30322bd051adfa9ee4ed1c1ac` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `metal-v2/patches/mesa/0001-mesa-85fda3b-darwin-a830-gen8.patch` | `0d684997e653510d6e32d2c436df189f3af1941c27fa65936b152a0094ed72ca` | `433cfec15d466ff035c483a012ac6160e8069001033e29a9d5109ca4f3472080` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `metal-v2/unixnu-nativemetal/linux-busybox/README.md` | `9cc1a560413fc503454b12d7a6297140aa9348e205db5ec8afa42bfab832120c` | `3eb2866d01e9b17c19b721333153a24e4265d1837cfc7e873d4dc0d1cf2a1abd` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `pins/installer-ui.lock.toml` | `null` (new) | `2dfb96eb93e6e5e310bd1750b14999d510cb587ba94e5e64bb0c7d246fef4b86` | `installer_img_feasibility` | A | committed |
| `pins/installer.lock.toml` | `null` (new) | `18b45d56a38788fd8782189eefb09b13b7526391429819aed09942045b851b60` | `installer_img_feasibility` | A | committed |
| `scripts/fetch-pins.py` | `2634fac4c2ca19b26d9184ab93f2c538bdb9bf99c58143ecc9ea565bfe7138d2` | `a84c3b157fc6589f34535d51f733aaf109be4ea1a6ae963a4248a8013fbc20bc` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/adt/adt_extra_ram.py` | `0ffbd797dc59790824d7014d9b59c61a95c08bc36d5ceff61f5f7cc9f0616a02` | `622b70f758ca49efa21b0e2217996cbc3e7b7db20125c178e901d3cdfdd3234c` | `public-main` | A | committed |
| `tooling/adt/check-ram-window.py` | `a5c20753231baf5964766476d1d4525424dc88b68ecf5a3cbb984c8ea5c77bc6` | `552ae61cd4193a805df8f33c711b27710763de3d53285c79732f4a0397e51069` | `public-main` | A | committed |
| `tooling/adt/make-piano-adt.py` | `ecfd952b8ee9345a6936a0dc5a7b83b8f6f69445b65420458d8aaf0af34ede47` | `189f8d5bc218563d3ed0c68b57a91fa988081246fb42a02322ec79bf3463912e` | `installer_img_feasibility` | A | committed |
| `tooling/adt/nvv3.py` | `null` (new) | `c32704c1d7fcb0ff73e4177614878aea475f5f7506f2837c72ec4647de916682` | `public-main` | A | committed |
| `tooling/adt/profile_args.py` | `da05bb241e3c6b278aa83683324fb8829848ef8b06a166665d222bba9f77338b` | `331b9411993076f31562e15183110f5769973d11dea282fdf113813e5df4d4a6` | `installer_img_feasibility` | A | committed |
| `tooling/apfs-tools/README.md` | `null` (new) | `98119b123845f63476a6dccab4d48bbab14b1d632036b6969ca552867e737f27` | `installer_img_feasibility` | A | committed |
| `tooling/apfs-tools/apfs-add-volumes.py` | `null` (new) | `4bd34a3462fc9ca059417d20c1d1a8091c0288500d6cfd1cec11abe634cf5e53` | `installer_img_feasibility` | A | committed |
| `tooling/apfs-tools/build-apfsprogs.sh` | `null` (new) | `3222378995e7c0fced2374dd689dcd428a8aa48a7b2ffe1d5d1dd866e0aaa079` | `installer_img_feasibility` | A | committed |
| `tooling/apfs-tools/build-linux-apfs-rw.sh` | `null` (new) | `a817483a5421a4686b9083bc7a33e70c1ab1459e7085b3eb7e1690e7fd8633c9` | `installer_img_feasibility` | A | committed |
| `tooling/apfs-tools/grow-data-store.py` | `null` (new) | `64d3882a19e8f3fb73617ea7769ccd3c5450eea19b2e4d2efd7a146c0bb3790e` | `installer_img_feasibility` | A | committed |
| `tooling/apfs-tools/patches/apfsprogs/0001-apfsck-weird-compressed-metadata.patch` | `null` (new) | `8b05e52228a5e0dbacd5a3a9771c4b28294aaa4f37a4d156ce7e62b8f1b72072` | `installer_img_feasibility` | A | committed |
| `tooling/apfs-tools/patches/apfsprogs/0002-mkapfs-root-owner.patch` | `null` (new) | `7bd5119e94fda2dc9525a48df9ffa892993d79e2e1406c18cebcf2458b78af50` | `installer_img_feasibility` | A | committed |
| `tooling/apfs-tools/patches/linux-apfs-rw/0001-user-data-block-counters.patch` | `null` (new) | `ee27dd9df90a22920d68b1d94d90465978e4537100561fa0e7f2ff28c95774da` | `installer_img_feasibility` | A | committed |
| `tooling/bootimg/build-ram-images.py` | `43d3023b47acabcb17387dadb297e81c42b134967a84fce911f1cd92709c8f23` | `a6de45cbbe62a675bbddf1e4fa364eea4c244b558667f1725b9903f152765f6c` | `installer_img_feasibility` | A | committed |
| `tooling/camera/extension/PianoCameraExtension.m` | `8e42b2f8d4e387346fc97a5df9af5dff6ad69abd57bd6ebbc0df72d26e8f9158` | `df9360bddf9fa7b82526c895d6be99b73185a0b5af503df3909fcd475e20218c` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/camera/fetch-ubuntu-camera-sources.sh` | `4978ff1ba6aa4027ad5202814de693a7b06e3a6f4f8c8a1d2d93a7170d0c5bcf` | `29b932ad579fadf2e7b915f8e71e0ed41f9241a2446e452e05e987e53f4e785b` | `installer_img_feasibility` | A | committed |
| `tooling/cdsp-npu/build.sh` | `0caf8306af23409f9a32a6768f18b750c806261715b6883e0d58de7315e162b3` | `5fe3e1e1ad917b798f3ea0afda15a7bbcaff75e6b6c827ede1a2fdb74959261f` | `installer_img_feasibility` | A | committed |
| `tooling/ci/build-kexts.sh` | `76c1fce720666d02595ce9595d6de2c9e50648942b7f07df2e718637422181ab` | `05cd38e695966fa00cdfb75b4951b2659abd5a393a92c894436d67d11a7d91ec` | `public-main` | A | committed |
| `tooling/ci/release-assets.sh` | `b1cf008d63a8ae4d3090a4b1a1366c4fa479014413c5d87390f6816dc5e38f4c` | `5d0a09cd98ea934c387901ad850ed162aef6f3cd9b729401d456fc9271323a7d` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/firmware/build-fd.sh` | `5a78111066ad65c760ecc31bdb4022cbce27608f25f0fe0cbb744fef99439f95` | `98d6a7a79fa60a098b990f88d33a5967b36a475dd82165cdd019c00a80b12ddd` | `public-main` | A | committed |
| `tooling/firmware/setup-mu.sh` | `8a06ef04f9a08f2477ca05a30756e87287e73c0d8a7a9b4d876f300610f9dfa3` | `ed0a9738517b2210661007ee4bf4b264aec948bc006c969a0d0372f59b3f73ba` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/installer/__init__.py` | `null` (new) | `ff8f0c90ccc2a4b979abb7a7ae594ffea9b5b36da5ef36c409d65db6492ba8dd` | `installer_img_feasibility` | A | committed |
| `tooling/installer/avbtool.py` | `null` (new) | `64ba8f190a6d382cca7d9e32fb894ef9c61e33769965c410f0c04c8c823cb532` | `installer_img_feasibility` | A | committed |
| `tooling/installer/boot_slot.py` | `null` (new) | `2e572f762eef62f443fd0a1792e6bc86d270cd8148730dc9fc7f9d8e13f68cef` | `installer_img_feasibility` | A | committed |
| `tooling/installer/identity.py` | `null` (new) | `588e391c91ba80f39622d5a445bc0a2e1033c8e25ea9ee9fe18f3b33b2bc3002` | `installer_img_feasibility` | A | committed |
| `tooling/installer/layout.py` | `null` (new) | `2ff53dbddd0fec2c5edf038fa8f5efa684f7f80cadc6d932e580a704ff62a05c` | `installer_img_feasibility` | A | committed |
| `tooling/installer/main.py` | `null` (new) | `c524df516e8f7eb0bd5f3f3ce5b11ce60c08e28ee30b4f4ceb7bfbbaf313dde3` | `installer_img_feasibility` | A | committed |
| `tooling/installer/patch_userland.py` | `null` (new) | `26ec0b52fc4905961e292cb71ddf42ca2b40a64286a1a7632265dfe9e651c45d` | `installer_img_feasibility` | A | committed |
| `tooling/installer/piano-setup` | `null` (new) | `7fd48b2db12121c4c4fbe61db9ca30340bbb8a20a009d318c17ba56fac2c118d` | `installer_img_feasibility` | A | committed |
| `tooling/installer/setup_server.py` | `null` (new) | `0880380aee70cae962ff7a2831a69ed30e9906d90a2afc7c3aaae97700d0ee01` | `installer_img_feasibility` | A | committed |
| `tooling/installer/stage_release.py` | `null` (new) | `465f6fed9f8f49b6ddd9bc07884788b80b09f1f81b68854cc193aa3980e38f26` | `installer_img_feasibility` | A | committed |
| `tooling/installer/tablet.py` | `null` (new) | `2b75048b1ecc49aa54747e21b479b084d1ad6821dd7a407d95edaafa0fbda5be` | `installer_img_feasibility` | A | committed |
| `tooling/installer/transport.py` | `null` (new) | `e2efed3c0f4862c06bc483ee7fa0cede268ec919ed667558495d518957880da8` | `installer_img_feasibility` | A | committed |
| `tooling/k27/build-native-gop-display.sh` | `4c0b64322cd8ed6dcfa63257d81ccc48cacf7db0f121df13ded02b6f048071b8` | `75835f557b4340b3d5e530800b6bc2eb19f55bb86ca73f2e37fbbf137bac394a` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-image.sh` | `8eb5533a8a0c6d5d20fc4f0d5293eabe9c289141eeb60c5b288cd6165b73c48d` | `395a468bb292a2e0775498c3714a19a23e8ac2cba3e13bf2b4f69f2b95b3b57b` | `fix/oss-linux-build-and-ci` | A | committed |
| `tooling/k27/build-native-kext.py` | `39b66c3e224e404ba68324088ba17bb8a61791933d04e93492f96bb0c1b3be16` | `e07426859fb8fb4ca459b9487ef0a1bf5d01eadb8214b8de0d72c65cf2c8a86d` | `feat/linux-build-and-ci` | A | committed |
| `tooling/k27/build-native-null-ethernet.sh` | `d0cfbd0a3754cdd28b3dfc03085c8d43b18019da38258b6cecbefcad32a5382e` | `d0cfbd0a3754cdd28b3dfc03085c8d43b18019da38258b6cecbefcad32a5382e` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-a830.sh` | `b3806278248ed374fdb681234645c87a00fa188a7cec75185209c2412ab041fe` | `11a9aefcae6aa0efb3eed5b02bd84e6bf113f2f92d566f558b036a6e141052a9` | `installer_img_feasibility` | A | committed |
| `tooling/k27/build-native-piano-audio.sh` | `87324825a0395520554abcbbb0f990f640b253482cbd6fb45f3c0480d4f055d7` | `dcc983c1e815fd8bc449b6d4e586f8c05fb1d120648657e8ea4de4158c320e7f` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-backlight.sh` | `a314868e89adc2abe8364008cd17f7ed4beb33744ee4e42bfb388228fcb5c11a` | `a314868e89adc2abe8364008cd17f7ed4beb33744ee4e42bfb388228fcb5c11a` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-bluetooth.sh` | `caa3b8ffeb1773378b82ec43ffbe7c7852c6d96c2c7ba42a54244aa88da18fe4` | `caa3b8ffeb1773378b82ec43ffbe7c7852c6d96c2c7ba42a54244aa88da18fe4` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-camera.sh` | `94cf4896fa6c420fe80d21829e7d63a0541b0fef75c4bb6ce4a2042c0a660eae` | `94cf4896fa6c420fe80d21829e7d63a0541b0fef75c4bb6ce4a2042c0a660eae` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-dp.sh` | `9465da41894939eb1042d728029f2dcf03d1053ebb88ed20e1c0c84213264ccd` | `9465da41894939eb1042d728029f2dcf03d1053ebb88ed20e1c0c84213264ccd` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-dpu.sh` | `fa12af9a1e7234348b6f9f91f9cfb966b922a8f734ed8048cba1ae1f8ea4eda9` | `b837e94e82de6824c567cb9ddc0d0c3dfb90c561e52492d369ab29fb8b7b5491` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-dwc3.sh` | `38c91bcb289231f90cd62051444112e3aa909f4586155bf7393898005bf6a26d` | `6a9989eac6666d85df51fc4ca099c4db7578f2fdcb960cefd0e1401697cdeb99` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-input.sh` | `da80061fa3ce0f18722dd80239be843f422a57673bb2570ec70de21272ef83bf` | `da80061fa3ce0f18722dd80239be843f422a57673bb2570ec70de21272ef83bf` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-ir.sh` | `d982851adb41a4633f0339c8a5094324a919bb4629b68f9175008d130301cabc` | `d982851adb41a4633f0339c8a5094324a919bb4629b68f9175008d130301cabc` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-keyboard.sh` | `0ed6424985a8bbbe6dbfeb6c7d95531039b880ca5db744151293b9f08b7dfad0` | `44c2837bf062fe29da243fbfe8d98bfcfa816c43e59db83f62143c2cd4b2be0b` | `installer_img_feasibility` | A | committed |
| `tooling/k27/build-native-piano-policy.sh` | `dbc833a5f92783cdc24d4d11935dc677af6caa7dd04908d938ef652cf4e93f9a` | `dbc833a5f92783cdc24d4d11935dc677af6caa7dd04908d938ef652cf4e93f9a` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-power.sh` | `7465e637389ce702117e1d727c69c35be50c23937df2c5fc1dc8158f41a73487` | `e4955dc82e762a06941729a90a3d46010d77ad515f898676906944395e326dc9` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-sensors.sh` | `1e5fe7eda4c3eddf2f927f3975185d34b16833a13948bfde2885f1e869614979` | `7caf7f0b02d226daaf764ce2df6aa16c0ee70cdeaf7f31a3a6409a027e42151e` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-thermal.sh` | `2bd17e92199f3dfe77ea22eead03bc00f74f6cf53e620f32e07fb33f9cdafc87` | `39f64ee7fb408497efd4c7a92967b402bb20d61f61d006a976bf921925058053` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-torch.sh` | `3c1805898873ef41b73dcf18f9b8765ad1cb9ea51fc8a005bd3ddcb7d96a7eb4` | `3c1805898873ef41b73dcf18f9b8765ad1cb9ea51fc8a005bd3ddcb7d96a7eb4` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-touch.sh` | `187f67385271f0c251dd4a6ffdc8a807785f7978aac401e4b967f21ecba70cec` | `b7ffbdaf2fc93818f646c1e53b302d1c8cbb7e25ff8b4ebcac857b7a78c6115c` | `installer_img_feasibility` | A | committed |
| `tooling/k27/build-native-piano-usbhost.sh` | `6b5655555cd7398922fc60f84db1505c031bb0bd6769a8adc35eb3484bc28505` | `d483489c34a78b078297fb8847f819b58a5c87964998ac7be5e09b7e34685dce` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-video.sh` | `c658655cd7f38b0cccf5fe4e3575bfd9a49c627293f2c34719e222baff39e679` | `384983d6fca9e5e9629f3d3b875cba6ecb062924592287b1852b1b34929c912b` | `fix/oss-linux-build-and-ci` | A | committed |
| `tooling/k27/build-native-piano-wifi-ethernet.sh` | `b59a404e3eb16f1f7a8d3f1d273d0fc27a74a9300c9d199813acb3c14788e05c` | `93e972039bb3a7a03d18202b4422a41ce99b1256772ee0f4c6ff52d50f150c3f` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-wifi.sh` | `c1b375ab26924de0b28cda6dd99c2bed6439d69600f692ffaf501053c3cf60de` | `ca3091fdedcd349190e8c3fbbe2587984af25920f4fc3a8febda8b57c20c7262` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-piano-xhcihost.sh` | `dbe79e46107731e42c65d1b16ba7478d9e92e604365c06869bc0f9c10300b3d8` | `f7d6c6b6119800be09c07d0b053bd1ca724e575225894b2b9fa3b982eba53091` | `fix/oss-linux-build-and-ci` | A | committed |
| `tooling/k27/build-native-ram-block.sh` | `b1adfff34cb04628fc653f272e5ba26894f5a8356e1e78bc82a078564ae5ce99` | `b1adfff34cb04628fc653f272e5ba26894f5a8356e1e78bc82a078564ae5ce99` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-soft-gpu.sh` | `de1b008c87cfa932193f5370f94651b534128dbeaf2fbfe20f14756cb1dd438b` | `de1b008c87cfa932193f5370f94651b534128dbeaf2fbfe20f14756cb1dd438b` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-software-aes.sh` | `b62d2cfc035091d9cf82c90490fb7274f2cd71c7681985d97993153d06e3bf6a` | `b62d2cfc035091d9cf82c90490fb7274f2cd71c7681985d97993153d06e3bf6a` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-standin.sh` | `8c66e718f2ee5135e95486e999ac4536aff5766b9d6468bce38bb119931c9fb3` | `9039841315f75aae71f803f82f19b44949fbfc8084d4f3c340bf1f417ff3946a` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-ufs.sh` | `548016851bd47c81768b5bf535a34d42de5fc0f3e04b218ff4c58ed6d3675ad1` | `210147b2cbd09557162c2c19d3a8dac39aa245096a104994f720d9ef62a30b94` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-native-usbhost-standin.sh` | `c6b8af394547ea716b870a7108b642bf8531acfb4ca78d30f82267d409394db1` | `c6b8af394547ea716b870a7108b642bf8531acfb4ca78d30f82267d409394db1` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/build-piano-rotated.sh` | `c97a819f131d05cb037d98033de34684ad324a1876390f90e26659bf86eeef62` | `2113a1b5b35f61a008c3e9b94bf908c1c3f0a4fcf5ae40fc7b04002d8671d130` | `public-main` | A | committed |
| `tooling/k27/build-soft-metal-plugin.sh` | `b046af491584382fd7f371cb18c2b06a7436b3aa139f4b2b5bae4310712f716c` | `a36f36535fccaa927706e0868466cd7ad2f77e094ca40678a5ef1c35bc7673ae` | `public-main` | A | committed |
| `tooling/k27/check-adc-map.py` | `1d7c7f7b22b4862e3e7dfa595c6b871b95adb10e8d4fad2a6fab11a9659cc714` | `333b8b0500bee193a47c70c52c4d7e650b5997239337561b120766ccce19e391` | `installer_img_feasibility` | A | committed |
| `tooling/k27/check-thermal-map.py` | `2d7ff4a195e248379fdc3b8f1d99b64fae35212ae056bc4fb26d94bd1f375dc0` | `ceef297ae4bb1ff9e309a65c47851347508d9b40022b19274f48b78b999283a7` | `installer_img_feasibility` | A | committed |
| `tooling/k27/check-tsens-irq.py` | `0598cdeeda18812e359774ac818b336fc46935dac8d4673e6588672e318a44c5` | `6e363e14730cbd33afacbe553a2624f6a2e1daf5dd0c2833a0a3b82365204aba` | `installer_img_feasibility` | A | committed |
| `tooling/k27/cpu-reports.sh` | `4fb815c0daf3f61f958b4bd23a9d2b6f9088528d80ab458e91d02f2217cf3e9d` | `535a4c144d8bf9459f3594c2b8cebd52ab0773f4082b36401da8777188ecfb7c` | `public-main` | A | committed |
| `tooling/k27/desk-dev-NetworkInterfaces.plist` | `e5c22d68218ca3151e42d6e3b2707ff7d6483340a4e31cbe10ddfb3f5745354c` | `be65dbcbfa17e106a5470efa229739b38f9b872622435653cd1fba8512c84d85` | `public-main` | A | committed |
| `tooling/k27/desk-dev.sh` | `bd3a8f7382666bd93b4ffb75b0674a48fe3485dd60c4dfd092ad8805c8b6471e` | `3a26b55849715fa840af71cc279c13c7ae2a8c6afee36a6f466141761e177ebc` | `public-main` | A | committed |
| `tooling/k27/desk-reports.sh` | `8b6d55753d1f80aaa55ba76d81be84f31406fec531eef410b412e79caec449d7` | `1e49f90a826a2f1771ecb23259191766b6d60f9015034c5515244e76a7e1b2b2` | `public-main` | A | committed |
| `tooling/k27/kext/PianoA830.json` | `f64c87a33dc6f31acd12bfe321fb0d59ee8f8d294514f87f2ee9794a0da6fa59` | `87608114f472d160d82aa41ed4d147d84801e61dd7f3c4b23cc1c3534c12e00f` | `installer_img_feasibility` | A | committed |
| `tooling/k27/kext/PianoKeyboard.json` | `d2eb51662b50f445db40708807100dbef0cbbe64a0072e24627e63e9d95bf476` | `53947e32f7c863d8f57768903d0bf9af23677db58779755635f89e7dc681bbfc` | `installer_img_feasibility` | A | committed |
| `tooling/k27/kext/PianoTouch.json` | `d1e8abdffca0b8886ff84eac2d4adf5ac40318872a158379f77eaaf61f826b9a` | `5ab8f8d316b7b82ccb643160af24ec3ed6702d1a57cf3d5ac674ed3c990d7c38` | `installer_img_feasibility` | A | committed |
| `tooling/k27/stage-piano-gpu-firmware.py` | `a3ee1a90dd559ef0d106bfba8d50b85afd62d18bf061806742dc4c584192f024` | `21fd9bd4e15420de3d624d64793141d12bd8b99405270d2c892988d41c518c80` | `installer_img_feasibility` | A | committed |
| `tooling/k27/still-wallpaper.sh` | `2ca5f1cb2aab6481ff852b8d6f3d050aa36b4af5bf9a27ca792a09abaa1fb91d` | `f5247d00eaa7cb09d8eab0a724599691f2ebba061230dc6b21ff1fb1a671c35f` | `public-main` | A | committed |
| `tooling/k27/test-bootargs-adt-boundaries.py` | `f95672c44974a82164f5776ca6659eef7620023d785bd539fe0990888c66c976` | `303f2e470a3f7f93a60b1ea465e3d6a4874a079502a96e7c594f003edc7be6ba` | `public-main` | A | committed |
| `tooling/k27/test-cs-native4k.sh` | `83212af04251aa90def9d316204ee2da09a82937000e50e7af1bcfe800ce9fb0` | `03bb684fb5a1703540f3bc323fb027f54b4a4533896c81d188d3e3c380e9fd40` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/test-piano-bootargs.sh` | `59945e1022b104c5cc58320cf70bdb29a8526b6b7fbb058c08627e58e1eb167f` | `0e59f51c35ea61113d748ed558059f76d01946cdd7882e04e91164273c880c46` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/test-piano-guard.sh` | `56798cd68d2df290187ae8a9dfff2f4a8138243d50ba2955a87d5197d94bd83f` | `7f53eee93a3e42da1cd77ff0a5a4072be28eead98cb2c43ed0208e86667ecbf5` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/test-piano-halt.sh` | `f7b68a5bea5017c40d80686a883d44aedce96ee8147f98440cd7fecf43fc953d` | `707dcb064a6c908e02b113081f3c75ffedf378168f8e43f812b5732aedea10f9` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/test-piano-pm.sh` | `f934b2cd207c55e2b8a0b27b088bd01cc16c7f30b402219888d43852fe5f304a` | `b982f446c205c318be9909282b2aad219e8ac04dce8038855dbb8e8755435bea` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/test-uva47.sh` | `ed1253c2ba5ff919c914d99f5559eba28bf2b0ba106b5a557e6c8851a5ed42e9` | `5d4460bb27a17bd5a331e8b41ef7cca594f317561aaa84a0f8ddc2c6f6fba11f` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k27/trust_helpers.py` | `null` (new) | `dfaa1b16e945e2ca333afb4a8c3f855bc7fc9eafc3c63615b821a85377639bcb` | `public-main` | A | committed |
| `tooling/k27/vm-kva-policy/vm_compressor_kva_policy.h` | `null` (new) | `e00870bc650a2fb90278b66399cebba6b6ec39969a36d0b72c34b38bbb668a4c` | `public-main` | A | committed |
| `tooling/k273/apfs-file-flags.py` | `a2e9d92e165b021e399236cc2d217741d1b1ac3b40017f74ff827080dcd2177a` | `e6ea8c93ba96a9c76fbd651c6f874ed1521d2e0833fb945719e05116a62a6b8f` | `public-main` | A | committed |
| `tooling/k273/build-k273-image.sh` | `5c349bad67a736adabff8c588a9963afbcd54b5b84ccc4cdf9e8b5f7d6883e34` | `6fe37821996363b97e4e226d33ab58151f0b6d42eccf3fef5f5e0c1848d6d0af` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/k273/decompress-kernelcache.py` | `98dc618240b503fe58d150bccfb1ffbf1631be91596b79c1b540aacb82ef3117` | `35a35b2cac14d391545d19c7eaaf8dc9e928efe3ab73c86acdc42e0cd42867bf` | `public-main` | A | committed |
| `tooling/k273/decrypt-aea.py` | `dc5521713c3cd8f072fab4a328c03c88bbc618a532e360ac26021e926ca92edd` | `ee33a4b78605db95e0dd3c7de357375619a27391cc9d56cb9a8e37e1dcd65575` | `public-main` | A | committed |
| `tooling/k273/make-root-image.sh` | `dd601b844d5a0a3d3f31b4a2b727615596d61a4c51be91fde8c97e4c739ffbda` | `9bde554f6e12422974bc1f3bdaee4c975435237b2cdf511e6e7b9bf4c51b02a8` | `public-main` | A | committed |
| `tooling/k273/make-systemos-linux.sh` | `null` (new) | `0b3e54e7733a5135a33dabcb6b4bdd9bf1bacf64a2233ad88c25e57c8ac5d125` | `public-main` | A | committed |
| `tooling/k273/make-trust.py` | `4b2b1c3d01b65d8587a0291129593277a0bb7d7e845a652ac9723c73c9bbfd32` | `9d68124d1b382da02f9dcfaf1168b46ecb3d489122bd6db67a9176dbf31de332` | `public-main` | A | committed |
| `tooling/k273/prepare-k27-tree.sh` | `be2dfb45b902cb509bb5b381d031945b02a2982234755b055eaf89eb03058968` | `1351866a9cdbb278999a4619839d81d05c5ce1cd8c6e7bb8a583ba22fd64e04c` | `fix/oss-linux-build-and-ci` | A | committed |
| `tooling/kc/build-kc-k27.sh` | `e3b80931da8c15ae2212e30882a95e76e053d47d93f2239c1f29f099b56a916a` | `8eb5ca712eea1551a6ee1ff0ab7b58245ff9b6c11489f61863c3be6816dc56dc` | `fix/oss-linux-build-and-ci` | A | committed |
| `tooling/lib/portable.sh` | `null` (new) | `0c927f14e52c545608b241a9d95e66b7e38b990d20a2c38bdc43575f1f44f1d8` | `first-party Linux bootstrap & CI artifact pipeline` | A | committed |
| `tooling/linux/bootstrap-k27-linux.sh` | `a489e2cedf96d91714da4b3b7b13d33edd502b742abfc77b0aa263d19369ba12` | `4f7fd8ce1a692a206e87fe22703e816ad1dc342f50a30b7f6d7420665a905ee1` | `first-party Linux bootstrap & CI artifact pipeline` | A | committed |
| `tooling/linux/build-all-linux.sh` | `360f49a92ed94845d804e8f6d4f2b7efb073f81b815ae63c41d9abd3abd78269` | `ccc23b83a0e4d426ffda3729f255748fc8cb97e0d3644ba1f9b329d284c35de9` | `public-main` | A | committed |
| `tooling/linux/deploy-esp-multiboot.py` | `6c6ef40283a14196d06e7846a242531dfb6897444f7eb19acfff5faba819aac1` | `2c2f638556d45085ab57bc71329fdf827b0e16ea51162ee027db7364ef02c691` | `installer_img_feasibility` | A | committed |
| `tooling/linux/extract-macos-sdk.py` | `4545aebbd1178a62f41ae4e4cd3d1aba2d75508382f8ca537ba38c7720da916e` | `e9a17de8f8f9b74ab3bdab636a8c35d141f369f97d4168288378c3d55916b477` | `public-main` | A | committed |
| `tooling/linux/gpt-layout.py` | `a4593060d30f39260b46933c513d4fdf5cdb8c0b39be5f582a22cd018878f782` | `ebcf460d1602412d6212aa5d1b22f8a0b348d844558ecd294d58493b58aa4214` | `installer_img_feasibility` | A | committed |
| `tooling/linux/install-host-deps.sh` | `42b175ceb9c78f5d041c599886e601137cb1ba3b4dd606604a02833ede857d0e` | `03b5a3c6a51ff56dc45346787aa159a8a9f7021d37d50153b8df0c58a58012fd` | `public-main` | A | committed |
| `tooling/metal/build-turnip-a830.sh` | `2073c0ece0f8e2fdaf2ad26871a65e8873fbf2660e997e1ef60c0f8a26459333` | `a390ff6b1cda65887b162020024f9445550644a6a7925ff0f9475387bed4b2ee` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/native/desk-ssh.sh` | `53c90e0f6c767e9bb9b3c730b72fbeed61576b96374574ef83d23489c0fafa17` | `a85312ea8ac7c8cbd924ebba3af1fa3b66557536b932b4ba9f6004821031c18f` | `public-main` | A | committed |
| `tooling/native/piano-brightness-sync/piano-brightness-sync.m` | `a79c9f81f08d9da8922ebe1046d4ca602d899d11e86ebd1d2b347e94a17b04bd` | `46261ef304e987d8735dd0783d23b2f49117949d3f7625eed1128f6d01f8dc71` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/native/piano-camera-grab/piano-camera-grab.c` | `1b300eb1123ab57c251f6edafde57562e55830e0cd8d967de1a503eaf2b5c429` | `12be123dbc01d282e25c46cd2b56112138ac4fd13db9668a7d3d4c5485fb09ce` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/native/piano-ir/piano-ir.c` | `498b60b1917139b32bafff4c8eaf1f28fc1d916acd0311b7d82f2b95b69d2445` | `73f874bd2eba0d48b087f6188c96cd9e582ad43a9fae69b50d7faa20cec40c2d` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/native/piano-mic-check/piano-mic-check.m` | `749c764505e991fb9a97efd2a62e72f85d81d9f4ed307e4b82a22c7414f48aea` | `098bc1cd0dada961cfb56d1878bef46af573a3099924283226a48bbd3e2e6a68` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/native/piano-mic-diag.c` | `bf2c10d345cb2481a0c8060d6d9ae179e496bb500ddafed858187d667d246f04` | `b58c3a810e1537267108ae8b056896c6e2ec4fa14d00e45e8a890209eed3e61e` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/native/piano-persist/org.piano.persist.plist` | `null` (new) | `386b593b85348c2f69cd2455a8ed48a49144b8e1289bbd282b0c6e93df39263f` | `public-main` | A | committed |
| `tooling/native/piano-persist/piano-persist.sh` | `null` (new) | `b5b1bb974573b6f680fcae5512f2f99f1fe15b56c6c80911f3647f64e1c53890` | `public-main` | A | committed |
| `tooling/native/piano-policy-agent/piano-policy-agent.sh` | `501bee49bbd56e58570b0aca4a7223e94c0dba21e1be0a90406522d7895ef71b` | `7ac65e652533450e550c11344890942e78a6ffe0c714c408ef5281e058ae3daf` | `public-main` | A | committed |
| `tooling/native/piano-wifi-join/piano-wifi-join.m` | `ef16560bcd371ee62849a9e9d6ef6611d884e41a1051a2569298b98c39e95a70` | `5eff5a3368db55aa42b90f13ca88ee28f1794794ac677f48119b0b74fa6cb17b` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/native/piano-wifi-port.c` | `0375224446a69169cf08f1ce6bbc3c811c735410ccddfa748d18110244d86d31` | `f832b7d8fb74e8d6bed7b24316a6fe99a6f146d99bea2b8c18c5b8543e367d70` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/persist/build-esp.py` | `a9a014881254e5087e0cdde825a551b121331aa99180aa74f65ff9ad394b6e48` | `aa715424b410874e92cb2f6c3b492eaf964e820d1d344812d3d3c8d287be662c` | `public-main` | A | committed |
| `tooling/persist/common.py` | `76f66d150f06c7549349fcba5d41c8810391c56b70b62c477227bf923b1538aa` | `27242a29898f4af36cc7f053ffe1920b9f28405c75a9664c3b6789631e83151e` | `public-main` | A | committed |
| `tooling/persist/firmware.py` | `0b37a620e7b9d536ccb6c5f5290f4e13249ed409d014bb19ff050246bffe0f01` | `06d73723f62b59c23543eb66fe1be882658f9d729102c3145e4a991a64b8e869` | `installer_img_feasibility` | A | committed |
| `tooling/persist/maint-session.py` | `15312d135f8bf29c557fa9db897a8a539795915c17f64ab16963d7e5f907462c` | `61c22fbd7d6f1da28b68132b75a7879b12288971731a2c0dbf55a574c248fa08` | `public-main` | A | committed |
| `tooling/persist/test-data-store.py` | `4b8c122d3de81a1c61fc6d3f888313499f3ba14e0a9cb7a3b2f56a8fd274bfce` | `57076eaab414c17ed15da8e382cc19155f3c432acc34f9ac1b813de230832ef3` | `public-main` | A | committed |
| `tooling/repro/fetch-ipsw.py` | `bf722f9ac2ba30bfcf1a587bf62ac1a2fb25a7b6b1dd925649e634a11dde4ac4` | `436c86816e6280ab3af1e9d77613c1856a54c7d52fb5f8749d97a81786dc9b6c` | `public-main` | A | committed |
| `tooling/repro/pins.json` | `b6a16d2b367992e821d3c717c5327f98ece20d358c5cc04e50e56a0f26897f36` | `66d0987f78ed3942191532945f3c88d49a32e4c7b866227ae33f99f1e1668414` | `public-main` | A | committed |
| `tooling/repro/test-repro.py` | `da14a79e5a952c62d4da59b208e7b524b11ba45c1c0ee0e3f2f9c9aceeca29ed` | `35353d37b89463cbc2f7cad18acf8b9c5503b71d548788df7a9e80103c57055d` | `public-main` | A | committed |
| `tooling/repro/verify-root.py` | `e4d360108bbb06b0b3153ff30544862b00e33b0d2e207b337b6c68c8ef74e49d` | `c4d333d1c697debffd2ea5379f7ce17dfaf63531d22875b40156736084d5002d` | `public-main` | A | committed |
| `tooling/repro/volume-manifest.py` | `03d8e0462d876d759d00f2896160785acb897cc506fa6ce9fc9a35ed5991951b` | `2ec9394adb03bbd7414a5ebd7e427fae8243ceaaa54e9b03763e1e1485818fd6` | `public-main` | A | committed |
| `tooling/switch/run-tests.sh` | `fc0624c898317b3346ee3a3b66a6d98d66515f49154856675dfb85ebf4deaa9d` | `bbb2568a786a0e423c02803d92f99b1f4ec7eaf7cc65dcf308d45cec30dbe0d2` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/unixnu.sh` | `2d98f408039cdce9cd45af82e3586f86d779fd043978f664057bc0b2fa1f07d2` | `11405c1b1667690f64976228042999b8569ea055499d2aa04ac07624f9de3245` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tooling/userland/make-k273-data-seed-linux.sh` | `89ca0556e11ebc7fe8e8998b63703b8266ac78c390d21c82d51a059a47a886c2` | `efe2f71e9a14e082ea57b2e856a1c613614d20ed29e98d2bb52b24a8e93dff56` | `public-main` | A | committed |
| `tooling/userland/stage.py` | `f9f76e0b34fa864a63889e328b082473087b3a458aff1d629f191d24dec2c0cb` | `c21ab0489aca99a2f603f275ae321ca4091072621f06013124262310b3445d5c` | `public-main` | A | committed |
| `tooling/userland/sync-runtime.sh` | `41634a8a0d4058db9159222157faf83cc0c579c183bdbc76d03a3e3f6c361359` | `352805cd8773ba5c6408cb2e79c72d0889f61a20b5c6e4c08644bed3f5680f35` | `public-main` | A | committed |
| `tooling/userland/test-stage.py` | `81e503ba688416c1f8d2a867d7cbb310a6f25e6f2494b50f8df0cbcd4b4432fd` | `e2bab08ec869a888a6deaf295d08742f86b9f94d7bd85364e04421923422a52f` | `public-main` | A | committed |
| `tools/check-kc-gates.py` | `f556c1f9c87e2e6f2b10d2f6f1da344afd8edd3f554bea522202efa2c9ce83f7` | `7fb91dabcc515c08a638c7d5ca174cd7e711126adccd3efc057cf742947f3cb0` | `installer_img_feasibility` | A | committed |
| `tools/check-oss-buildability.py` | `51c7b3df05c985be9fe387a275bbbebbf332fdb1d07feb7db12aa138defd0b33` | `1c1f633220cebe27d8fdde60d4d01ea848ed410639231a2f31ec489c6be1c9fb` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tools/check-oss-parity.py` | `null` (new) | `1ff4e7bde74d669432df17cb0c524d71eff5846f0f1d26a4ac7bbbca4c9e5241` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tools/doctor.sh` | `cf1d95c8ad75cae42db1f71ed940ebf25d1ad6eb37d75207c77c762357ea1a19` | `488c2e0350f056513d53000d27285b5b731c5a3bbcc9a25474bf9bf13802f202` | `public-main` | A | committed |
| `tools/gen-identity.py` | `34972c5ac14c3788d975700a2589e3c1854028aca755e4123635f266b46af63f` | `2b14a158c8c9134bc95d1a029a8b4b897e117c348aea1b481d868e0e845b29d4` | `feat/linux-build-and-ci` | A | committed |
| `tools/installer-build` | `null` (new) | `36df6b8ba50f664aba8a17a040a114d2d10c02ca882a2d6749cfed313d460ae4` | `installer_img_feasibility` | A | committed |
| `tools/installer-pack` | `null` (new) | `c4af6d7bddff5547ad28c6ea836dbdff9f09348e1a87946f30df01f6f7b632ed` | `installer_img_feasibility` | A | committed |
| `tools/live-regression-probe.sh` | `5e8db3abe687efbed1cbbb7c12f63dbf4383c1b3c9fa4a649f332dd3f749ac87` | `05088f88ed3e816aa927c51ba7cdbf5edc6015f0fd679e59b7da05cd8fbfe25f` | `installer_img_feasibility` | A | committed |
| `tools/repro-check.py` | `2e1252fd1fb957cbd2638120826ef53a917308f59f2b51b5b67d7272c6c0388e` | `277f8fc6842e01f57a090fa7c7d6bc2ac2cf2286bb07dda40dad97bc19dcc423` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tools/tests/test_adt_boot_gate.py` | `e49abed7037cdff5495a7fa02ecfdb35e9179423fa49fddef747a16cec727ef8` | `99944680ffaed940006242975c5553c4e2dbda9a861dabbf58223a7ef3b3faa8` | `public-main` | A | committed |
| `tools/tests/test_fetch_pins.py` | `null` (new) | `a3470be774ef20ccc3f0f6cb3c2b5a1a9b6af958c78931908b511f095bddece7` | `public-main` | A | committed |
| `tools/tests/test_full_parity_userland_and_esp.py` | `d699f9c436a2b93c32bebfa7828df80edfc7f00a923d37643b80aff0e74b3c10` | `2785c1bff289d1d4f22be1e5345ea3aafab357dbacc89b693009b369f5a4a34d` | `installer_img_feasibility` | A | committed |
| `tools/tests/test_gpu_camera_memory_invariants.py` | `65f52c8e287d415bfb3dbe0d210a1151fd8352815123cc45a4cca38a6cb7df45` | `06a588c42d0273efb003df9890b507d8f85b055a62078995fe7fac85c9ce2e32` | `public-main` | A | committed |
| `tools/tests/test_identity_and_en0.py` | `a8c102a44b8ea834a64c158ade076e7e53f8d76fd192fc9e052e13ee8c6e65b3` | `31d080a52db905b7180056c6c7a2d7beb45d723aea8d857ca5e369809430a819` | `installer_img_feasibility` | A | committed |
| `tools/tests/test_installer_boot_slot.py` | `null` (new) | `08628fe993f9f81c773637343cbe47f306b15b494967fa79c5a1815dd9f7f1b3` | `installer_img_feasibility` | A | committed |
| `tools/tests/test_installer_extract.py` | `null` (new) | `c1a51221facd172d8a0a10173f582924367b1e81e310c3c3bf7c8d6cc78ba11d` | `installer_img_feasibility` | A | committed |
| `tools/tests/test_installer_layout.py` | `null` (new) | `d407e1c869bed78ff4268c538fe2f479cc959a5edd6c50a9481a7ece488c9781` | `installer_img_feasibility` | A | committed |
| `tools/tests/test_installer_m0_firmware.py` | `null` (new) | `b8908a32bddc212bb96d9740d6822d5203ce22c22513622b9f27b4be9782bea5` | `installer_img_feasibility` | A | committed |
| `tools/tests/test_installer_m1_apfs.py` | `null` (new) | `355e4d7c7d609ee4ed3a48fff53cb69f6b2af390409b0c9a779d8b2bd3289dae` | `installer_img_feasibility` | A | committed |
| `tools/tests/test_installer_ui.py` | `null` (new) | `8426dd89049cbc84db5ffe2ced4d2564299df5235f494ac18064ce8e0e92979f` | `installer_img_feasibility` | A | committed |
| `tools/tests/test_kc_gates.py` | `1c4ce38ed4854b30def038032de34aa9688664d61fd2f5b421007938078436dc` | `1ef1d9b11841d9c75186cb6653ac140a777927b8b29763cf6edd1c41221fa7ec` | `installer_img_feasibility` | A | committed |
| `tools/tests/test_linux_bootstrap_and_ci.py` | `2301ea24c3a0ddf7f94801dfe55286b6e07fea04c79614399486cc38e412e223` | `0e5369ef90003ae749c079bafd1be557e25e27de14cc60194cddb7ba14990792` | `first-party Linux bootstrap & CI artifact pipeline` | A | committed |
| `tools/tests/test_linux_clean_clone_build.py` | `752e2fe9c5a1d9a69b5ee39ba36ebe07971600ce9ebff6585c5f52911666f2d8` | `20dffe06cec4ff02331616ca5608977eab6a1e745ae97b1f65277c49bb83e483` | `fix/oss-linux-build-and-ci` | A | committed |
| `tools/tests/test_linux_zero_mac_install.py` | `6adb58accfd5250068c42d257370ed2dac2fc2491decda863193aecc478d80a6` | `fe4be449c956e2b3910185ccbb6f48b5dcaa52cd22baea4237492e1242ec7230` | `public-main` | A | committed |
| `tools/tests/test_memory_adoption_geometry.py` | `e6c97da9b2aa50ea945a82f468006d6d6357c630db6e23a4b8f0d78ada252ab5` | `32ef636c6af4b9118e96f4fa99c8afb1b00c84f99962919d4ee0e19b5f0cb26b` | `public-main` | A | committed |
| `tools/tests/test_metal_v2_perf_invariants.py` | `null` (new) | `d494620eaffe860ea94ec8159ef921efaa1f2751a2d2720cfcc79d59859ebd9d` | `public-main` | A | committed |
| `tools/tests/test_oss_buildability.py` | `fcace5173fef9de06b3508d455c7d7c19a56186f2ee555c9c25e57f97ba0bf0a` | `5602646bdf34f9c3393ef738568b7d08d18b210b22b86fecdb815f96696f04b1` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tools/tests/test_oss_ecosystem_defaults.py` | `b5f331a4fd36dee04fc560842e9176e9115eb27bf5d96f8f1f17284c8b4abd49` | `7842aba86482f22976322c00ba8c006a38911cd15b87a899dd24eb4739638f8c` | `installer_img_feasibility` | A | committed |
| `tools/tests/test_oss_parity.py` | `null` (new) | `a152f34530fff389eac200f750872594bf820a26eabdcb0efac1c2be63898d61` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
| `tools/tests/test_profile_and_userland.py` | `d07777e88ba3b47d1d2b8d390176d7c7e71886f137b7d8ab707b007d4d0472a9` | `984dbc2052c26b2b6baaa2ae3f8dc0442c6f16d3d47f016a6de222bce3c56b0b` | `installer_img_feasibility` | A | committed |
| `tools/tests/test_release_assets.py` | `null` (new) | `43f7f172a3b3fef8075f3498d4d37d2523820713d02cf765a82e738e34f80ef2` | `installer_img_feasibility` | A | committed |
| `tools/tests/test_vm_kva_policy.py` | `e33d4620ba8030399cc49ab58246a51b8374aa38701c8c8310d7a440a0d8edf8` | `af901b32766ad917a570517e614f1311f8bfb29f746a9c4e18d6c04cb5d61299` | `public-main` | A | committed |
| `tools/windows/ram_boot.ps1` | `4f4dd8c9c477d856eab73825f6754112fe41c97c4081acbeceef6128d9958b1d` | `0ce74c3f10969db9098397088a7edcb56ac81c86dd5a83aab2e7d73812aa0b28` | `f4b02c7975877f9825035b59d6962baa53d8e4a0` | A | committed |
