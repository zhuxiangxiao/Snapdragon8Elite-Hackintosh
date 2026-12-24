# Build Guide — Snapdragon8Elite-Hackintosh

Chinese primary, English technical headers. For developers and AI
coding agents. This is the single end-to-end build reference:
environment, exact upstream pins, user-supplied proprietary inputs,
the 8-step pipeline, and the pitfalls that stop builds.
For the Chinese step-by-step build & install walkthrough with 3-code
(Serial / MLB / ROM) injection, see
[`docs/zh-CN/build-and-install.md`](zh-CN/build-and-install.md).

> [!IMPORTANT]
> The cross-build components run 100% on glibc Linux (x86_64 or aarch64) with
> **zero Xcode and zero Apple KDK** via `container/Containerfile` (or UniXNU's
> `scripts/linux/setup-toolchain.py` + `tooling/linux/bootstrap-k27-linux.sh`).
> User-supplied proprietary inputs (`MacOSX.sdk` for kext headers / Metal V2,
> macOS 27.3 IPSW for base KC / rootfs, and tablet firmware blobs) are never
> distributed in this repository.
> For device testing, never `fastboot flash` during testing
> — use `fastboot boot` RAM images. Never commit Apple / Qualcomm
> binaries, firmware blobs, seeds, or personal identity files.

## 1. Verified Build Environment & Toolchain

| Component | Verified value |
|---|---|
| OS | Debian Linux, aarch64 |
| C/C++ compiler | Debian `clang 23.1.7` + `ld.lld 23.1.7` + `ld64.lld-24` (`llvm-ar`, `llvm-strip`) |
| Rust | `rustc 1.102.0-nightly (5989b83b1 2026-12-03)` + `cargo` |
| Build system | `meson 1.12.1`, `ninja 1.13.2` |
| Python | `Python 3.14.10` (3.12+ supported) |
| Apple SDK | `MacOSX.sdk` (`MacOSX26.x.sdk`, cross target `arm64e-apple-macos14.0`) — zero-Apple-ID extraction via `tooling/linux/extract-macos-sdk.py --fetch-apple-cdn` |
| Cross wrappers | `metal-v2/bin/darwin-a830-cc`, `darwin-a830-cxx`, `darwin-a830-ld`, `metal-v2/meson-cross-darwin-arm64e.ini.in` (`MACOS_SDK`, `LLVM_BIN`, `DARWIN_LLD` env-parameterized) |
| Pure-Linux sole build path | **100% glibc Linux only (zero macOS, zero Xcode, zero Apple KDK)**: host setup (`tooling/linux/install-host-deps.sh`), MacOSX SDK zero-Apple-ID fetch + extraction (`tooling/linux/extract-macos-sdk.py --fetch-apple-cdn`), IPSW fetch + `ipsw fw aea` decrypt + `lzfse` KC decode (`tooling/repro/fetch-ipsw.py`, `tooling/k273/decrypt-aea.py`, `tooling/k273/decompress-kernelcache.py`), SystemOS APFS assembly (`tooling/k273/make-systemos-linux.sh`, 10240 MiB default), Data Seed creation & staging (`tooling/userland/make-k273-data-seed-linux.sh`, `tooling/userland/stage.py`), dynamic 256/512/1T GPT planning (`tooling/linux/gpt-layout.py`), standalone TrustCache (`tooling/k273/make-trust.py --standalone`), k27 XNU kernel (`tooling/linux/bootstrap-k27-linux.sh`), UEFI FD (`tooling/firmware/build-fd.sh`), kexts (`tooling/ci/build-kexts.sh`), Metal V2 + Mesa (`metal-v2/build-bundle-f1-a830-debian.sh`), 4K Mach-O signing (`tooling/k27/sign_macho_4k.py`), KC link (`tooling/kc/build-kc-k27.sh`), RAM image packing (`tooling/bootimg/build-ram-images.py`), and end-to-end driver (`tooling/linux/build-all-linux.sh`). All legacy macOS-only host scripts have been removed. |

## 2. Complete Upstream Pin Matrix

Single source of truth: `configs/unixnu.lock` and
`configs/feeds.toml` (Mesa: `metal-v2/MESA-PIN.md`).

| Component | Git URL | Commit |
|---|---|---|
| UniXNU (core CLI / payload / bootimg) | https://github.com/UniXNU/UniXNU.git | `d830d23b0d19c9322d906c21afeca1d6c54aeffe` |
| UniXNU-sm8750-common (SoC layer, Sm8750Platform kit) | https://github.com/IssacL04/UniXNU-sm8750-common.git | `feaa135df4763e3c19a155402e6b17b124a12e13` |
| k27 (Droid-VM/macOS-DroidVM tree) | https://github.com/Droid-VM/macOS-DroidVM | `abcbc18f4791b9cd4a3b2a52c92ef8382435376d` |
| XNU xnu-12377.121.6 | https://github.com/apple-oss-distributions/xnu | `ac9718fb1af618d5ce8678d0dc6e8a58f252216f` |
| Mu-Silicium (UEFI platform) | https://github.com/Project-Silicium/Mu-Silicium | `e51cd877e31c8fbb322032dc4cb6715e83d25ad3` |
| piano-uefi (pianoPkg, FD layout) | https://github.com/xiaomi-pad-8-pro-development/android_device_xiaomi_piano-uefi.git | `31545f9392d5f5c2acae14cec2fa3a0aa1de51d4` |
| DarwinBoot (XNU loader in FD) | https://github.com/UniXNU/DarwinBoot.git | `8544957e04bdc43e2aac9243764ac16979f15c42` |
| uefi-sheng (BootShim) | https://github.com/UniXNU/uefi-sheng.git | `66421cb7bb5694843aec8de1ca3d1de4c20cca38` |
| Device-Binaries (Mu submodule, sparse) | https://github.com/Project-Silicium/Device-Binaries.git | `a1501e0c2e642d6ac0d8f52c85af2a67b75a7799` |
| ArmCpu | https://github.com/UniXNU/ArmCpu.git | `16040839b17e55e01ab1ec0c2b0f73f431fd472b` |
| ArmDTPlatform | https://github.com/UniXNU/ArmDTPlatform.git | `e8bd8d5de395c6cbc00d762c1bef57dbd15a448d` |
| GopFramebuffer | https://github.com/UniXNU/GopFramebuffer.git | `d711e8c9de58825c9a758907cb15c409a804a537` |
| RamBlock | https://github.com/UniXNU/RamBlock.git | `60a54ce8f86161db958fd8e6edf577081b3c9ae7` |
| XnuPrelink | https://github.com/UniXNU/XnuPrelink.git | `8f4f3866545727e2dc3d2c8cb60f8a87a9539c12` |
| AppleKeyStoreState | https://github.com/UniXNU/AppleKeyStoreState.git | `58e5461ed3b751e4c91426b72d8686419abe9550` |
| ShengUfs (NativeUfs base) | https://github.com/UniXNU/ShengUfs.git | `b11de87c234cf4b8f80a8160fb15e6f37a8e5d0c` |
| ShengNovatekTouch | https://github.com/UniXNU/ShengNovatekTouch.git | `69fdd6223ed2572aa8bd8351e77c53a238276130` |
| Adreno830 (GPU docs base) | https://github.com/Shad0w23333/Adreno830.git | `1a1321056ffc5428ae925f4680093718b46ca7c2` |
| ArmSmmu4K | https://github.com/UniXNU/ArmSmmu4K.git | `3ba92451bd44bb742d11758fbfcd3a446ecad685` |
| Mesa (freedreno/ir3) | https://gitlab.freedesktop.org/mesa/mesa | `85fda3b36405bcaea8bffc64aa4f2651dc90770d` + `metal-v2/patches/mesa/0001-mesa-85fda3b-darwin-a830-gen8.patch` (see `metal-v2/MESA-PIN.md`) |

## 3. User-Supplied Proprietary Inputs

These are never distributed in this repository:

| Input | Source | Used for |
|---|---|---|
| macOS 27.3 (26C5035r) UniversalMac IPSW | Apple official download | Base KC and base seed (Data volume) |
| Tablet `vendor_a` / `odm_a` firmware | The user's own device, or official OTA | GPU firmware blobs (OS3.0.303 or OS4.0.5) |

GPU firmware staging (both ROMs supported):

```bash
python3 tooling/k27/stage-piano-gpu-firmware.py --source "$PIANO_GPU_FW"
```

The default command verifies the bundled OS3 pin manifest. For a different
ROM, pass `--auto-pins --profile <rom> --pins-file <verified-manifest>`.
Set `PIANO_GPU_FW_PROFILE` and `PIANO_GPU_PINS_FILE` to the same profile and
manifest for the kext build. Stale pins from another ROM are the classic cause
of `FW bad` boots — see
[`docs/zh-CN/troubleshooting.md`](zh-CN/troubleshooting.md) §1.

## 4. End-to-End Build Pipeline (8 steps)

1. **Host deps, toolchain & SDK** — either run inside the Linux builder container
   (`container/Containerfile`, published to GHCR by `.github/workflows/build-container.yml`),
   or install all Debian/Ubuntu packages, `apfs-dkms` + `apfsprogs`, `ipsw`, `/opt/unixnu-linux`
   (`ld64-956.6`), and Rust nightly once on a Linux host, then extract `MacOSX.sdk`:
   ```bash
   sudo bash tooling/linux/install-host-deps.sh
   7z x ~/Downloads/Command_Line_Tools_for_Xcode_*.dmg -o/tmp/clt-extract
   sudo python3 tooling/linux/extract-macos-sdk.py \
     "/tmp/clt-extract/Command Line Tools/Command Line Tools.pkg" \
     --out /opt/unixnu-linux/sdks
   bash tools/doctor.sh --mode build
   ```
2. **k27 + XNU (Linux, zero Xcode, zero KDK)** — run
   `bash tooling/linux/bootstrap-k27-linux.sh` (fetches `k27-tree` with
   `k27/patches/k27-tree/0001..0003`, builds `libcc_kext.a` + `libfirehose_kernel.a`
   from Apple OSS sources, wires `out/x12377/{ldc,inc-net-piano,inc-gfx,inc-hid,storage-abi}`,
   and builds `kernel-k27-native.macho` + kext compile recipes; pass `verify` to check
   upstream Apple OSS commits). For the full orchestrated flow from IPSW to gates, see
   `tooling/linux/build-all-linux.sh --dry-run`.
3. **UEFI FD** — `tooling/firmware/build-fd.sh` (Mu-Silicium + piano-uefi
   + DarwinBoot + BootShim).
4. **Drivers** — `tooling/k27/build-native-kext.py` + `tooling/k27/build-native-*.sh`
   (NativeUfs first, with the Sm8750Platform kit include path) and run
   host tests (`drivers/*/tests/`).
5. **Metal V2 F1 bundle** — run `AUTO_FETCH_MESA=1 bash metal-v2/build-bundle-f1-a830-debian.sh`
   (auto-fetches Mesa `85fda3b36405bcaea8bffc64aa4f2651dc90770d`, applies
   `metal-v2/patches/mesa/0001-mesa-85fda3b-darwin-a830-gen8.patch`, auto-probes
   `MACOS_SDK` / `LLVM_BIN` / `ld64.lld`, compiles and 4K-signs
   `metal-v2/build-bundle/NativeAdrenoMetalV2.bundle`). Set `ALLOW_HIGH_JOBS=1 JOBS=$(nproc)`
   on desktop/CI hosts.
   - GitHub Actions `.github/workflows/build-artifacts.yml` also builds and uploads
     redistribution-safe `NativeAdrenoMetalV2.bundle` (uses `macos-15` runner only
     to borrow GitHub's preinstalled `MacOSX.sdk`; local Linux builds run 100% via
     `metal-v2/build-bundle-f1-a830-debian.sh`) and
     `kernel-k27-native.macho` / `kernel-k273-native.macho` (Linux builder container).
6. **Trustcache & Data Seed** — stage the bundle + userland via `tooling/userland/stage.py`
   and build/stage an independent Data seed via `tooling/userland/make-k273-data-seed-linux.sh`.
   The F1 builder emits a bundle and CDHash. The legacy image entry point still
   builds the translation bundle by default. An F1 integration must explicitly
   supply and verify its staged Data seed and matching trustcache. The Data seed
   installs the AirDrop / Wi-Fi ecosystem line (`piano-airportd-kick` +
   `piano-sync-runtime`; the compiled `piano-wifi-controls` /
   `piano-wifi-supplicant` units deploy when `PIANO_WIFI_CONTROLS_BIN` /
   `PIANO_WIFI_SUPPLICANT_BIN` name locally built executables, like
   `PIANO_THERMALD_BIN`), and its first-boot `disabled.plist` deliberately keeps
   `fairplayd`, `identityservicesd`, `bluetoothd` and `sharingd` enabled.
7. **KC link** — `tooling/kc/build-kc-k27.sh`, linking strictly in
   `configs/k27-native-kexts.txt` order (`NativeUfs` before `NativeRamBlock`).
8. **120 Hz RAM image + gates** — pack via `tooling/bootimg/build-ram-images.py`
   (uses `tooling/bootimg/mkbootimg.py`), then run all mandatory gates:

```bash
python3 tools/check-oss-buildability.py --ref HEAD
python3 tools/repro-check.py --public
python3 tools/check-kc-gates.py --image "$RAM_IMAGE" --firmware-dir "$GPU_FW_DIR" \
  --expect-bundle-cdhash "$BUNDLE_CDHASH" --kc-log "$KC_LOG" --check-git-clean "$PWD"
python3 tools/repro-check.py --inventory "$RELEASE_INPUT_INVENTORY" --skip-debian
```

The structural and privacy checks do not certify the build. Complete the artifact gates and verify the manifest before a device test.

#### AirDrop / iCloud end-to-end chain (the daily-driver line)

```bash
# 1. per-unit identity (writes config/machine.env, 0600, never committed)
python3 tools/gen-identity.py
# 2. the ADT for the 27.3 native line (identity injected: serial / MLB / ROM + the 64 KiB NVV3 bank)
python3 tooling/adt/make-piano-adt.py out/adt/piano.adt --unique-chip-id "$UNIQUE_CHIP_ID" \
  --identity configs/k273-adt.toml --machine-env config/machine.env --data --trust
# 3. the RAM image on the public 120 Hz profile (AWDL / en0 / Bluetooth / iCloud keys intact)
python3 tooling/bootimg/build-ram-images.py --fd "$FD" --dtb "$DTB" --fd-name A-bundled \
  --kc "$KC" --trust "$TRUST" --seed "$SEED" --adt out/adt/piano.adt --utc "$(date +%s)" \
  --profile configs/profiles/piano-120hz-v2.toml --out out/ram
# 4. all six gates on the packed image (--ram-img doubles as the KC source; Gate 1 checks
#    AppleKeyStore, Gate 6A the NVV3 bank + the 27.3 required boot properties)
python3 tools/check-kc-gates.py --ram-img "$RAM_IMAGE" --firmware-dir "$GPU_FW_DIR" \
  --expect-bundle-cdhash "$BUNDLE_CDHASH" --kc-log "$KC_LOG" --check-git-clean "$PWD"
```

First-boot acceptance checklist (on the device):

- Wi-Fi lands on `en0` (`piano-wifi-en0=1`, `piano-wifi-en0-name=0`); `piano-airportd-kick`
  logs the airportd adoption (`logger -t piano-airportd-kick`); AWDL stays on
  (`piano-wifi-awdl=1`).
- AirDrop: `sharingd` and `bluetoothd` are never in the seed's `disabled.plist`
  (`piano-bt=5`); Bluetooth pairs from Settings.
- iCloud / Apple ID: the identity is injected (serial / MLB / ROM + CRC32-verified
  `NVV3` bank); sign in from Settings once the identity chain above is in place.
- Upgrading an older Data volume: run `piano-sync-runtime --apply --fix-wifi-en0`
  (installed by the seed as `/usr/local/bin/piano-sync-runtime`) so the built-in
  Wi-Fi keeps `en0` after the remap.

Boundaries, stated honestly: packing, gating and the Data seed run on Linux; the
userland Mach-O units are cross-built on Debian (`darwin-a830-*`); the trust cache
CDHash comes from the F1 bundle builder. Identity injection is the prerequisite for
Apple cloud services — full service parity (iCloud sync, iMessage, FaceTime, App
Store) is not certified by this document; verify per unit on the device.

## 5. AI Agent Pitfalls & Quick Checklist

Before starting, read [`docs/zh-CN/troubleshooting.md`](zh-CN/troubleshooting.md)
and [`docs/zh-CN/install.md`](zh-CN/install.md). Common traps:

- [ ] Build host is Linux aarch64 only; no Xcode, no tablet builds.
- [ ] `git status --porcelain` empty before building (`--check-git-clean`).
- [ ] GPU firmware pins match the ROM's blobs (OS3.0.303 vs OS4.0.5) —
      use `--auto-pins`; `gen/` is auto-cleaned.
- [ ] KC link order is `configs/k27-native-kexts.txt`, never alphabetical.
- [ ] `check-kc-gates.py` + `repro-check.py` pass before any device boot.
- [ ] RAM window matches the device (24 GB → 21 GiB, 16 GB → 13 GiB,
      12 GB → 8 GiB); `data-store-lba` derives from the real `macos`
      partition end LBA.
- [ ] No proprietary binaries, seeds, firmware blobs, or identity
      files are committed; `local/` and `docs/handoff/` stay ignored.
- [ ] Testing uses `fastboot boot` only — never `fastboot flash`.
