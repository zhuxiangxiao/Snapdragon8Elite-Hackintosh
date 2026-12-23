# ADR-001: Single-Volume `PianoSystem (S)` + In-Place `Data (D)` APFS Volume Group

- **Status**: Accepted (Target: `v13.19`)
- **Date**: 2026-12-07
- **Deciders**: `piano-macos` maintainers

---

## Context

In `v13.18`, APFS container `disk3` hosts three role-less volumes (`No Volume Groups`):
- `disk3s1`: writable `Data` (`/System/Volumes/Data`, 536 GiB, `OS Can Be Installed: Yes`)
- `disk3s2`: `PianoOS` (actual kernel `MNT_ROOTFS`)
- `disk3s3`: `PianoSystemOS` (read-only `MNT_UNION` overlay at `/`, `Volume Read-Only: Yes`, `OS Can Be Installed: No`)

Because `/` is a read-only 2-layer `MNT_UNION` without APFS System/Data roles or a Volume Group:
1. `Install.framework` / `DiskManagement` cannot map `/` to `/System/Volumes/Data`, so any `.pkg` with `rootVolumeOnly="true"` (such as `RecognizeMe-1.3.0.pkg`) sees zero eligible targets (`"你不能在此位置安装"`).
2. `CacheDelete` hits `GetAPFSVolumeRole error` and reports `SYS: 0`, keeping Storage Settings stuck calculating `"macOS"` / `"系统数据"`.

Research (upstream `Droid-VM/macOS-DroidVM` `docs/k27-real-disk-layout-plan.md`, commit `59ba19d7`) also confirmed two critical hazards to avoid:
- **Do NOT add `S`/`D` roles on top of the 2-layer `MNT_UNION`**: `apfs.kext` checks the real `MNT_ROOTFS` (`PianoOS`), not the union mount, causing `nx_volume_group_update` conflicts.
- **Do NOT mount `/` RW or strip `MNT_RDONLY`**: breaks `native_owner_cache_prepare()` or causes `installd` to fail with `EROFS` on `/`.

---

## Decision

Adopt the proven **Droid-VM P1+P2 in-place Volume Group layout** with zero data loss and full rollback to `v13.18`:

1. Keep existing `disk3s1` (`Data`) **untouched in place**; assign Data role via `diskutil apfs changeVolumeRole disk3s1 D`.
2. Create a merged single System volume `PianoSystem` in `disk3` linked at creation time (`diskutil apfs addVolume disk3 APFS PianoSystem -role S -groupWith disk3s1 -nomount`), populate it (~20 GiB) from the merged `/` union (keeping `/sbin/mount` and `/sbin/fsck` shims), and leave `PianoOS` (`disk3s2`) and `PianoSystemOS` (`disk3s3`) intact.
3. Add a ~40-line backwards-compatible XNU boot patch: when `/chosen/owner-systemos-uuid` is absent, skip the SystemOS union mount and publish a single-UUID boot manifest while keeping `native_owner_data_prepare()`, 10 kernel firmlinks, and `union-hide-lower=1` (`virt_preboot_hidden` protection for `init_featureflags --boot`).
4. Add `PianoSystem`'s UUID to `/etc/fstab` (`ro,noauto`) and validate first purely via **RAM `fastboot boot`**.

---

## Consequences

- **Positive**: `apfs.kext` natively sees `PianoSystem (S) + Data (D)` in a single Volume Group, sets `vfs.generic.apfs.rosp = 2`, unifies `st_dev`, fixes `DMAPFS dataVolumePathGivenSystemPath:@"/"`, unblocks GUI & CLI `rootVolumeOnly="true"` `.pkg` installers, and enables proper System/Data split in Storage Settings.
- **Safety / Rollback**: `Data` files are never copied or reformatted; keeping `PianoOS` and `PianoSystemOS` means `v13.18` remains instantly bootable. Prior to metadata changes, run `fsck_apfs -n` and back up critical `/Users/piano` data.
