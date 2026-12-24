# Runbook: Linux clean-room build

Reproduce the full artifact set (kexts, boot image, userland) from a
fresh clone on the Debian Linux build host, with zero macOS tooling.

## Prerequisites

- Debian/Ubuntu build host provisioned via `sudo bash tooling/linux/install-host-deps.sh`
  (clang + `ld64.lld`, `/opt/unixnu-linux` with `ld64-956.6` & `lzfse`, `ipsw`,
  `apfs-dkms` + `apfsprogs` `/sbin/mkapfs`, Rust nightly + `rust-src`, Python 3).
- A `MacOSX.sdk` extracted purely on Linux via `tooling/linux/extract-macos-sdk.py --fetch-apple-cdn`
  (zero Apple ID, zero `7z`; exported as `MACOS_SDK`), plus the firmware-addon assets selected by `PIANO_FW_ADDON=1`.
- The tablet on the same LAN or USB for `fastboot boot`.
- Verify readiness with `bash tooling/linux/install-host-deps.sh --check` and
  `bash tools/doctor.sh --mode build`.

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
   python3 tools/repro-check.py --public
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