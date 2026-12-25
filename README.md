<p align="center">
  <img src="docs/assets/header.webp" alt="Snapdragon8Elite-Hackintosh" width="100%">
</p>

<h1 align="center">Snapdragon8Elite-Hackintosh</h1>

<p align="center">
  <b>在骁龙 8 至尊版平板上，从 UEFI 直接启动 macOS 27 —— 原生零转译 Metal</b><br>
  小米平板 8 Pro · SM8750 · 8 核 Oryon · Adreno 830 · macOS 27.3（26C5035r）
</p>

<p align="center">
  <img src="https://img.shields.io/badge/SoC-SM8750%20Snapdragon%208%20Elite-111827?style=flat-square" alt="SM8750">
  <img src="https://img.shields.io/badge/GPU-Adreno%20830%20Native%20Metal%20V2-b45309?style=flat-square" alt="Adreno 830 Native Metal V2">
  <img src="https://img.shields.io/badge/macOS-27.3%20(26C5035r)-1f2937?style=flat-square" alt="macOS 27.3">
  <img src="https://img.shields.io/badge/Display-120%20Hz-0f766e?style=flat-square" alt="120 Hz">
  <img src="https://img.shields.io/badge/License-MIT-374151?style=flat-square" alt="MIT License">
</p>

<p align="center">
  <b>简体中文</b> · <a href="README.zh-TW.md">繁體中文</a> · <a href="README.en.md">English</a>
</p>

<p align="center">
  <a href="docs/zh-CN/build-and-install.md">纯 Linux 构建与安装（含填三码）</a> ·
  <a href="docs/zh-CN/install.md">安装教程</a> ·
  <a href="docs/zh-CN/benchmarks.md">跑分与优化</a> ·
  <a href="docs/reproducible-build/PLAN.md">可复现构建</a> ·
  <a href="CONTRIBUTING.md">参与贡献</a>
</p>

> 从零纯 Linux 构建并注入三码？先看 [纯 Linux 构建与安装指南](docs/zh-CN/build-and-install.md)（英文技术索引见 [BUILD-GUIDE.md](docs/BUILD-GUIDE.md)）。

> 遇到问题？先看 [故障排查](docs/zh-CN/troubleshooting.md)。

---

> [!WARNING]
> 本项目仍在实验阶段，一切按现状提供。刷机或启动失败可能让设备暂时无法开机，也可能损坏数据，请务必先备份，只在你不介意风险的设备上试用。本项目是社区独立、非营利的开源工作，与 Apple、高通、小米没有任何官方关系。仓库里没有 Apple 系统文件，也没有高通或小米的固件。

| 原生零转译 GPU | 日常生态打通 | 安全测试与三系统 |
| --- | --- | --- |
| Metal（AIR）→ NIR → IR3 → PM4 直编，脱离 Turnip / Vulkan 转译层 | 120 Hz 显示、完整蓝牙（含音频）、AirDrop / 接力、67W / 22.5W 快充 | `fastboot boot` 零写入测试 + UniXNU 三系统切换（Android / macOS / Debian） |

## 架构与启动链

```text
fastboot boot（测试）  ──► RAM 镜像（UEFI FD + k27 内核 + ADT + 载荷）
                              │
                              ▼
                         DarwinBoot ──► XNU（EL1）+ 原生驱动

磁盘安装             ──► ABL → BootShim + UniXNU FD → 引导菜单（unixnu.toml）
                              │
                              ▼
                         ESP 分区载荷 ──► DarwinBoot ──► XNU（EL1）+ 原生驱动
```

零转译管线对比：

```text
本项目： Metal（AIR）→ NIR → IR3 → PM4 → Adreno 830      零 Vulkan / Turnip 开销
传统路径： Metal → Vulkan / Turnip → IR3 → PM4 → Adreno 830   转译层开销
```

内核是 Apple 开源 XNU 的 k27 移植线（xnu-12377 + 补丁 0001–0076），在本仓库 `k27/` 内维护（基线 `5ba8df86`）。驱动基座来自 `lenzhang/UniXNU-xiaomipad8pro`；本项目在此之上增加了 Native Metal V2 原生零转译 GPU 路径（AIR → NIR → IR3 → PM4）、BO/fence 闭环、完整蓝牙和三系统切换等工作。所有 kext 与 macOS 27.3 自带的 kext 一起链接成 Kernel Collection。

## 实测跑分

小米平板 8 Pro 同机实测（Geekbench 7）：

| 测试项 | macOS 27.3（原生零转译） | 同机参考（Debian / Windows） | 备注与对比 |
| --- | ---: | ---: | --- |
| CPU 单核 | **2,479** | Debian `2,639` / Windows `2,350` | 达同机 Debian **93.9%**（fix13 实测日志） |
| CPU 多核 | **8,717** | Debian `9,326` / Windows `9,000` | 达同机 Debian **93.5%**（fix13 实测日志） |
| GPU Metal | **12,095** | Windows `18,800`（文档参考） | **100% 原生零转译**；fix13 为 `12,022`（11/11 子项全通过） |

转译路径的历史最高分为 14,387，但主线坚持原生零转译。分数将在正式发布版本上重新实测。测试方法和逐版本优化见[跑分与优化](docs/zh-CN/benchmarks.md)。

## 硬件支持与待办

| 子系统 / 功能 | 状态 | 说明 |
| --- | :---: | --- |
| **CPU** · Oryon 8 核 | ✅ | 全核 SMP，与原厂一致的频率曲线与温控调度 |
| **内存** · 24 GB 机型 | ✅ | 可用内存 22.97 GiB |
| **GPU** · Adreno 830 | ✅ | 原生零转译 Metal V2、120 Hz 桌面合成、液态与动态壁纸 |
| **NPU / ANE** · Hexagon V79 | ✅ | Hexagon V79 NPU 与 Apple Neural Engine，支持实况文本、照片抠图（拷贝对象） |
| **显示** · 内置屏幕 120 Hz | ✅ | 120 Hz 刷新率、4 档原生 HiDPI 缩放、夜览、原生截图、系统设置自动调节亮度 |
| **存储** · UFS 4.0 / APFS | ✅ | 原生 UFS 4.0 高速读写与 APFS 持久化系统盘安装 |
| **输入** · 触摸屏 | ✅ | 原生多指触控手势（点按、长按、滚动、缩放、旋转、防误触） |
| **输入** · 键盘保护套 / 触控板 | ✅ | 原生键盘与触控板，登录界面与引导菜单均可用 |
| **网络** · Wi-Fi | ✅ | 固定 `en0`、开机自动连接、开关控制、断线自动重连 |
| **无线** · 蓝牙 | ✅ | 蓝牙键鼠、蓝牙耳机与音箱音频、手机配对 |
| **生态** · 隔空投送 / 接力 | ✅ | AirDrop 双向传输、接力等苹果生态功能 |
| **音频** · 扬声器 / 麦克风 | ✅ | 原厂杜比音效外放，内置麦克风（含降噪）与全双工通话 |
| **电源** · 电池与充电 | ✅ | 电量与充电状态显示，67W 原装充电器约 22.5W 快充，支持 80% 充电上限 |
| **影像** · 摄像头 | ✅ | 前后双摄开箱即用，支持 Photo Booth 实时预览与录像 |
| **媒体** · 视频硬件解码 | ✅ | H.264 / HEVC 硬件解码，Safari、QuickTime、Chrome 流畅播放 |
| **媒体** · 视频硬件编码 | ✅ | H.264 / HEVC 硬件编码（Iris VPU / VideoToolbox） |
| **浏览器** · GPU 加速 | ✅ | Safari / Chrome 原生支持 WebGL 2 与 WebGPU |
| **引导** · 多系统切换 | ✅ | 支持 Android / macOS / Linux / Windows 多系统引导菜单 |
| **桌面与构建** · 配套工具 | ✅ | 菜单栏状态工具、灵动岛、支持纯 Linux 全流程构建与安装 |
| **外设** · USB 主机 / OTG | ✅ | USB-C 10 Gbps（UASP），外接 NVMe 实测读 584 MB/s、写 695 MB/s |
| **应用** · 第三方 Metal 应用 | 🔧 | 地图、火炬之光 II 等可正常运行；QQ 部分界面渲染优化中 |
| **显示** · 外接显示器（USB-C DP） | 🔧 | 调试中 |
| **输入** · 自动旋转 | 🔧 | 传感器数据已通，自动旋转调试中 |
| **电源** · 睡眠与唤醒 | ⏳ | 待真机验证 |
| **影像** · FaceTime | ⏳ | 待真机验证 |

✅ 已在实机验证 · 🔧 调试中 · ⏳ 待验证

支持范围：小米平板 8 Pro · 原厂 ROM OS4.0.0 / OS4.0.5 · 不支持 144 Hz 与指纹。

## 快速开始

完整步骤见 **[安装教程](docs/zh-CN/install.md)**。大致流程如下：

```bash
bash tools/doctor.sh
python3 tools/gen-identity.py
python3 tools/install-volatile.py
fastboot boot boot-piano-macos-ram-<variant>.img
```

- [`tools/gen-identity.py`](tools/gen-identity.py)（[直接下载](https://github.com/mccding/Snapdragon8Elite-Hackintosh/raw/main/tools/gen-identity.py)）：生成序列号、MAC 前缀和平台 UUID。
- [`tools/install-volatile.py`](tools/install-volatile.py)（[直接下载](https://github.com/mccding/Snapdragon8Elite-Hackintosh/raw/main/tools/install-volatile.py)）：自动检测 12 / 16 / 24 GB 内存、校验 SHA-256 并打印确切的 `fastboot boot` 命令。

> [!IMPORTANT]
> 每台设备都必须用 `gen-identity.py` 生成自己的身份。不要复制别人的 `config/machine.env`，也不要把自己的提交到仓库（该文件权限为 0600，已被 `.gitignore` 排除）。

### 升级前必看：全新安装 vs 已有持久化系统盘跨版本升级

- **全新安装（首次引导或新构建的持久化 Data 卷）**：直接执行 `fastboot boot boot-piano-macos-ram-<variant>.img` 即可直进桌面，无需额外操作。
- **已有持久化系统盘跨版本升级（如 `v0.7.3 → v0.7.4`，升级前必做！）**：
  1. **不要直接用新镜像启动旧持久化盘**：新版 KC 的 TrustCache 会校验 `/Library/GPUBundles/NativeAdrenoMetalV2.bundle` 等用户态二进制签名，若磁盘上仍是旧版用户态文件，直接引导会卡在 Apple 进度条。
  2. **先在当前可进入的 macOS 里执行用户态升级包**：把新构建出的 `out/userland/userland-update.tar` 拷贝到平板 macOS 内解压并运行：

     ```bash
     tar -xf userland-update.tar
     sudo sh apply-update.sh
     ```

     `apply-update.sh` 会自动更新 `NativeAdrenoMetalV2`、HiDPI 显示器配置、NPU/ANE 运行时、离线烘焙摄像头 `sysext-seed` 与用户态守护进程，并在 `--live` 模式下自动修复 `Wi-Fi → en0` 绑定（约 15 秒完成，无损保留全部 Wi-Fi、账号与个人数据）。
  3. 升级完成后重启进 Fastboot，执行 `fastboot boot <新镜像>` 即可直接进桌面。
  4. **若忘记提前更新、已卡在 Apple 进度条的急救方法**：无需重装或清盘——保持 USB 线连接宿主电脑，通过 USB 调试串口 root shell（如 macOS 主机 `/dev/cu.usbmodem*`）补跑一次 `sudo sh apply-update.sh`，再重启进 Fastboot 重新引导即可无损恢复。

`build.sh`、`verify.sh` 与容器化构建仍在进行中，见 [docs/reproducible-build/PLAN.md](docs/reproducible-build/PLAN.md)。

### AI Agent 机械执行清单（零 SSH 假设）

AI Agent 在本仓做机械执行时的零 SSH 假设清单：

1. **工作区干净 + 3 锁定 pin 零漂移检查**：`git status --porcelain` 为空；三把硬锁 pin 零漂移。
2. **5 项门禁命令全 RC=0**：

   ```bash
   python3 -m unittest discover -s tools/tests -q
   python3 tools/check-oss-parity.py
   python3 tools/repro-check.py --public
   python3 scripts/ci/privacy-scan.py
   python3 tools/check-oss-buildability.py --ref HEAD
   ```

3. **构建入口与目标机落盘**：构建后在目标机执行 `sudo ./tooling/userland/sync-runtime.sh --apply …` 落盘。
4. **安全红线**：先 `fastboot boot` RAM 验证（禁 `fastboot flash` boot_a/b）；禁写 misc/BCB；禁 bindfs+TrustCache 双写；禁入库 Apple 专有二进制。

## 仓库结构

| 路径 | 内容 |
| --- | --- |
| [`tools/`](tools/) | 构建与校验工具：`doctor.sh`、`gen-identity.py`（[直接下载](https://github.com/mccding/Snapdragon8Elite-Hackintosh/raw/main/tools/gen-identity.py)）、`install-volatile.py`、`repro-check.py` 已就绪；`build.sh` / `verify.sh` 正在准备中 |
| [`docs/`](docs/) | 文档：安装教程、跑分、可复现构建计划与证据 |
| [`config/`](config/) | 每机配置模板（`machine.env.example`） |
| [`reviews/`](reviews/) | 审查记录 |
| [`refs/INDEX.md`](refs/INDEX.md) | 上游固定参考快照索引 |
| [`drivers/`](drivers/) | 原生 kext 驱动（`NativeUfs`、`PianoA830`、`PianoBluetooth` 等） |
| [`metal-v2/`](metal-v2/) | Native Metal V2：PM4 / AIR→IR3 管线与 FFI |
| [`k27/`](k27/) | k27 内核补丁与 ADT 工具 |
| [`tooling/`](tooling/) | 持久化、引导镜像、固件与 KC 工具链 |
| [`configs/`](configs/) | kext 顺序、keep-set 与用户层清单 |
| [`tools/`](tools/) | 构建入口与门禁：`doctor.sh`、`gen-identity.py`、`install-volatile.py`、`repro-check.py`、`check-kc-gates.py`（5 项 KC/镜像二进制硬门禁） |

## 参与贡献

反馈通过 [GitHub Issues](https://github.com/mccding/Snapdragon8Elite-Hackintosh/issues) 提交，贡献通过 Pull Request。每个 PR 都必须通过 `doctor.sh → build.sh → verify.sh`、更新 `inventory.json`、通过 `tools/repro-check.py`，且不得包含二进制文件或个人数据；涉及设备的变更需附 RAM 启动测试证据。详见 [CONTRIBUTING.md](CONTRIBUTING.md)。

## 致谢

| 领域 | 项目与说明 |
| --- | --- |
| **内核、引导与工具链** | [apple-oss-distributions/xnu](https://github.com/apple-oss-distributions/xnu)（Apple 开源 XNU） · [Droid-VM/macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM)（k27 内核、KC 工具链与 seed 血统） · [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium)（UEFI 固件框架） · [UniXNU](https://github.com/UniXNU/UniXNU)（组织：UniXNU、NativeMetal、Ath12kWifi、DarwinBoot、ArmDTPlatform、AdrenoMetal、GopFramebuffer、UniXNU-sm8550-common） · [AFK-surf/xnulinux](https://github.com/AFK-surf/xnulinux)（XNU/Linux 引导与内核参考） · [mccding/UniXNU-sheng](https://github.com/mccding/UniXNU-sheng)（UniXNU-sheng 分支参考） · [torvalds/linux](https://github.com/torvalds/linux)（`drm/msm` / `dma-buf` / `fastrpc` 设计参考） |
| **GPU 与原生 Metal 管线** | [gdsjzh/SnapMetal](https://github.com/gdsjzh/SnapMetal)（原生零转译 Metal 参考） · [mesa/mesa](https://gitlab.freedesktop.org/mesa/mesa)（freedreno / ir3 / adreno_pm4 设计参考） · [Snapintosh/air2ir3](https://github.com/Snapintosh/air2ir3)（AIR → IR3 着色器编译参考） · [Snapintosh/SnapAdreno](https://github.com/Snapintosh/SnapAdreno)（Adreno 驱动参考） · [ry-diffusion/Crimson](https://github.com/ry-diffusion/Crimson)（GPU / 着色器管线参考） |
| **设备基座与无线/生态驱动** | [lenzhang/UniXNU-xiaomipad8pro](https://github.com/lenzhang/UniXNU-xiaomipad8pro)（设备源码基座） · [IssacL04/UniXNU-sm8750-common](https://github.com/IssacL04/UniXNU-sm8750-common)（Sm8750Platform 工具包） · [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos)（Adreno 830 / SM8750 参考） · [yzddmr6/xiaomipad-8pro-mainline](https://github.com/yzddmr6/xiaomipad-8pro-mainline)（主线 Linux 内核参考） · [u0er/Unixnu-WCN7860-WiFiDriver](https://github.com/u0er/Unixnu-WCN7860-WiFiDriver)（WCN7860 Wi-Fi 驱动参考） · [zheznanohana/nekodrop](https://github.com/zheznanohana/nekodrop)（AirDrop / AWDL 协议参考） · [slwyts/Project-SunUEFI](https://github.com/slwyts/Project-SunUEFI)（SunUEFI 启动与分区命名来源） |
| **工具与社区贡献** | [sqlsec/Snapdragon-Hackintosh](https://github.com/sqlsec/Snapdragon-Hackintosh)（重要贡献） |

以及所有贡献者。完整列表见 `refs/INDEX.md`。

## 许可证

本项目原创代码以 [MIT 许可证](LICENSE) 发布，第三方代码说明见 [NOTICE](NOTICE)。各源文件以文件头标注的许可证为准。

## 支持与赞赏

如果这个项目对你有帮助，欢迎请作者喝杯咖啡：

<p align="center">
  <img src="docs/assets/wechat-donate.png" width="200" alt="微信赞赏"><br>
  微信赞赏
</p>
