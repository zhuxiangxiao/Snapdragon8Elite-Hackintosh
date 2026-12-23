# Tester persistent-disk paths and a single auto-adapting package

TASK-TESTKIT-002. Read-only assessment. **Hard constraints:** do not
touch partitions; never touch the `windows` partition #37 (150 GB,
reserved for Windows, not installed) — detection may only read its
label and boundaries, and every plan must exclude it explicitly.
Paths B/C below are document-only later options.

## 0. Boot chain on the user's device (corrected)

The device boots with **UniXNU, not SunUEFI**. `sunuefi_esp` /
`sunuefi_root` and the `7.3.3-piano-sunuefi` kernel name are
leftovers of the SunUEFI installation (github.com/slwyts/Project-SunUEFI);
the active chain is:

```
XBL → ABL (slot A) → boot_a: BootShim + UniXNU FD → UniXNU menu
  (unixnu.toml) → entry → DarwinBoot → k27 XNU (macOS)
                     → Linux EFI stub (Debian) → action (Android)
```

Evidence: `efibootmgr` Boot0000 `UniXNU` (FvVol/FvFile, current);
backup `esp-unixnu-v6-20261215-224432/unixnu.toml` (the live
`/boot/efi` is not readable without sudo — `sudo -n` requires a
password; not escalated). Menu entries:

| Entry | Type | Payload | Notes |
|---|---|---|---|
| `macOS` | `xnu` | `Payloads/kernel.macho` | `native-ufs-root-part=macos`, `data-store-lba=117005114`, `data-volatile-mib=3072`, `data-persist=2`, `smp=1` |
| `MiOS` | `action` | — | returns to Android (ABL/GKI) |
| `Linux` | `linux` | `Linux/vmlinuz` | `piano.root=LABEL=PIANOROOT`, ext4 |
| `Windows` | `efi` | `\EFI\Microsoft\Boot\bootmgfw.efi` | **reserved, not installed** |

The `unixnu.toml` and payloads live on the vfat ESP (#35
`sunuefi_esp`) by the same layout as the upstream ESP design
(`EFI/UniXNU/unixnu.toml`, `EFI/UniXNU/Payloads/`); live confirmation
was blocked by permissions, so this is recorded as backup-evidenced,
not live-verified.

## 1. Single package auto-adaptation (priority)

### 1.1 Where sizes are hard-coded today

| Size | Where | Value today |
|---|---|---|
| XNU memory window | `tooling/adt/make-piano-adt.py --ram-window` (2 MiB steps, 256 MiB–13 GiB); validated by `tooling/adt/check-ram-window.py` (`DARWIN_WINDOW_MAX = 0x340000000` = 13 GiB, `OLD_MAX = 0x200000000` = 8 GiB) | fixed per build; 13 GiB for the 24 GB unit |
| Extra RAM | ADT placeholder `/chosen/piano-extra-ram` (`tooling/adt/adt_extra_ram.py`), `piano-extra-ram-stage` bootarg | build-time `--extra-ram` |
| Volatile Data disk | bootarg `data-volatile-mib=3072`, `data-volatile-reserve-mib=1024` (backup unixnu.toml) | fixed per entry |
| GPU windows | `tooling/k27/gen-piano-gpu-inputs.py` — generated against the boot DT / KGSL window (`WINDOW_GPU`, `WINDOW_LLCC`) | fixed per device DTB |
| Store LBA | bootarg `data-store-lba=117005114`; `store_first(257780730, store_blocks)` in fix14-era `common.py` | **absolute LBA of this device's `macos` end** |
| Root partition | bootarg `native-ufs-root-part=macos` | **already by name** |

### 1.2 RAM adaptation

**Boot-time detection (A):** the FD reads the UEFI memory map,
DarwinBoot/ADT generation picks the largest window ≤
`DARWIN_WINDOW_MAX` that fits, and `piano-extra-ram` covers the
rest. Code involved: FD memory handling (`tooling/firmware/`),
`make-piano-adt.py` / `check-ram-window.py`, DarwinBoot
(`firmware/patches/darwinboot/0001`), kernel memory nodes.
Effort: 2–3 weeks + qualification on 12/16 GB units. Risk: a wrong
auto-window hangs boot with no fallback; GPU windows are DTB-fixed
and must stay below the window.

**Detect + re-parameterize (B):** the package ships one generic
image plus a read-only `detect` script (reads `/proc/meminfo` and
the GPT). The install step patches the ADT `--ram-window` and the
`data-volatile-mib` bootarg for the detected RAM — no recompilation
(`build-ram-images.py` / `build-esp.py` already take these as
parameters). Effort: ~1 week. Risk confined to parameter errors,
rejectable by `check-ram-window.py` before any write.

**Volatile mode on 12 GB:** the seed is 82,857,216 bytes packed
(sparse; nonzero pages only ≈ 20k pages ≈ 82.9 MB held in RAM by
`SeedDisk`), plus the XNU window and the 3 GiB volatile disk. With
the 8 GiB `OLD_MAX` window + 3 GiB volatile disk + ~83 MB seed,
12 GB fits with headroom. The 13 GiB window does **not** fit 12 GB
— so 12 GB needs the 8 GiB window (or smaller), which approach B
selects automatically.

### 1.3 Storage adaptation

`native-ufs-root-part=macos` already finds the partition by name.
The remaining device-specific value is `data-store-lba`. Two fixes:

- **Boot-time (A):** `native_ufs_store_open` reads the GPT, finds
  the named partition's end LBA, and computes
  `store_first(end, store_blocks)` itself; `data-store-lba` becomes
  optional. Code: `package/NativeUfs` (store open), `store_first` /
  `check_store_size` (`tooling/persist/common.py`). Effort: ~1 week
  of kernel work + qualification. Risk: GPT parse in the driver
  must never pick the wrong partition (label match required,
  `windows` explicitly excluded).
- **Detect step (B):** `detect` computes `data-store-lba` from the
  detected `macos` boundaries and writes it into the bootargs;
  `check_store_size` validates before any write. Effort: days.
  Risk: parameter-only, guarded.

### 1.4 Recommendation

**Approach B now** (generic image + read-only `detect` +
re-parameterization, no recompilation) for both RAM and storage:
it reuses existing build parameters, is testable without new
hardware, and fits the reproducible build (detect output is a
recorded input). **Approach A later** only for the NativeUfs
GPT-label store lookup, once 12/16 GB units exist for
qualification; keep absolute-LBA bootargs as the explicit
fallback. `detect-layout.py` must refuse any plan that touches
`windows` #37 or any partition other than the named `macos` one.

## 2. Tester paths (B/C are document-only later options)

### (A) Volatile, zero writes — the only path offered now

- **Prerequisites:** stock HyperOS, `fastboot`, a RAM image
  (`build-ram-images.py --seed <staged seed> --trust <trust>`,
  `data-persist=0`). Approach B's `detect` selects the RAM window
  (13 GiB / 8 GiB / smaller).
- **Partitions written:** none. `fastboot boot` only.
- **Risks:** none to data.

### (B) RAM boot + persistent Data store on the tester's `macos` partition — later option

- **Prerequisites:** a GPT partition labelled `macos` created by the
  tester manually (backup first; partitioning is never automated
  in the default scripts), staged seed + trustcache, `detect`
  computing `data-store-lba` from the detected boundaries.
- **Partitions written:** only the `macos` store window.
  `windows` #37 is excluded explicitly.
- **Parameters:** `native-ufs-root-part=macos`,
  `data-store-lba=<computed>`, `data-persist=2`,
  `data-store-concurrent=1`. `data-store-replace` forbidden by
  default.

### (C) Full install (UniXNU menu + `macos` partition, triple/quadruple boot) — later option

- **Prerequisites:** UniXNU FD in `boot_a` (BootShim + FD), ESP
  #35 with `unixnu.toml` + payloads, a `macos` partition.
- **Partitions written:** `boot_a`, ESP #35, `macos`. `boot_b`,
  `userdata`, `super`, `metadata`, `windows` #37 untouched.
- **Risks:** `boot_a` rewrite is the highest-risk step; rollback
  via the preserved stock `boot_a` backup.

## 3. Capacity × RAM compatibility matrix

Assessment only; only 24 GB / 1 TB is qualified. Volatile (A)
needs no `macos` partition at any capacity.

| RAM | 256 GB | 512 GB | 1 TB |
|---|---|---|---|
| 24 GB | Plausible: `macos` ~120–160 GB; untested | Plausible; untested | **Proven** (fix14-21g) |
| 16 GB | 8 GiB window via B; untested | 8 GiB window via B; untested | 8 GiB window via B; untested |
| 12 GB | 8 GiB (or smaller) window + 3 GiB volatile fits; untested | Same | Same |

## 4. Mac-only steps and Linux replacements

Testers do not build; the package ships prebuilt artifacts:

| Step | Mac-only today | Linux replacement |
|---|---|---|
| Seed staging (`stage-soft-metal.py` APFS mount) | Mac | `stage.py --live` ESP layer (pure Python); seed shipped prebuilt |
| FD build | No — built on Debian Linux | None needed |
| Trustcache (`trust_bundle`) | No — pure Python | None needed |
| AVB signing | No — Debian | None needed |
| RAM image / ESP build | No — Debian | None needed |

## 5. Remaining gaps

1. `detect` script and parameter-patching tooling do not exist yet.
2. Live ESP contents unconfirmed (permission; `sudo -n` needs a
   password) — backup-evidenced only.
3. 12/16 GB window qualification has no hardware evidence yet.
4. OS4.0.5 partition layout unverified.
