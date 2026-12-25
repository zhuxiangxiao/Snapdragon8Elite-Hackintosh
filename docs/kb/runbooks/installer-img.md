# Runbook: On-Device `installer.img` & Native APFS Volume Group

End-to-end reference for building, packaging, verifying, and operating the
zero-PC `installer.img` and native APFS Volume Group (`PianoSystem (S)` +
`Data (D)`) architecture on Xiaomi Pad 8 Pro (`piano`, SM8750, macOS 27.3
`26C5035r`).

## 1. Prerequisites & External Locks

- All compilation, kernel-collection linking, Mach-O 4K signing, and image
  packaging run on the Debian Linux build host (`piano-debian`) or CI
  container — never on macOS.
- External binary/source pins live strictly in lockfiles (zero binaries in Git):
  - `pins/installer.lock.toml` — `xiaomipad-8pro-mainline` Linux 7.4 `Image`,
    `piano.dtb`, `piano-thp`, `apfs.ko` / `socinfo.ko`, `ipsw`, `lzfse`,
    `avbtool.py` (`1.3.0`), `apfsprogs` (`mkfs.apfs`, `apfsck`), and Ubuntu
    24.04 (`noble` arm64) minimal packages.
  - `pins/installer-ui.lock.toml` — `lvgl` `v9.2.2`, `cJSON` `v1.7.18`, and
    `NotoSansCJKsc-Regular.otf` `Sans2.004` (fetched into `out/installer-ui-cache/`).

## 2. Build & Package (Linux Build Host)

1. **Build the LVGL installer UI** (or run the local `--host` regression suite):

   ```sh
   bash boot/installer/ui/build --host
   ```

2. **Build `installer.img` (hard limit `<= 96 MiB` / `100,663,296` bytes)**:

   ```sh
   python3 tools/installer-build --lock pins/installer.lock.toml --out out/installer.img
   ```

   Enforces the Android `boot_img_hdr_v2` layout, `<= 100,663,296` B size gate,
   binary probe gate (`/init`, `sgdisk`, `mkfs.fat`, `mkfs.apfs`, `apfsck`,
   `zstd`, `wpa_supplicant`, `piano-thp`, `piano-installer-ui`, `piano-setup`,
   `piano-net`, `piano-self-image`, `ipsw`, `lzfse`, `dtc`/`fdtput`, `apfs.ko`),
   and zero proprietary firmware blobs inside the image.

3. **Pack the pure-OSS Release bundle**:

   ```sh
   python3 tools/installer-pack --out out/piano-macos-release.tar.zst
   ```

   Includes the XNU 27.3 kernel, decoupled native kexts (zero `NativeRamBlock`),
   precompiled 4K-signed OSS userland, `UEFI_BOOT` v4, `selector.bin`, KC
   builder scripts, and `manifest.json` / `release.json`.

## 3. On-Device Execution & Safety Rules

- **Booting the installer**: always use `fastboot boot installer.img` (or the
  ESP `Installer` entry staged by `boot/installer/piano-self-image`). Developer
  test boots never use `fastboot flash`.
- **Read-only stock extraction**: `boot/installer/init` locks `/dev/sda`
  read-only (`blockdev --setro /dev/sda`) while `boot/installer/extract-stock.py`
  extracts touch, Wi-Fi, GPU, audio, video, CDSP (`dsp_a`), and sensor/MAC
  (`persist`) assets, emitting `/run/piano/thp-calibration.json` (with BOE
  `invert_y: true`) and `/run/piano/touch_cal.bin` (`PTCHCAL1`).
- **Dual-mode GPT planner (`tooling/installer/layout.py`)**:
  - **Mode A (clean stock GPT)**: offers `macOS + HyperOS`,
    `macOS + HyperOS + Linux`, and `Pure macOS` presets creating `macos_esp`
    (`1024 MiB`) + `macos` (`>= 40 GiB`).
  - **Mode B (existing `macos`/ESP or `windows` #37 detected)**: strictly
    read-only on GPT boundaries; never modifies `windows`, Android, or Linux
    partitions.
- **Combined `boot_a` & recovery (`tooling/installer/boot_slot.py`)**:
  - Atomically backs up all 6 LUN GPTs plus `boot_a`, `init_boot_a`, and
    `vendor_boot_a` to `EFI/piano-installer/backup/` with SHA-256 manifest.
  - Repacks via `tooling/switch/pack-selector.py` (`<= 95 MiB` `UNSIGNED_LIMIT`),
    signs with device RSA-4096 key via `avbtool.py 1.3.0`, verifies SHA-256
    read-back, and sets GPT `boot_a` attribute `0x7F`.
  - `restore-android` restores the stock images/GPTs and clears `sdam@7100`.
- **Two-stage `macos` disk staging (`tooling/installer/stage_release.py`)**:
  - Stage 1 uses a tail `ext4` scratch on `macos` to decrypt `OS.dmg.aea` /
    `SystemOS.dmg.aea` (`ipsw`) and `kernelcache` (`lzfse`) without multi-GiB
    `tmpfs` usage.
  - Stage 2 populates `PianoSystem (S)` + `Data (D)` via `apfs-add-volumes.py`,
    deletes the tail scratch, expands the APFS container via
    `grow-data-store.py`, verifies with `apfsck`, generates identity +
    `--memory-adoption` ADT, links `kernel.macho` + trustcache, stages
    `EFI/UniXNU/firmware/`, and runs `check-kc-gates.py --esp-dir ...` 6/6.

## 4. Verification Gates

```sh
python3 -m unittest discover -s tools/tests -q
python3 tools/check-kc-gates.py --esp-dir <ESP_MOUNT>/EFI/UniXNU --kc-log <kc_log> --expect-bundle-cdhash <cdhash>
python3 tools/repro-check.py --public
python3 tools/check-oss-parity.py
python3 tools/check-oss-buildability.py --ref HEAD
python3 tools/check-kb-sync.py
python3 scripts/ci/privacy-scan.py --diff HEAD
python3 scripts/ci/test-doc-links.py
```
