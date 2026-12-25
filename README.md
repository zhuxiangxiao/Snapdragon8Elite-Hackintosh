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
| **CPU** · Oryon 8 核 | ✅ | 全核 SMP，与 Android 对齐的频率曲线，TSENS 温控限频 |
| **内存** · 24 GB 机型可用内存 | ✅ | 可用 **22.05 GiB**：Mu-Silicium HOB-FDT 实时内存表 + 跳过可复用 CMA + 4 KiB 桌面 VM 对齐与共享 AUTH 缓存 |
| **GPU** · Adreno 830 原生 Metal（零转译） | ✅ | 120 Hz 零拷贝合成、原生 Metal V2（AIR → NIR → IR3 → PM4，零转译）、4 KiB 分页显存、802 MiB 共享 GPU Tier 与 Adreno 830 硬件 10-bit P010 零拷贝液态/动态壁纸渲染 |
| **显示** · 内置屏幕 120 Hz | ✅ | 120 Hz 刷新率、4 档原生 HiDPI 缩放、`GopScale` 脏矩形流畅拖窗、夜览（DSPP PCC）、原生截图（注：自动亮度需额外开启 `piano-backlight-auto=1` 并提供本机 `sensors/piano-sensors.pack`） |
| **存储** · UFS / APFS 持久安装 | ✅ | UFS 4.0 原生 256-PRDT 零拷贝 + 8 MiB QD8 异步引擎（GIC SPI 297 中断 + S2R 排空屏障）、自适应容量 APFS Data 持久卷（1 TB 机型 689 GiB）与写回加速 |
| **输入** · 触摸屏 | ✅ | 原生内置多指手势（点按、长按、滚动、双指缩放、旋转、防误触）、IRQ-first 低延迟与连通域质心防重压抖动，绑定内置显示器 |
| **输入** · 键盘保护套 / 触控板 | ✅ | 原生打字与触控板，登录窗口与引导菜单均可用 |
| **网络** · Wi-Fi | ✅ | 固定绑定 `en0`（含 `--live` 跨版本升级自动自愈）、开机自动连接、开关控制、断线自动重连 |
| **无线** · 蓝牙 | ✅ | 蓝牙键盘、蓝牙鼠标/触控板、蓝牙耳机与音箱音频、手机配对 |
| **生态** · 隔空投送 / 接力 | ✅ | AirDrop（AWDL）双向传输、接力等苹果生态功能 |
| **音频** · 扬声器 / 麦克风 | ✅ | 原厂杜比音效外放，内置麦克风（含 RNNoise 降噪）与主动全双工；注：Siri 语音输入待补 `IOAudio2` DataSource 控件（`AUDIO-003`） |
| **电源** · 电池与充电 | ✅ | 电量与充电状态显示，小米原装 67W 充电器约 22.5W 快充，支持 80% 充电上限 |
| **影像** · 摄像头 | ✅ | 零证书前后双摄（`PianoCamera.app` + `sysextd`，纯 Linux 默认构建链内置），Photo Booth 实时预览与前后录像 |
| **媒体** · 视频硬件解码 | ✅ | Iris 视频核心 H.264 / HEVC 硬件解码（Safari、QuickTime、Chrome 流畅播放） |
| **浏览器** · Safari / Chrome GPU 加速 | ✅ | 免参数 WebGL 2 与 WebGPU（Adreno 830 硬件适配） |
| **引导** · 三系统切换（Android / macOS / Debian） | ✅ | UniXNU 引导菜单三系统切换（不触碰预留 Windows 分区） |
| **桌面与构建链** · 纯 Linux 全流程 | ✅ | 菜单栏 `PianoStatus.app`、灵动岛 `MenuBarAgent`、原生液态/动态壁纸、纯 Linux 零 Mac 全流程构建与安装链（无 Apple ID 提取 `MacOSX.sdk`） |
| **外设** · USB 主机 / OTG（10 Gbps + UASP） | ✅ | USB-C DRD 角色切换、10 Gbps SuperSpeed+ 外接 NVMe 硬盘盒实测（顺序写 **695 MB/s** / 顺序读 **584 MB/s** / 4K 随机读 7.1k IOPS）、UASP 与 `fskitd` 挂载已实机验证 |
| **应用** · 第三方 Metal 应用兼容 | 🔧 | 地图（Maps）、火炬之光 II 等已恢复正常渲染；QQ 7.0.6（Electron/ANGLE）局部渲染问题跟踪中（`GPU-005`） |
| **媒体** · 视频硬件编码（Iris VPU） | 🔧 | 480p / 1080p H.264 硬件编码自检已通过，系统级接入调试中 |
| **显示** · 外接显示器（USB-C DP） | 🔧 | 调试中 |
| **输入** · 自动旋转 | 🔧 | 加速度计数据已通，日常自动旋转调试中 |
| **电源** · 睡眠与唤醒 | ⏳ | 保护套与电源键策略已具备，物理实机待验证 |
| **影像** · FaceTime | ⏳ | 摄像头与麦克风权限已就绪，视频通话预览待验证 |

✅ 已在实机验证 · 🔧 调试中 · ⏳ 待验证

支持范围：小米平板 8 Pro · 原厂 ROM OS3.0.303.0 / OS4.0.5 · 不支持 144 Hz、指纹与 NPU。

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
- **已有持久化系统盘跨版本升级（如 `v0.7.2.x → v0.7.3`，升级前必做！）**：
  1. **不要直接用新镜像启动旧持久化盘**：新版 KC 的 TrustCache 会校验 `/Library/GPUBundles/NativeAdrenoMetalV2.bundle` 等用户态二进制签名，若磁盘上仍是旧版用户态文件，直接引导会卡在 Apple 进度条。
  2. **先在当前可进入的 macOS 里执行用户态升级包**：把新构建出的 `out/userland/userland-update.tar` 拷贝到平板 macOS 内解压并运行：

     ```bash
     tar -xf userland-update.tar
     sudo sh apply-update.sh
     ```

     `apply-update.sh` 会自动更新 `NativeAdrenoMetalV2`、HiDPI 显示器配置与用户态守护进程，并在 `--live` 模式下自动修复 `Wi-Fi → en0` 绑定（约 15 秒完成，无损保留全部 Wi-Fi、账号与个人数据）。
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
