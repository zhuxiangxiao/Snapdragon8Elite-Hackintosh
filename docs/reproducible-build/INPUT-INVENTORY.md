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
- `tooling/firmware/build-fd.sh`: `70fffd0ee9a02e7ce6db4f44868af47c3bb181d9db2f7821b6d6cd4a17014690` -> `362638a0633d885bf6fad1732aacc76134bf53ae917ac2776d675ea090c360ba` (Class A, `committed`)
- `tooling/k27/build-native-gop-display.sh`: `0465d552120a530b4b76128f142abf8d197b2892aae47c6534ca8e3a62e95019` -> `4c0b64322cd8ed6dcfa63257d81ccc48cacf7db0f121df13ded02b6f048071b8` (Class A, `committed`)
- `tooling/k27/build-native-image.sh`: `de53387b5e1fe4f53aa6806403de7135c174ca670b80a9ca4d10506846401156` -> `b2ede3ca09edd85c072c847719d3e123cb3e310eacd74283018d97fa98253c7f` (Class A, `committed`)
- `tooling/k27/build-native-piano-a830.sh`: `f7a6ac3f07a5019e43ee0b44137c3b4deaedd472eb8dfab390c5bf016e1e43f9` -> `b3806278248ed374fdb681234645c87a00fa188a7cec75185209c2412ab041fe` (Class A, `committed`)
- `tooling/k27/build-native-piano-keyboard.sh`: `4f6cc9a35921e89c34f932dace76095eb354b1767463593394dca8410d39f460` -> `0ed6424985a8bbbe6dbfeb6c7d95531039b880ca5db744151293b9f08b7dfad0` (Class A, `committed`)
- `tooling/k27/build-native-piano-touch.sh`: `b48b482c8634443f61a89b1a063a7ce5965c594dd269d590f93ebdd1d3c3900c` -> `187f67385271f0c251dd4a6ffdc8a807785f7978aac401e4b967f21ecba70cec` (Class A, `committed`)
- `tooling/kc/build-kc-k27.sh`: `5cbcb8b574674c9e4a5ed33260382e59fbc373601c7a0fe122e8603ba8c14874` -> `e3b80931da8c15ae2212e30882a95e76e053d47d93f2239c1f29f099b56a916a` (Class A, `committed`)
- `tooling/userland/make-k273-data-seed-linux.sh`: `bb7e824ff1235372680d5fd7839a8c5ebf8e9cb4e8d4a95801fae7f4ac5c7585` -> `506e02529492dd13296dcf08fed2503f0f2afdd7615246f87e11aaf8f8f33893` (Class A, `committed`)
- `k27/patches/k27-tree/0003-build-k27-piano-linux-toolchain-and-optional-kdk.patch`: `null` -> `9a9cbac2cf9ca3d5fc4be730c80de48311380c793a5e7c220c19d70ffefbe591` (Class A, `committed`)
- `tooling/lib/portable.sh`: `null` -> `0c927f14e52c545608b241a9d95e66b7e38b990d20a2c38bdc43575f1f44f1d8` (Class A, `committed`)
- `tooling/linux/bootstrap-k27-linux.sh`: `null` -> `0dd8a82e1b6a0808a037a24ed1642fdf9666445ac5ff7994a7a0b7925d9b6dc4` (Class A, `committed`)
- `container/Containerfile`: `null` -> `1fcc03fc94c46c48dedf4fb47a3eda8cd4c76ee1ebca29afde395a14f202d80c` (Class A, `committed`)
- `.github/workflows/build-container.yml`: `null` -> `2ba237de218a06066c1b6f1fb1290488fb5195ccc5606fb6b193bf9924bbdbc4` (Class A, `committed`)
- `.github/workflows/build-artifacts.yml`: `null` -> `a4ede25ee0008d6bb18e5db686987c7ad1f682cd706181b07bacd0728105e1f6` (Class A, `committed`)
- `tools/tests/test_linux_bootstrap_and_ci.py`: `null` -> `83c3d701a73b0bb5acb296e8e3cd70650d89d9768d57f06ac225dc3568f155b6` (Class A, `committed`)
| `tooling/k27/build-native-kext.py` | `3ed3231a067d` | `39b66c3e224e` | `feat/linux-build-and-ci` | A | committed |

- `.github/workflows/build-artifacts.yml`: `a4ede25ee0008d6bb18e5db686987c7ad1f682cd706181b07bacd0728105e1f6` -> `ac9f6c1cfc99c9cbbee5a90d4e7feb20a87c7bd856752efb4f2307ee72350a43` (Class A, `committed`) — prebuilt/bottle/cached Metal V2 macOS deps with arm64e lld smoke check
- `tools/tests/test_linux_bootstrap_and_ci.py`: `83c3d701a73b0bb5acb296e8e3cd70650d89d9768d57f06ac225dc3568f155b6` -> `cac7c4c301d34bb5992a39084eed74e80f4c4be5747ea3f94db81c54cfd8cd4c` (Class A, `committed`) — prebuilt/bottle/cached Metal V2 macOS deps with arm64e lld smoke check


### 2026-12-23 Linux Build & Install Guide + Build-Time 3-Code CLI Sync
- `tools/gen-identity.py`: `34972c5ac14c3788d975700a2589e3c1854028aca755e4123635f266b46af63f` -> `2b14a158c8c9134bc95d1a029a8b4b897e117c348aea1b481d868e0e845b29d4` (Class A, `committed`)
- `tools/tests/test_identity_and_en0.py`: `d85adb721ae35db39fe41ac4326eae8eac9cd35758bafed52747e56912b9b90a` -> `a8c102a44b8ea834a64c158ade076e7e53f8d76fd192fc9e052e13ee8c6e65b3` (Class A, `committed`)
- `docs/zh-CN/build-and-install.md`: `None` -> `7efb0e1d4b217550826c546036144173b70812e60b238844aaa51d62b2ecdff3` (Class A, `committed`)
- `docs/BUILD-GUIDE.md`: `d38e8622b22da8cbe141ebd2eeb508cf923e2d7f9850f43aca38cfde82eeb5e6` -> `e8537e825f72e85dc7ed6cae22e0b16fe61a90716764d349ef517a5e303dcd80` (Class A, `committed`)
- `README.md`: `9f2c4dc3a33a46674b096054d2d27c8635596da1cd48b86fe754d4bb9f2440b5` -> `35c15b6d5da744b2051059ff19cf319bd61380ac74de7b12628a0e469cfcaa69` (Class A, `committed`)

### 2026-12-23 v0.7.1 Gate 6B BT MAC Allowlist Sync
- `tools/check-kc-gates.py`: `eecbe69a4b15fe1994aee94d2118d58a09bdd76c12be0022bb80249fcbc032c5` -> `04f6970c0f14745acaa4a1e02b76f0e6652a02b5713aec2bec81e7ca4ece703d` (Class A, `committed`) — add per-machine `/arm-io/piano-bt:bt-address` to `DEFAULT_ADT_DIFF_ALLOW`

### 2026-12-23 XNU 4K Desktop VM Parity, Shared Fixed-PAC AUTH Cache & GPU Memory Accounting Sync
- `items[kernel.src.NativeAdrenoVm.cpp]` (`drivers/PianoA830/adreno830/NativeAdrenoVm.cpp`): `ab856a2060867b7240253f50268ccbae488d6de2a1a97c7a06993b79c083b647` -> `82958cb365238e3914abfc9400fa89a40deb812656942ccb7dcb841341c29122` (Class A, `committed`)
- `items[test.kernel.test_userclient.cpp]` (`drivers/PianoA830/adreno830/tests/test_userclient.cpp`): `e11d9b848beb9e78975318c6ff4049492bedb6ad39957e123c248aca7e6f325c` -> `70d6b9999d7a27daf59ce2cd7b6ae9760a0780e73234d676c32b8e0614ecf041` (Class A, `committed`)
- `items[test.kernel.run-host-tests.py]` (`drivers/PianoA830/adreno830/tests/run-host-tests.py`): `b7aba3ba8674b9d246b1316fac4acb4ff6befd41736ea53372c8540061cd3a42` -> `c3a61b1db374e7a555e2ab5a0a147f3d5171e38e139faabd7f0e1a5bac3e118f` (Class A, `committed`)
- `items[header.kernel.NativeAdrenoVm.h]` (`drivers/PianoA830/adreno830/NativeAdrenoVm.h`): `ead18060b91dc840d8abd2744e03f17c3f6b6f7c49082f3b2681ec15e9ba8e09` -> `baf6070aa9158af81161b9ceb42dd5e60be8534dc2afa7651f1b58c9aff38244` (Class A, `committed`)
- `docs/kb/runbooks/memory-diagnostics.md`: `None` -> `4fe3e70428bfb4d01e4088a7f9f1a85a853dfe7ce0a126cf483cb0a7e433c0ee` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoMapLines.h`: `f90da3ce59a050abf637fbdac469f7d7f3dfbc7630c34d0baad94885a6474e56` -> `529b0a90733be7ff04e52d497e7588dfc717fcdd3727d7382b0bce029e8c962a` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoPublish.cpp`: `502958ec766a9b565091537f08cad9bd1f0426df050c4b0a37454dd9788ba394` -> `1d4d9fc9fb299cd3de2d8dfb317eb1fbb5f4735d59d6ef8d47c3bce0f37edec3` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoUserClient.cpp`: `a4c97f6fd0f1e6a099c2dd616a85522411caf49ab0a7f0f11eed925aa3c99b31` -> `d791dccfae54143c93e6aa7789db5ecca9c8422860dd002898ade3e8424b37a0` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoUserClient.h`: `b2616fd7766ee3ea2a342038d59e0f0043ded1b1cbb6ed173b8159f97a7e94ff` -> `b79a37aed76094cfeb044379a264ca6f0ffa352f7a77d4dec4cc889a494a90ec` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoVm.cpp`: `ab856a2060867b7240253f50268ccbae488d6de2a1a97c7a06993b79c083b647` -> `82958cb365238e3914abfc9400fa89a40deb812656942ccb7dcb841341c29122` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoVm.h`: `ead18060b91dc840d8abd2744e03f17c3f6b6f7c49082f3b2681ec15e9ba8e09` -> `baf6070aa9158af81161b9ceb42dd5e60be8534dc2afa7651f1b58c9aff38244` (Class A, `committed`)
- `drivers/PianoA830/adreno830/tests/run-host-tests.py`: `b7aba3ba8674b9d246b1316fac4acb4ff6befd41736ea53372c8540061cd3a42` -> `c3a61b1db374e7a555e2ab5a0a147f3d5171e38e139faabd7f0e1a5bac3e118f` (Class A, `committed`)
- `drivers/PianoA830/adreno830/tests/test_pagedvm.cpp`: `86d6b0214172fd22cd952dce1e9e832c5949d25bf56391ad8dbd734f7ed91c75` -> `544dadee501570cb22b02c3ab3f6513a1c08f15a4d32f9bdaea2dcd53de5d40f` (Class A, `committed`)
- `drivers/PianoA830/adreno830/tests/test_userclient.cpp`: `e11d9b848beb9e78975318c6ff4049492bedb6ad39957e123c248aca7e6f325c` -> `70d6b9999d7a27daf59ce2cd7b6ae9760a0780e73234d676c32b8e0614ecf041` (Class A, `committed`)
- `drivers/PianoA830/board/PianoA830.cpp`: `611290d34fc8c098b78de14de5e3584115a6a9fb9529ff233e6d0d5b6aa95f58` -> `59e695948606c7d059505f31595ad336730adf1d180545ddd47340e9233c61da` (Class A, `committed`)
- `k27/patches/k273/0018-vm-4k-free-page-and-compressor-reserve-parity.patch`: `None` -> `d4b075f14e8e806b1fbe74a9390ea58438d756989d2ab3bd9374466b154bbcc3` (Class A, `committed`)
- `k27/patches/k273/0019-vm-share-authenticated-cache-mappings-fixed-pac.patch`: `None` -> `c95fb4fd3f0b8778befad1df490860502e2a7521388d563d6ca953405c364c95` (Class A, `committed`)
- `k27/patches/k273/0020-vm-desktop-sizing-and-kva-bounded-compressor.patch`: `None` -> `8a60e7039880c601d902af8a37d20655e9e748a505e84683195f184764ac962c` (Class A, `committed`)
- `k27/patches/k273/README.md`: `fae34e502913f3f75fd7b3a532fb66af332f297cfb7ea6a12f9a7521bf2ce79c` -> `f1c41dad3fd86fc3c00d118417d61919c7a29253d7633f82ff60e8afcfd04828` (Class A, `committed`)
- `tooling/k27/vm-kva-policy/vm_compressor_kva_policy.h`: `None` -> `e00870bc650a2fb90278b66399cebba6b6ec39969a36d0b72c34b38bbb668a4c` (Class A, `committed`)
- `tools/tests/test_vm_kva_policy.py`: `None` -> `e33d4620ba8030399cc49ab58246a51b8374aa38701c8c8310d7a440a0d8edf8` (Class A, `committed`)

### 2026-12-23 Host Test SMMU Fault Callback & Arena Sizing Sync
- `items[test.kernel.test_userclient.cpp]` (`drivers/PianoA830/adreno830/tests/test_userclient.cpp`): `70d6b9999d7a27daf59ce2cd7b6ae9760a0780e73234d676c32b8e0614ecf041` -> `d9e1f802e7d675bd6dd3c7a32e610242d7aa4a592981e0d78727c69689a39409` (Class A, `committed`)
- `drivers/PianoA830/adreno830/tests/test_pagedvm.cpp`: `544dadee501570cb22b02c3ab3f6513a1c08f15a4d32f9bdaea2dcd53de5d40f` -> `ad910da0250d9e3fc1e586908a3c41f3b9374cdbbde10994bee04ca707f44047` (Class A, `committed`)

### 2026-12-23 K273 VM Patch Guard & 8 GiB Zone VA Sync
- `k27/patches/k273/0019-vm-share-authenticated-cache-mappings-fixed-pac.patch`: `c95fb4fd3f0b8778befad1df490960502e2a7521388d563d6ca953405c364c95` -> `cf8af12a6b250a51fa52f3717a6e3d8f8a6471551f9525c02d631e9a76ce394b` (Class A, `committed`)
- `k27/patches/k273/0020-vm-desktop-sizing-and-kva-bounded-compressor.patch`: `8a60e7039880c601d902af8a37d20655e9e748a505e84683195f184764ac962c` -> `d5d540e0b90171846933f535efdeb29d06482d3c366ec2d5294c905be5588855` (Class A, `committed`)
- `k27/patches/k273/README.md`: `f1c41dad3fd86fc3c00d118417d61919c7a29253d7633f82ff60e8afcfd04828` -> `8cccc5068b849ce5dc58bb3776b6a47297106e994391aba8543cfd16d8b99ce4` (Class A, `committed`)
- `tools/tests/test_vm_kva_policy.py`: `e33d4620ba8030399cc49ab58246a51b8374aa38701c8c8310d7a440a0d8edf8` -> `af901b32766ad917a570517e614f1311f8bfb29f746a9c4e18d6c04cb5d61299` (Class A, `committed`)

### 2026-12-23 `fix/low-risk-upstream` Low-Risk Batch Sync (on v0.7.2-rc1)
- `drivers/ARMPlatformStandIn/KeyStoreStandIn.cpp`: `0402616d59ba9d7ffcbfd37c3721193797506e2023fb7f65282c925a253d0183` -> `bf00b2ad18a64925ee865668dbd15fdcbbe4fdcf83be9dcc6fa069e9a5d4299d` (Class A, `committed`)
- `drivers/ARMPlatformStandIn/SoftAksKem.h`: `None` -> `76a5187a399ed049903c3d8a4bcbcc252a52629e5a0c918bbd3236fb2e4885be` (Class A, `committed`)
- `drivers/ARMPlatformStandIn/tests/keystore_test.cpp`: `2339c5c054abc37af454e6e18315ea0da6ba84b24f029c84339aba8a12f60e1b` -> `3c48e97f1e8af7838a883e78dd673f9e989e43681392e6e86f47fce507031a01` (Class A, `committed`)
- `drivers/ARMPlatformStandIn/tests/run-keystore-host.sh`: `a209ad6d422eb17ba8483d5354068ee845fa9116f1a3e7c82c43833d6d1e98d1` -> `a97d9c3e0fcadb117ac7319b90a4b5453c830bebb9e0f8eb2635758801663d6b` (Class A, `committed`)
- `drivers/ARMPlatformStandIn/tests/stubs/sys/errno.h`: `5125b92b0c1688e8ef8d4d28034a1439ee8fa8cafcc3dbc0cf862f3f86d9fd52` -> `e932432915c31fdf08aafaee6821a70261ce1b6276eef302c020d13643c243c4` (Class A, `committed`)
- `drivers/NativeUfs/NativeUfs.cpp`: `e269513c8aab95f63c892d295fce189fb45395e08c3d11fcd92aee05e678235d` -> `73a9602c58a3bc5859c748bb31b08754295002a7c5663ba6d77bcfcde8ad0b45` (Class A, `committed`)
- `drivers/NativeUfs/RootCommands.h`: `daf3973efe305225ea5f3dba464f91e78ea0a1f6208ee7fe9597f9e350121e5f` -> `c228fe9d713e98aa07f1feec88dad2906afc64395a4aad0592910610a6a4ecf6` (Class A, `committed`)
- `drivers/NativeUfs/tests/Bridge.h`: `205bda05eb2e6f65f273a32214f5a6d06423af26204d72b38a9d743aa62da581` -> `57beb77ac6114fda4c8422d008478dbfd24b73064fcc0653c636309d18fd0e47` (Class A, `committed`)
- `drivers/NativeUfs/tests/RootCommands.cpp`: `127912407ac7165ccf8105a20ca282b4c85e31f49f9188fd349e08f1864222b8` -> `d2908503abd918d0530cc7cb4c87f214e77ca1dde554f04cb82c3e4a6c4f72c5` (Class A, `committed`)
- `drivers/NativeUfs/tests/UfsModel.h`: `60b6c5b988b7bb6abe06fa8550154fc23df8af9c6313867fb8499000f74ee80f` -> `3b4f49c84ce302f019113c7b0c0e55ddd3f91f03bb68e01d9fa80603974da9dc` (Class A, `committed`)
- `drivers/PianoA830/adreno830/NativeAdrenoPublish.cpp`: `1d4d9fc9fb299cd3de2d8dfb317eb1fbb5f4735d59d6ef8d47c3bce0f37edec3` -> `6395112b72754bcd590025b8545197fe9ef145b5b0f65111f6a85bd69c76ff0d` (Class A, `committed`)
- `drivers/PianoA830/adreno830/tests/test_a830slumberguard.cpp`: `980c66b8035c0d2154692f1ee2f40c2c0ffe22ab600c4b8a8c3e1c61c2cc790d` -> `0f7d199a370aaaeea9a57e66e5f662065cb1f5cd5b9042b8a5eb3aba96a0130c` (Class A, `committed`)
- `drivers/PianoAudio/tests/audio_host.cpp`: `5d7201c1a2cb34f7d5d9a73b2d864a666b471cad4e7b65a2822729f9d43f3597` -> `4940f4b55edc93b14ea5ee17158e626a5636c1b60ae54ba697ca53a4cee4eae8` (Class A, `committed`)
- `drivers/PianoAuto/tests/ambient_host.cpp`: `648c637b6e5a8dca39ecd73b3298452b4b6f88bcff5e1f53b54a016ced8997c1` -> `3c8b3efad3ad54f8189ac47dc2776cdfe114520743e752308beec5bd8d3cd218` (Class A, `committed`)
- `drivers/PianoAuto/tests/run-host-tests.py`: `0b4d02b95ff4e6c91748317c856b5128cad4a3a04d402b39a41fd7fced7dbab2` -> `cd13edbbe13df687ef5937b8f5b47c94efaa80b1b59deba54271dfd4d4579bfa` (Class A, `committed`)
- `drivers/PianoDpu/DpuCursorYield.h`: `1dcd280e315387c2f18b76ee48d673bc3afa03f0d705e0d0c6a558895bc5a3a4` -> `ac1624e0b3003250261af3ce5295486c59f92627c622a77a0d8b184b21315bec` (Class A, `committed`)
- `drivers/PianoDpu/tests/dpu_cursor_yield_host.cpp`: `2b0b9ca2d5422e8c3cb3b7473aca2cf8947733662cb0b5ff1c4168ad4615bd7b` -> `62c03666fe90bf5915ee84708bfa26bab1b149ada5cf687a7516961ac30a0c6d` (Class A, `committed`)
- `drivers/PianoKeyboard/PianoClickpad.h`: `8eaeca53941d5f9f5548e22e698f0135eecbbf9678fc8c9894948ae48d344a62` -> `2d153417205984afad665b435452e8c3c77550b30ed86f2ba7624eee22ac1544` (Class A, `committed`)
- `drivers/PianoKeyboard/PianoDevAuth.cpp`: `None` -> `845ba00a300091feec732b0996edc6db8ea0a4a512c1223a54d71b2f07d1d348` (Class A, `committed`)
- `drivers/PianoKeyboard/PianoDevAuth.h`: `None` -> `2c47e7bce376e4ab1f345fb0e711b6a4d800af9fbc19e5af36235422bc103c32` (Class A, `committed`)
- `drivers/PianoKeyboard/PianoDevAuthSession.c`: `None` -> `8e54ca47b076e35505f2caddf5aac4d3ef18571534c73dc940a930e4e74a5e38` (Class A, `committed`)
- `drivers/PianoKeyboard/PianoDevAuthSession.h`: `None` -> `bf2ed537ad0d56e2bc8ce346544b63f24c6765f219b5b2a486b9ea164903e13e` (Class A, `committed`)
- `drivers/PianoKeyboard/PianoDevAuthVfs.c`: `None` -> `81dd1aff77e1b372dd88d57a143b69ecedb3883f23d0f12aef40ec6fb6d9c01e` (Class A, `committed`)
- `drivers/PianoKeyboard/PianoErofsSuper.h`: `None` -> `1910b8128976f91bd4c6acfcf5e4249ad0d433cd15241584153e6e4e05897249` (Class A, `committed`)
- `drivers/PianoKeyboard/PianoKeyboard.cpp`: `d8aad954fdb1c73f50111619e9d299221f880613fbf3e8af1e0d81ba9d2ff23e` -> `d325efc6be204c97dc942b15643cc1284b06dbd2659b3f2547c2d5a32331cd7f` (Class A, `committed`)
- `drivers/PianoKeyboard/PianoMt2.h`: `b5056ebebf319010436a587515debe6b2f5e7281d2bf30274c17d6e49c618c43` -> `171027fa080cead786cee0c9e2567946d7300dbaca0201e3afdf0173c36516f7` (Class A, `committed`)
- `drivers/PianoKeyboard/PianoQteeFs.c`: `None` -> `b7cd59ee0a512f4ddbfacce2aa8e729a5adf4ef1c756dd4f926483b86eefe555` (Class A, `committed`)
- `drivers/PianoKeyboard/PianoQteeFs.h`: `None` -> `460d3128e1e8c91d1c6e5067bb5175fc9c82e7b42afa7dea88ada43d8d276f4d` (Class A, `committed`)
- `drivers/PianoKeyboard/PianoRpmb.c`: `None` -> `dc06fc5bc5fd82ef5e7e6ec983fe6684cd6849183b77b4a4e963c4d634017e68` (Class A, `committed`)
- `drivers/PianoKeyboard/PianoRpmb.h`: `None` -> `5f10b18c931f1aafb08bbf83485abd8c20e28d1e8df8e588baddedeba34073e0` (Class A, `committed`)
- `drivers/PianoKeyboard/QcomTeeMsg.c`: `None` -> `8da35b3becffd36b95a3b4b66297c1a6cda68a416ae9f1b7ce89435ab07c3e13` (Class A, `committed`)
- `drivers/PianoKeyboard/QcomTeeMsg.h`: `None` -> `030da27dfab1923dabe97a980ef7acb0f8d94443985f00bb3c8c1afb47264986` (Class A, `committed`)
- `drivers/PianoKeyboard/UPSTREAM`: `c918eac08932eb74f8f9906d52d1c7aec5caaa7992970ee7d5b86896f609f24c` -> `9418a79fe3d61fca42602dfdb7bf308bf3013802a8c11cb8e8b4b812d15ecbc6` (Class A, `committed`)
- `drivers/PianoKeyboard/Wn8030Piano.h`: `5ba949731486c17b8340596f8c078b81cfa670f4d3779b41844610d73689083b` -> `84838ad38134edd0ce28f9fbc403add676545c7e32e44a259da825437f74696b` (Class A, `committed`)
- `drivers/PianoKeyboard/tests/devauth_host.cpp`: `None` -> `6fc7bd7de0727b4187cd590e2b9e261121ae6da8f06d0f13c53c361a251d88c6` (Class A, `committed`)
- `drivers/PianoKeyboard/tests/keyboard_host.cpp`: `41237f2a6394190a034cc69585ef1060dd2ced90ac1f59b7d71896c341949e58` -> `61e21f57bb040b47cf62346a6ea548ebb5346c88c2506ef3b2cfdd292d285d30` (Class A, `committed`)
- `drivers/PianoPower/BatteryHealthData.h`: `e7b7c4edd30b5acd35e44dfb0fabad4504967884a2c6fb7fbe47711437469ca0` -> `5e647930e2032e1b188327b85804e3acc030acd1e7b4cb8e3cbe256a81e46b62` (Class A, `committed`)
- `drivers/PianoPower/ChargeContract.h`: `669b7611897366041edb34526850eac5b9a8e65dc105e380861d9a2ef286b36d` -> `006d3ccb90dc7f78b7d9be66e250d9d94fa5afc5a30daf2c1e09ead06141f6ce` (Class A, `committed`)
- `drivers/PianoPower/ChargePolicy.c`: `5821ba2aa222250209a14a0d92e36d98e65e7b9b7b14c637336d40799e1f6587` -> `d7e9efb3df6fd91d2981616e7b07e476241bff3ab17cb378aa69ab2d7e1e56a4` (Class A, `committed`)
- `drivers/PianoPower/PianoBattery.cpp`: `a18ffebc414bde5e8c72713af59d0d906f1d6f0e46478e23601f25c604d9fad8` -> `650893d00df6c3a99181dc039385aeb97e4d7dbb3ea3d08869de95375b54ee40` (Class A, `committed`)
- `drivers/PianoPower/PianoPower.cpp`: `1d7e61f038a1652c310a0e3000c292ad3eb616f5dcc733cd93c661ea7f174c2f` -> `6ee227ea2aa1456ccec12f0b4bda32b7a206a8d6dd41b77a239ff1b621caffb1` (Class A, `committed`)
- `drivers/PianoPower/tests/battery_health_host.cpp`: `5ea1ec4942eb3f76f46470eb13345fb23a9e81de08263fa69355556309c7cfad` -> `6215a10b4b44f902c14fe0b765edaf791fa76568b238574151d4671ea948b311` (Class A, `committed`)
- `drivers/PianoPower/tests/contract_host.cpp`: `8425f942e8a8b9a02c23e31fd6493ef881e29d38ec5b0a11c75d4ef124503496` -> `0e21ee965e7ce08588de3e12644a9b35610582bd66f462a71b4900773af51822` (Class A, `committed`)
- `drivers/PianoPower/tests/policy_host.cpp`: `28503c23eaed30de9c148244ebf326cd91b3e8f1684882dacdd9ba119d11a6f8` -> `e9a61f58d21e720917ca7fd1991d7ca4bcdec8a3ca502c22e63f400a102da2d0` (Class A, `committed`)
- `drivers/PianoSensors/PersistExt4Ro.h`: `81187580c5eb6ecf7972627637494fb19b533abfda3b786142d8ec49f08d0efa` -> `971a52213f9074b4b8f09153a642808355ef6f9fe6225b7ff2edb47c1cebeb7b` (Class A, `committed`)
- `drivers/PianoSensors/tests/persist_ext4_ro_host.cpp`: `f359830d6b20503c13314db0a215de273bd07ce99da8ce4bf18fbad7fc902d7c` -> `bec17dc6112353646f9a400c64f21f7919110074f8588e23544de922f9af20bb` (Class A, `committed`)
- `drivers/PianoVideo/PianoVideo.cpp`: `1e00b934c18d945c677d75c38ba01355a28745ba5567f94a8399f7e61d27a8c8` -> `ba53eeae2a9eb086496dd740f7977b9255784afe44e719f0a13bbaf94475ac25` (Class A, `committed`)
- `drivers/PianoVideo/VideoEncGeometry.h`: `ec165d487ba36320b8dc4dd1d45c95b7c0c21d23057a3e4ca3bb7bc68efbed4d` -> `39263d9c9a6405a267b2db7cbc1e536a629a56f54dbffd2fccf53c281b6495bb` (Class A, `committed`)
- `drivers/PianoVideo/VideoEncSession.h`: `e3e04df415a0a8fac0cc147a788bfc086865e68b9889ab1cf6d81e8b7af45123` -> `8e7ae4a3937ec9cdd1438f96a7e8ec8944491a8df7a2a44676fcb921172e7bf5` (Class A, `committed`)
- `drivers/PianoVideo/tests/enc_host.cpp`: `9eb48d0cf7f13b730fc2a8480817be0469957593e7b509f50af9c6e37f042399` -> `842e6b3820d44f408f09cb24475c781fd9ca1c1d99aec40dffff1adbb95f8738` (Class A, `committed`)
- `drivers/PianoVideo/tests/run-bringup-host.sh`: `0c4f600dddff2f35ac76b776e6f752a4f9426b8f31a89e4d1dc40cd4ac4e9cb3` -> `f05b8d4fbbf3a2df3f295bcdad464a98fb38c1feb4fe94a24e363078432ff9d9` (Class A, `committed`)
- `drivers/PianoVideo/tests/vt_serializer_host.mm`: `08f599956d360022260ea85915efaf306b43b5c04d0b684a7edb84b7d6585e8e` -> `a0c066c81e47819db8a3fa6c9e0cf1609f491e07a1c1dbb402af7202a8b355a0` (Class A, `committed`)
- `drivers/include/PianoDio4485Mux.h`: `a260a43feb5e1ff8dbf9e478918dab41ad3288a14b5840222e88742c38d2e644` -> `03958873a8559c67fcca8aaac26d0ee68239f96e34b72a4f29a48c9614e8fe40` (Class A, `committed`)
- `drivers/include/PianoScmLock.h`: `8c7a3a3f28149aa72a130ae3b591e9f5f73255634e2df05d6a0e9c4e19a99227` -> `09b8c55925ccebcbe5e46ea310df9dac157b99c70cd6988377a10a7965582fde` (Class A, `committed`)
- `k27/patches/k273-kc/0002-kc-keep-acm-topcase-and-bt-hid.patch`: `None` -> `b9b6662cce8d7be1265dbe3ca97ffd6c2f8f16919928b831ae51c61b56053805` (Class A, `committed`)
- `k27/patches/k273/0021-k273-launch-constraint-data-getters.patch`: `None` -> `fb6800203c21fe444ffa32d011b066c3241a4fef5ebd411229d03aaa544cb027` (Class A, `committed`)
- `k27/patches/k273/0022-k273-dt-platform-preserve-nvram-options.patch`: `None` -> `992a25c2c20e7488278509e0b46d668c96cf0089a9cc67a2bac0c9726f0ddba9` (Class A, `committed`)
- `k27/patches/k273/README.md`: `8cccc5068b849ce5dc58bb3776b6a47297106e994391aba8543cfd16d8b99ce4` -> `8f036cf20668fcb10707ca597791916eea06191e5d408215aac3847db9018dc3` (Class A, `committed`)
- `tooling/k27/build-native-piano-a830.sh`: `b3806278248ed374fdb681234645c87a00fa188a7cec75185209c2412ab041fe` -> `7ca77263f3b344e6f86f969864a82734bb302b78bf66c16176db66db3e73aed5` (Class A, `committed`)
- `tooling/k27/build-native-piano-dwc3.sh`: `38c91bcb289231f90cd62051444112e3aa909f4586155bf7393898005bf6a26d` -> `bd8aff40a8ccf16513ca99276c31a358cf2eb00eddc5c9bedcde71d250dc958f` (Class A, `committed`)
- `tooling/k27/build-native-piano-keyboard.sh`: `0ed6424985a8bbbe6dbfeb6c7d95531039b880ca5db744151293b9f08b7dfad0` -> `68b65a70108f3af70b2cfe780690ccf644d2f4298c5f078f08a6bf99eb74c888` (Class A, `committed`)
- `tooling/k27/build-native-piano-power.sh`: `e4955dc82e762a06941729a90a3d46010d77ad515f898676906944395e326dc9` -> `472b0dd4480766f88ca23b316f499ae715017f8f0a82c43dd781e92e10aee1b6` (Class A, `committed`)
- `tooling/k27/build-native-piano-usbhost.sh`: `6b5655555cd7398922fc60f84db1505c031bb0bd6769a8adc35eb3484bc28505` -> `d483489c34a78b078297fb8847f819b58a5c87964998ac7be5e09b7e34685dce` (Class A, `committed`)
- `tooling/k27/build-native-piano-video.sh`: `c658655cd7f38b0cccf5fe4e3575bfd9a49c627293f2c34719e222baff39e679` -> `e415b4c472ad670bacf424f0f94c143c6d54b2eb971db10da291f40601d77b08` (Class A, `committed`)
- `tooling/k27/kext/PianoKeyboard.json`: `d2eb51662b50f445db40708807100dbef0cbbe64a0072e24627e63e9d95bf476` -> `53947e32f7c863d8f57768903d0bf9af23677db58779755635f89e7dc681bbfc` (Class A, `committed`)
- `tooling/native/bt-preflight-grade.py`: `0e0be9219853f54cd0061cc199757e7bbf4446bbc144f3102b49b796f6191c2f` -> `4695882a55cd35bcaa7cf3f555dfa55ba7b198b2d8d69d3826491b39cd8aacb0` (Class A, `committed`)
- `tools/check-piano-adt-invariants.py`: `ff2e4c76574e33343c4ce3994eeff08a02e9295565f29fe9113cbd1aae4faa6a` -> `d7762cd5a395c3b048e89348456cf8b674b4d63059788f661ce287f2456f2d76` (Class A, `committed`)
- `tools/tests/test_adt_boot_gate.py`: `e49abed7037cdff5495a7fa02ecfdb35e9179423fa49fddef747a16cec727ef8` -> `a33afa0fbd14e9e7daf24625126be540bf1da5f4c03f7943673141b4af5a2d63` (Class A, `committed`)
