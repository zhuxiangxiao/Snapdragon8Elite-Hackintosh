# Single-package delivery: decision and actual steps

TASK-TESTKIT-003, follow-up to `PERSISTENT-DISK.md` §1. Read-only
assessment; no partitions touched, `windows` #37 never touched.
Volatile path (A) only for tester steps.

## 1. Window discrepancy — settled

| Artifact | Window evidence |
|---|---|
| fix14-21g `7a925377` | `out/k27/fix14-21g-piano-k27.adt` (74,856 B) contains `0x540000000` (21 GiB); `0x340000000` and `0x200000000` are **absent** |
| candidate-r2 (`b2d23c32`) | macOS image not found in the checked trees (`out/bo-lifetime-r2-candidate/ram/` holds only the UEFI image `dc7969f9…`); presumed same 21 GiB ADT lineage, **unverified** |

**Conclusion: the 24 GB device really runs a 21 GiB XNU window.**
`tooling/adt/check-ram-window.py` and `common.py` currently cap
`DARWIN_WINDOW_MAX` at `0x340000000` (13 GiB) — restoring the
21 GiB cap for 24 GB builds is required; do not shrink the user's
window. The fix14-era `0x540000000` in `STORE-GUARD.md` is correct.

## 2. What "one package" contains

RAM- or capacity-dependent fields in a RAM image:

| Field | Where | RAM/capacity dependent? |
|---|---|---|
| ADT memory window (`dram-size`) | `Payloads/kernel.macho.adt` in the FAT ramdisk | **RAM** — `--ram-window` |
| ADT `piano-extra-ram` placeholder | same ADT | RAM (`--extra-ram`) |
| Bootargs `data-volatile-mib`, `data-volatile-reserve-mib` | `unixnu.toml` entry / image cmdline | RAM |
| Bootargs `data-store-lba`, `native-ufs-root-part` | `unixnu.toml` entry | **capacity** (persistent only; volatile ignores them) |
| FD, DTB, trustcache, KC, seed | kernel field / FAT payload | **No** — identical for all RAM sizes |

So only the ADT window and two bootargs vary by RAM; persistent
`data-store-lba` varies by capacity and is irrelevant in volatile
mode.

### Delivery shapes

**(i) One image + repack tool.** A pure-Python tool rewrites the
ADT window and bootargs inside the FAT ramdisk. `build-ram-images.py`
/ `boot_args.py` / `make-piano-adt.py` are pure Python and could be
split into a standalone repack tool for Windows/macOS/Linux PCs.
`fastboot boot` on an unlocked device needs **no AVB signature**
(signing matters only for `fastboot flash`), and the result can be
checked with `verify-ram-images.py`. Risk: MTOO/FAT rewriting and
payload-hash bookkeeping inside the image are fiddly; a repack bug
produces an image that boots to a black screen.

**(ii) Pre-built variants + auto-select script (recommended).**
Debian builds 12/16/24 GB variants ahead of time (same KC, FD,
DTB, trustcache, seed; only `--ram-window` and the volatile bootargs
differ). A small script reads the RAM size and picks one. Sizes
(measured from fix14-21g): macOS RAM image 224,698,368 B
(~214 MiB); UEFI-only image 11,837,440 B (~11.3 MiB). Three variants
≈ 644 MiB + one UEFI image ≈ **655 MiB total**. Reliability is
highest: every shipped image is built and verified on Debian
(`verify-ram-images.py`), nothing is rewritten on the tester's PC.

**(iii) Boot-time auto-detection.** Long-term direction only
(`PERSISTENT-DISK.md` §1.4): FD reads the UEFI memory map,
NativeUfs finds the store by GPT label. Not in this package.

**Recommendation: shape (ii)** — pre-built variants + auto-select
script, single entry point `install-volatile.py`. It is the most
reliable in practice and keeps all rewriting on the build side.

## 3. How the tester gets RAM and capacity

- **Volatile mode needs neither.** No capacity is used at all
  (`data-persist=0`); the script may default to the safe 8 GiB
  window, which fits 12 GB and up.
- **RAM (when needed):** `adb shell cat /proc/meminfo`
  (`MemTotal`) is reliable. `fastboot getvar all` exposes
  `partition-size:*`, `version-bootloader` and similar on Xiaomi
  ABL, but a standardized DDR/RAM size variable is **not**
  guaranteed across ABL versions — do not depend on it.
- **Capacity (persistent paths only, later):** `adb shell`
  (`cat /sys/block/sda/size`, `sgdisk -p`) or `fastboot getvar
  partition-size:macos` where available; never write.

## 4. Tester steps (volatile path A)

1. **Prerequisites:** Xiaomi Pad 8 Pro on OS3.0.303.0 or OS4.0.5,
   bootloader unlocked, a PC with `fastboot` and `adb` (drivers
   installed), USB cable, and the package downloaded.
2. **Run the entry script:** `python3 install-volatile.py`
   (Python 3 only; no other dependencies). It reads the RAM size
   via `adb` if available, picks the matching pre-built variant
   (24 GB → 21 GiB window; 16 GB → 13 GiB; 12 GB → 8 GiB),
   verifies the image SHA-256 against the package manifest, and
   prints the `fastboot boot` command.
3. **Boot:** `fastboot boot boot-piano-macos-ram-<variant>.img`.
4. **Success looks like:** the UniXNU menu appears, then the
   macOS login screen (desktop, pointer, touch work). First boot
   takes a few minutes.
5. **Back to Android:** power off and power on normally (no
   `fastboot flash` was ever used; the device is untouched), or
   use the menu's Android entry.
6. **Feedback:** open a GitHub Issue from the template in the
   package: OS version, RAM size, image variant SHA-256, console
   log if available.

## 5. Lead/Debian-side build steps

1. Build the FD, KC, trustcache and staged seed once (existing
   `tooling/` pipeline, Debian Linux only).
2. For each RAM variant (24/16/12 GB): run `build-ram-images.py`
   with the corresponding `make-piano-adt.py --ram-window`
   (21 GiB / 13 GiB / 8 GiB) and `data-volatile-mib` (3072 / 3072 /
   2048), `PIANO_DATA_PERSIST=0`.
3. Run `verify-ram-images.py` on every image; record SHA-256s in
   `manifest.json` with the RAM class and window.
4. Package: three images + UEFI image + `install-volatile.py` +
   Issue template + this document. Publish the manifest hash
   out-of-band.

## 6. Effort and risks

| Item | Effort |
|---|---|
| `install-volatile.py` (adb RAM read, variant pick, hash verify) | ~2 days |
| Three-variant Debian build + verification runbook | ~1 day |
| 12/16 GB window qualification on real hardware | hardware-dependent (not yet available) |

**Risks:** 12/16 GB window values are unqualified (only 24 GB /
21 GiB is proven); `adb` may be unavailable on some testers (fall
back to the 8 GiB variant); OS4.0.5 layout unverified; the repack
shape (i) is rejected for now because a PC-side rewrite bug is
harder to diagnose than a pre-verified image.
