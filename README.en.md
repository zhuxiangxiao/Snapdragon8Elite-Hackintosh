<p align="center">
  <img src="docs/assets/header.webp" alt="Snapdragon8Elite-Hackintosh" width="100%">
</p>

<h1 align="center">Snapdragon8Elite-Hackintosh</h1>

<p align="center">
  <b>Boot macOS 27 straight from UEFI on a Snapdragon 8 Elite tablet — Native Zero-Translation Metal</b><br>
  Xiaomi Pad 8 Pro · SM8750 · 8-core Oryon · Adreno 830 · macOS 27.3 (26C5035r)
</p>

<p align="center">
  <img src="https://img.shields.io/badge/SoC-SM8750%20Snapdragon%208%20Elite-111827?style=flat-square" alt="SM8750">
  <img src="https://img.shields.io/badge/GPU-Adreno%20830%20Native%20Metal%20V2-b45309?style=flat-square" alt="Adreno 830 Native Metal V2">
  <img src="https://img.shields.io/badge/macOS-27.3%20(26C5035r)-1f2937?style=flat-square" alt="macOS 27.3">
  <img src="https://img.shields.io/badge/Display-120%20Hz-0f766e?style=flat-square" alt="120 Hz">
  <img src="https://img.shields.io/badge/License-MIT-374151?style=flat-square" alt="MIT License">
</p>

<p align="center">
  <a href="README.md">简体中文</a> · <a href="README.zh-TW.md">繁體中文</a> · <b>English</b>
</p>

<p align="center">
  <a href="docs/zh-CN/install.md">安装教程</a> ·
  <a href="docs/zh-CN/benchmarks.md">Benchmarks</a> ·
  <a href="docs/reproducible-build/PLAN.md">Reproducible build</a> ·
  <a href="CONTRIBUTING.md">Contributing</a>
</p>

> Building from scratch? Start with the [Build Guide](docs/BUILD-GUIDE.md).

> Running into trouble? See the [Troubleshooting Guide (ZH)](docs/zh-CN/troubleshooting.md).

---

> [!WARNING]
> This project is still experimental and is provided as is. A failed flash or boot can leave your device temporarily unbootable or damage your data, so back up first and only try it on a device you can afford to risk. This is independent, non-profit, open-source community work with no official connection to Apple, Qualcomm or Xiaomi. The repository contains no Apple system files and no Qualcomm or Xiaomi firmware.

| Zero-Translation GPU | Everyday Ecosystem | Safe Testing & Triple-Boot |
| --- | --- | --- |
| Metal (AIR) → NIR → IR3 → PM4 compiled directly, no Turnip / Vulkan translation layer | 120 Hz display, full Bluetooth (including audio), AirDrop / Handoff, 67W / 22.5W fast charging | Zero-write `fastboot boot` testing + UniXNU three-system switching (Android / macOS / Debian) |

## Architecture & Boot Chain

```text
fastboot boot (testing)  ──► RAM image (UEFI FD + k27 kernel + ADT + payload)
                              │
                              ▼
                         DarwinBoot ──► XNU (EL1) + native drivers

Disk install            ──► ABL → BootShim + UniXNU FD → boot menu (unixnu.toml)
                              │
                              ▼
                         ESP partition payload ──► DarwinBoot ──► XNU (EL1) + native drivers
```

Zero-translation pipeline comparison:

```text
This project: Metal (AIR) → NIR → IR3 → PM4 → Adreno 830      Zero Vulkan / Turnip overhead
Traditional:  Metal → Vulkan / Turnip → IR3 → PM4 → Adreno 830  Translation-layer overhead
```

The kernel is the k27 port of Apple's open-source XNU (xnu-12377 + patches 0001–0076), maintained in this repository under `k27/` (baseline `5ba8df86`). The driver base comes from `lenzhang/UniXNU-xiaomipad8pro`; this project adds the Native Metal V2 zero-translation GPU path (AIR → NIR → IR3 → PM4), the BO/fence closure, full Bluetooth and three-system switching on top. All kexts are linked into a Kernel Collection together with the kexts shipped with macOS 27.3.

## Benchmarks

Measured on the same Xiaomi Pad 8 Pro (Geekbench 7):

| Test | macOS 27.3 (native zero-translation) | Same-device reference (Debian / Windows) | Notes & comparison |
| --- | ---: | ---: | --- |
| CPU single-core | **2,479** | Debian `2,639` / Windows `2,350` | **93.9%** of same-device Debian (fix13 measured log) |
| CPU multi-core | **8,717** | Debian `9,326` / Windows `9,000` | **93.5%** of same-device Debian (fix13 measured log) |
| GPU Metal | **12,095** | Windows `18,800` (documentation reference) | **100% native zero-translation**; fix13 was `12,022` (11/11 subtests passed) |

The historical translation-path peak was 14,387, but the main line stays native zero-translation. Scores will be re-run on the final release. Methodology and per-version optimization notes are in [Benchmarks](docs/zh-CN/benchmarks.md).

## Hardware Support & Roadmap

| Subsystem / Feature | Status | Notes |
| --- | :---: | --- |
| **CPU** · Oryon 8-core | ✅ | Full SMP with stock-aligned frequency curve and thermal throttling |
| **Memory** · 24 GB model | ✅ | 22.97 GiB usable RAM |
| **GPU** · Adreno 830 | ✅ | Native zero-translation Metal V2, 120 Hz compositing, liquid & dynamic wallpapers |
| **NPU / ANE** · Hexagon V79 | ✅ | Hexagon V79 NPU & Apple Neural Engine with Live Text and Copy Subject |
| **Display** · Built-in 120 Hz | ✅ | 120 Hz refresh rate, 4 native HiDPI scales, Night Shift, screenshots, System Settings auto-brightness |
| **Storage** · UFS 4.0 / APFS | ✅ | Native UFS 4.0 storage and persistent APFS system installation |
| **Input** · Touchscreen | ✅ | Native multi-touch gestures (tap, long-press, scroll, pinch zoom, rotate, palm rejection) |
| **Input** · Keyboard cover / trackpad | ✅ | Native typing and trackpad, works in login window and boot menu |
| **Network** · Wi-Fi | ✅ | Bound to `en0`, auto-connect on boot, toggle control, auto-reconnect |
| **Wireless** · Bluetooth | ✅ | Keyboards, mice/trackpads, headphones/speakers audio, phone pairing |
| **Ecosystem** · AirDrop / Handoff | ✅ | Bidirectional AirDrop, Handoff and Apple ecosystem features |
| **Audio** · Speakers / microphone | ✅ | Stock Dolby speakers, built-in microphone with noise reduction and full-duplex audio |
| **Power** · Battery & charging | ✅ | Battery/charging status, ~22.5 W fast charging on 67 W stock charger, 80% charge limit |
| **Imaging** · Camera | ✅ | Front & rear cameras out of the box, Photo Booth live preview and video recording |
| **Media** · Hardware video decode | ✅ | H.264 / HEVC hardware decoding in Safari, QuickTime, and Chrome |
| **Media** · Hardware video encode | ✅ | H.264 / HEVC hardware encoding (Iris VPU / VideoToolbox) |
| **Browser** · GPU acceleration | ✅ | Native WebGL 2 and WebGPU in Safari / Chrome |
| **Boot** · Multi-OS switching | ✅ | Multi-OS boot menu supporting Android / macOS / Linux / Windows |
| **Desktop & Build** · Tooling | ✅ | Menu-bar status app, Dynamic Island, full pure-Linux build and install flow |
| **Peripherals** · USB Host / OTG | ✅ | USB-C 10 Gbps (UASP), external NVMe verified at 584 MB/s read / 695 MB/s write |
| **Apps** · Third-party Metal apps | 🔧 | Maps, Torchlight II, etc. work normally; QQ partial UI rendering under optimization |
| **Display** · External display (USB-C DP) | 🔧 | In progress |
| **Input** · Auto-rotation | 🔧 | Sensor data working; auto-rotation in progress |
| **Power** · Sleep & wake | ⏳ | Pending hardware verification |
| **Imaging** · FaceTime | ⏳ | Pending hardware verification |

✅ Verified on real hardware · 🔧 In debugging · ⏳ To be verified

Supported scope: Xiaomi Pad 8 Pro · stock ROM OS4.0.0 / OS4.0.5 · 144 Hz and fingerprint are not supported.

## Quick Start

Full steps are in the **[Installation guide](docs/zh-CN/install.md)**. Roughly:

```bash
bash tools/doctor.sh
python3 tools/gen-identity.py
python3 tools/install-volatile.py
fastboot boot boot-piano-macos-ram-<variant>.img
```

- [`tools/gen-identity.py`](tools/gen-identity.py) ([direct download](https://github.com/mccding/Snapdragon8Elite-Hackintosh/raw/main/tools/gen-identity.py)): generates serial number, MAC prefix and platform UUID.
- [`tools/install-volatile.py`](tools/install-volatile.py) ([direct download](https://github.com/mccding/Snapdragon8Elite-Hackintosh/raw/main/tools/install-volatile.py)): auto-detects 12 / 16 / 24 GB RAM, verifies SHA-256, and prints the exact `fastboot boot` command.

> [!IMPORTANT]
> Every device must generate its own identity with `gen-identity.py`. Never copy someone else's `config/machine.env`, and never commit your own (it is mode 0600 and excluded by `.gitignore`).

### Before Upgrading: Clean Install vs. Existing Persistent Disk

- **Clean install (first boot or newly built persistent Data volume)**: run `fastboot boot boot-piano-macos-ram-<variant>.img` directly — it boots straight to the desktop with no extra step.
- **Upgrading an existing persistent disk across versions (e.g., `v0.7.3 → v0.7.4` — REQUIRED BEFORE BOOTING)**:
  1. **Do NOT `fastboot boot` the new image directly onto an older persistent disk**: the new Kernel Collection's TrustCache enforces the new CDHash for `/Library/GPUBundles/NativeAdrenoMetalV2.bundle` and userland binaries. Booting with stale userland files on disk stalls at the Apple progress bar.
  2. **Apply `userland-update.tar` inside your currently working macOS first**: copy the newly built `out/userland/userland-update.tar` to macOS, extract it, and run:

     ```bash
     tar -xf userland-update.tar
     sudo sh apply-update.sh
     ```

     `apply-update.sh` updates `NativeAdrenoMetalV2`, HiDPI display overrides, the NPU/ANE runtime, the offline-baked camera `sysext-seed`, and userland daemons, and automatically heals `Wi-Fi → en0` under `--live` (~15 s, preserving all Wi-Fi credentials, accounts, and user data).
  3. Reboot into Fastboot and run `fastboot boot <new-image.img>`.
  4. **Recovery if you already booted the new image and stalled on the Apple progress bar**: no wipe or reinstall needed — keep USB connected, open the USB debug serial root shell (e.g., `/dev/cu.usbmodem*` on macOS), run `sudo sh apply-update.sh`, and reboot/re-boot the new image.

`build.sh`, `verify.sh` and the containerized build are in progress — see [docs/reproducible-build/PLAN.md](docs/reproducible-build/PLAN.md).

## Repository Layout

| Path | Contents |
| --- | --- |
| [`tools/`](tools/) | Build and verification tools: `doctor.sh`, `gen-identity.py` ([direct download](https://github.com/mccding/Snapdragon8Elite-Hackintosh/raw/main/tools/gen-identity.py)), `install-volatile.py`, `repro-check.py` ready; `build.sh` / `verify.sh` in progress |
| [`docs/`](docs/) | Documentation: installation guide, benchmarks, reproducible-build plan and evidence |
| [`config/`](config/) | Per-machine config template (`machine.env.example`) |
| [`reviews/`](reviews/) | Review records |
| [`refs/INDEX.md`](refs/INDEX.md) | Pinned upstream reference snapshot index |
| [`drivers/`](drivers/) | Native kext drivers (`NativeUfs`, `PianoA830`, `PianoBluetooth`, etc.) |
| [`metal-v2/`](metal-v2/) | Native Metal V2: PM4 / AIR→IR3 pipeline and FFI |
| [`k27/`](k27/) | k27 kernel patches and ADT tooling |
| [`tooling/`](tooling/) | Persistence, boot image, firmware and KC toolchain |
| [`configs/`](configs/) | Kext order, keep-set and userland manifest |
| [`tools/`](tools/) | Build entry points and gates: `doctor.sh`, `gen-identity.py`, `install-volatile.py`, `repro-check.py`, `check-kc-gates.py` (5 KC/image binary hard gates) |

## Contributing

Feedback goes to [GitHub Issues](https://github.com/mccding/Snapdragon8Elite-Hackintosh/issues) and contributions via pull requests. Every PR must pass `doctor.sh → build.sh → verify.sh`, update `inventory.json`, pass `tools/repro-check.py`, and contain no binaries or personal data; device changes need RAM-boot evidence. See [CONTRIBUTING.md](CONTRIBUTING.md).

## Credits

| Area | Projects & notes |
| --- | --- |
| **Kernel, boot & toolchain** | [apple-oss-distributions/xnu](https://github.com/apple-oss-distributions/xnu) (Apple open-source XNU) · [Droid-VM/macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM) (k27 kernel, KC toolchain, and seed lineage) · [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) (UEFI firmware framework) · [UniXNU](https://github.com/UniXNU/UniXNU) (organization: UniXNU, NativeMetal, Ath12kWifi, DarwinBoot, ArmDTPlatform, AdrenoMetal, GopFramebuffer, UniXNU-sm8550-common) · [AFK-surf/xnulinux](https://github.com/AFK-surf/xnulinux) (XNU/Linux boot and kernel reference) · [mccding/UniXNU-sheng](https://github.com/mccding/UniXNU-sheng) (UniXNU-sheng branch reference) · [torvalds/linux](https://github.com/torvalds/linux) (`drm/msm` / `dma-buf` / `fastrpc` design reference) |
| **GPU & native Metal pipeline** | [gdsjzh/SnapMetal](https://github.com/gdsjzh/SnapMetal) (native zero-translation Metal reference) · [mesa/mesa](https://gitlab.freedesktop.org/mesa/mesa) (freedreno / ir3 / adreno_pm4 design reference) · [Snapintosh/air2ir3](https://github.com/Snapintosh/air2ir3) (AIR → IR3 shader compilation reference) · [Snapintosh/SnapAdreno](https://github.com/Snapintosh/SnapAdreno) (Adreno driver reference) · [ry-diffusion/Crimson](https://github.com/ry-diffusion/Crimson) (GPU / shader pipeline reference) |
| **Device base & wireless / ecosystem drivers** | [lenzhang/UniXNU-xiaomipad8pro](https://github.com/lenzhang/UniXNU-xiaomipad8pro) (device source base) · [IssacL04/UniXNU-sm8750-common](https://github.com/IssacL04/UniXNU-sm8750-common) (Sm8750Platform kits) · [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) (Adreno 830 / SM8750 reference) · [yzddmr6/xiaomipad-8pro-mainline](https://github.com/yzddmr6/xiaomipad-8pro-mainline) (mainline Linux kernel reference) · [u0er/Unixnu-WCN7860-WiFiDriver](https://github.com/u0er/Unixnu-WCN7860-WiFiDriver) (WCN7860 Wi-Fi driver reference) · [zheznanohana/nekodrop](https://github.com/zheznanohana/nekodrop) (AirDrop / AWDL protocol reference) · [slwyts/Project-SunUEFI](https://github.com/slwyts/Project-SunUEFI) (SunUEFI boot and partition naming origin) |
| **Tools & community contributions** | [sqlsec/Snapdragon-Hackintosh](https://github.com/sqlsec/Snapdragon-Hackintosh) (Major Contribution) |

And all contributors. Full list: `refs/INDEX.md`.

## License

This project's original code is released under the [MIT License](LICENSE); third-party code is described in [NOTICE](NOTICE). Each source file follows the license in its header.

## Support

If this project helps you, consider buying the author a coffee:

<p align="center">
  <img src="docs/assets/wechat-donate.png" width="200" alt="WeChat Pay"><br>
  WeChat Pay
</p>
