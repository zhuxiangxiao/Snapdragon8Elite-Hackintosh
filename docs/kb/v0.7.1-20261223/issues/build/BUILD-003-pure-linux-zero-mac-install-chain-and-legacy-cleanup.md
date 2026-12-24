# BUILD-003: Pure-Linux zero-Mac install chain, dynamic GPT, and legacy macOS script removal

- **ID**: `BUILD-003`
- **Domain**: `build`
- **Status**: `resolved`
- **Snapshot**: `v0.7.1-20261223`
- **Date**: `2026-12-23`

## Summary

Eliminated all remaining macOS build-host dependencies so any user with only a
Windows PC and a Bootloader-unlocked Xiaomi Pad 8 Pro (running dual-boot Debian)
can unpack Apple's 27.3 IPSW, extract `MacOSX.sdk`, build `systemos.img`,
`scratch-data.img`, `root.img`, standalone TrustCache, kernel, UEFI FD, kexts,
Metal V2, KC, and 120 Hz RAM boot images 100% on glibc Linux across all RAM
(12 / 16 / 24 GB) and UFS (256 GB / 512 GB / 1 TB) tiers. Removed all 16 legacy
macOS-only host scripts from the repository.

## Root Cause (Previous Gaps)

1. `tooling/k273/decrypt-aea.py` invoked `/usr/bin/aea` (macOS 13+ only).
2. `tooling/k273/decompress-kernelcache.py` invoked `/usr/bin/compression_tool`.
3. `tooling/k273/make-systemos.sh` depended on `hdiutil`, `newfs_apfs`,
   `diskutil`, and `ditto --hfsCompression` (6144 MiB compressed image, too small
   for Linux `apfs-dkms` uncompressed 8.21 GiB payload).
4. `tooling/k273/make-root-image.sh` hardcoded single-unit 512 GB `linux_data`
   LBA `71789568` and required a legacy 27.0.1 `kernel.macho.trustcache`.
5. `tooling/userland/stage.py` imported `tooling/k27/stage-soft-metal.py` and
   used `xcrun`, `hdiutil`, `cp -c`, `xattr`, and Darwin `F_PUNCHHOLE`.
6. No pure-Linux `MacOSX.sdk` extractor or complete Linux host dependency
   installer existed in the public repository.

## Resolution

### New pure-Linux scripts

- `tooling/linux/install-host-deps.sh`: Full Debian/Ubuntu `apt` dependency
  installer and verifier (`apfs-dkms`, `apfsprogs`, `ipsw`, `/opt/unixnu-linux`
  with `ld64-956.6` hard gate rejecting `ld64-609`, Rust nightly + `rust-src`).
- `tooling/linux/extract-macos-sdk.py`: Pure-Python stdlib `xar` -> `pbzx` ->
  `lzma` -> `odc` CPIO extractor with recursive `<file>` lookup and per-stream
  `NULLcanary\0` hardlink resolution.
- `tooling/linux/gpt-layout.py`: Read-only 256 GB / 512 GB / 1 TB GPT parser
  and `data-store-lba` planner (bit-identical to `PersistOverlay.h` for both
  4096-byte and 512-byte LBAs) with hard refusal of Android (`userdata`,
  `super`, `misc`, `frp`, `devinfo`, `rawdump`, `storsec`, `boot_*`, etc.) and
  reserved `windows` partitions.
- `tooling/k273/make-systemos-linux.sh`: Linux `mkapfs` + `apfs-dkms` +
  `losetup` + `tar --numeric-owner` builder with default `SIZE_MIB=10240`
  (10,737,418,240 B SystemOS -> 25,231,884,288 B `root.img`) and raw `NXSB` vs
  GPT DMG auto-detection.
- `tooling/k27/trust_helpers.py`: OS-agnostic Mach-O CDHash, sorted/deduped
  TrustCache v2 module builder, boot job updater, and `packed_ramdisk` loader.
- `tooling/linux/build-all-linux.sh`: Pure-Linux end-to-end orchestrator
  supporting `--dry-run` and `--check`.

### Rewritten pure-Linux scripts

- `tooling/k273/decrypt-aea.py`: Uses `ipsw fw aea` with same-FS temporary
  staging directory (never `/tmp` tmpfs).
- `tooling/k273/decompress-kernelcache.py`: Uses Linux `lzfse -decode`.
- `tooling/k273/make-trust.py`: Added `--standalone` mode scanning
  `overlay/systemos-shims` Mach-Os plus `--extra-cdhash`, enforcing strict
  ascending CDHash order.
- `tooling/k273/make-root-image.sh`: Uses `truncate -s`, standalone trustcache,
  and dynamic GPT verification via `gpt-layout.py`.
- `tooling/repro/volume-manifest.py`, `fetch-ipsw.py`, `verify-root.py`,
  `pins.json`: Pure-Linux `losetup` + `apfs-dkms` ro mounting,
  `trusted.apfs.archive_flags` xattr + `content_digest`, and 10240 MiB / 6144 MiB
  root layout support.
- `tooling/userland/stage.py`, `make-k273-data-seed-linux.sh`,
  `tooling/linux/bootstrap-k27-linux.sh`, `tooling/k27/build-native-image.sh`,
  `tooling/k273/build-k273-image.sh`, `tooling/ci/build-kexts.sh`,
  `tools/doctor.sh`.

### Deleted legacy Mac-only host scripts (16 files)

`tooling/k273/make-systemos.sh`, `tooling/k273/make-systemos-variant.sh`,
`tooling/k273/disk-of.py`, `tooling/repro/check-host.sh`,
`tooling/repro/fetch-and-build.sh`, `tooling/ci/k27-kernel.sh`,
`tooling/k27/compact-seed.py`, `tooling/k27/stage-soft-metal.py`,
`tooling/k27/stage-boot-run.py`, `tooling/k27/warm-seed.py`,
`tooling/k27/test-warm-seed.py`, `tooling/k27/build-desktop-images.sh`,
`tooling/k27/build-gfx-test-images.sh`, `tooling/k27/build-p9-test-images.sh`,
`tooling/pool/fidelity-proof.sh`, `tooling/pool/rehearse-capture-archive.sh`.

Tablet-side macOS runtime scripts (`install.sh`, `sync-runtime.sh`,
`start-runtime.sh`, `piano-persist.sh`, `pool-device.sh`) are preserved intact.

## Verification

- `python3 -m unittest discover -s tools/tests -v` (including new
  `tools/tests/test_linux_zero_mac_install.py`)
- `python3 tooling/repro/test-repro.py`
- `python3 tooling/k27/test-bootargs-adt-boundaries.py`
- `python3 tools/check-oss-parity.py`
- `python3 tools/repro-check.py --public`
- `python3 scripts/ci/privacy-scan.py --diff <base>`
- `python3 tools/check-oss-buildability.py --ref HEAD`
