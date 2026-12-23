# Runbook: Linux clean-room build

Reproduce the full artifact set (kexts, boot image, userland) from a
fresh clone on the Debian Linux build host, with zero macOS tooling.

## Prerequisites

- Debian build host with the cross chain installed: clang (version that
  matches the kext recipe, currently 24), ld64-class linker for
  arm64e, Python 3.
- A macOS SDK directory available to the cross chain (exported as
  `SDK`), plus the firmware-addon assets selected by `PIANO_FW_ADDON=1`.
- The tablet on the same LAN for fastboot, with fastboot tooling on the
  host.

## Steps

1. **Clone and verify the tree.**

   ```sh
   git clone <repo> && cd <repo>
   git status --porcelain   # must be empty
   python3 tools/check-oss-parity.py
   ```

2. **Run the tool unit tests.**

   ```sh
   python3 -m unittest discover -s tools/tests -q
   ```

3. **Build the kexts and boot image** through the boot-image builder
   (`tooling/bootimg/build-ram-images.py`), which applies the active
   profile `configs/profiles/piano-120hz-v2.toml` (120 Hz single mode,
   hwcursor off, `piano-smc=2`, persist args). Firmware addon:
   `PIANO_FW_ADDON=1`.

4. **Sign** every Mach-O output with `tooling/k27/sign_macho_4k.py`
   (4 KiB-page-safe ad-hoc signatures; `--preserve-from` when re-signing
   a modified Apple binary).

5. **Gate the image before booting.**

   ```sh
   python3 tools/check-kc-gates.py \
     --ram-img <new.img> --baseline-img <last-booted.img>
   ```

   All six gates must pass; ADT drift outside the allowlist fails Gate
   6B.

6. **Boot temporarily** — never flash:

   ```sh
   fastboot -s <serial> boot <new.img>
   ```

7. **Userland units**: stage through `tooling/userland/sync-runtime.sh`
   for development refresh, or the hash-pinned stager for release
   builds. Both paths install the same plist sets (see BT-001).
   App bundles like PianoStatus build via their
   `build-*.sh` with `SDK`/`CC`/`LD`/`SIGNER` overrides.

8. **Post-build verification.**

   ```sh
   python3 tools/repro-check.py --public        # hash pins, 135/135
   python3 scripts/ci/privacy-scan.py --diff <base>
   python3 tools/check-oss-buildability.py --ref HEAD
   ```

## Failure triage

| Symptom | First check |
|---|---|
| Boot rejects a kext | Trust module header (`KC-002`); `num_entries` vs body length |
| Touch dead after boot | Firmware object size — stub regression (`KC-001`) |
| `WebKit.GPU` mmap fails | Bundle flags — `chflags -R restricted` + root:wheel (`GPU-001`) |
| Panel flicker | `piano-dpu-hwcursor` must be 0 (`DISPLAY-001`) |
| Bluetooth reverts after reboot | LaunchDaemon plist missing from the install path (`BT-001`) |