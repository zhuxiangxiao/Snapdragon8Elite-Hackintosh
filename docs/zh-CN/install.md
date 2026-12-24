# 小米平板 8 Pro 安装教程

本教程面向所有人：从零准备输入、生成本机身份、按内存自动适配并
以零写入方式启动 macOS 27。只用 `fastboot boot`，不写任何分区。

> [!WARNING]
> - **先解锁再说**：小米的 Bootloader 解锁会清除整机数据，解锁前
>   请务必备份。解锁是小米官方流程，与本项目无关。
> - **只用 `fastboot boot`**，不要 `fastboot flash` 任何分区，
>   不要改分区表，不要碰 Android 的 `userdata` / `super` /
>   固件分区，也不要碰任何预留的 `windows` 分区。
> - 本项目不分发 Apple 系统文件、高通或小米固件。IPSW 和固件
>   请从官方渠道自行获取。

> 开发者与 AI Agent 从零构建？先看 [构建指南](../BUILD-GUIDE.md)。
> 遇到问题？先看 [故障排查](troubleshooting.md)。

## 目录

1. [开始之前与安全规则](#1-开始之前与安全规则)
2. [步骤一：准备输入](#2-步骤一准备输入)
3. [步骤二：生成本机身份](#3-步骤二生成本机身份)
4. [步骤三：按内存自动适配并构建](#4-步骤三按内存自动适配并构建)
5. [步骤四：路径 A——零写入临时 RAM 启动](#5-步骤四路径-a零写入临时-ram-启动)
6. [步骤五：路径 B/C——持久化与三系统切换](#6-步骤五路径-bc持久化与三系统切换)
7. [当前就绪度](#7-当前就绪度)

---

## 1. 开始之前与安全规则

| 项目 | 要求 |
| --- | --- |
| 硬件 | 小米平板 8 Pro（骁龙 8 至尊版 SM8750、Adreno 830） |
| 内存 | 12 / 16 / 24 GB。**已实机验证：24 GB + OS4.0.5**；12 / 16 GB 窗口参数已就绪，待实机验证 |
| 存储 | 256 / 512 GB / 1 TB UFS。纯内存临时模式不依赖容量；持久化由 `tooling/linux/gpt-layout.py` 动态读取本机 GPT |
| 系统版本 | OS3.0.303.0 或 OS4.0.5 |
| 构建机 | **纯 glibc Linux**（平板双系统 Debian 或任意 Debian/Ubuntu x86_64/aarch64，**零 Mac、零 Xcode**）。完整从零构建教程见 [`build-and-install.md`](build-and-install.md) |
| 屏幕 | 只支持 120 Hz |

硬规则：

- 首次一律走路径 A（零写入）。持久化是高级选项，见步骤五。
- 永远不要 `fastboot flash` `boot_a` / `boot_b`、`vendor_boot`、
  `init_boot` 或任何固件分区。
- 永远不要写入 `userdata`、`super`、`metadata`，也不要写入任何
  预留的 `windows` 分区——检测脚本只能读取它们的标签与边界。
- 不要给已经装过 macOS 的设备重建系统盘（seed）；纯内存临时模式用
  随包附带的 seed 即可。

## 2. 步骤一：准备输入

项目不分发 Apple / 高通 / 小米文件。每个输入都从官方渠道取，
并按 `build.lock.json` 里的 SHA-256 校验：

| 输入 | 来源 |
| --- | --- |
| 本仓库（含子模块 `Snapdragon8Elite-Hackintosh`） | GitHub |
| macOS 27.3（26C5035r）UniversalMac IPSW | Apple 官方下载 |
| 高通固件（GPU / Wi-Fi / 蓝牙） | 从用户自己平板的原厂分区（`vendor` / `odm`）或官方 OTA 中提取 |
| 设备固件（`boot_a` 等） | 本机备份（`fastboot getvar` / 备份工具） |

> [!NOTE]
> 纯 Linux 零 Mac 全链路构建脚本现已全部就绪：见 [`docs/zh-CN/build-and-install.md`](build-and-install.md)（包含完整的 Debian/Ubuntu `apt` 依赖清单、`apfs-dkms` + `apfsprogs`、`extract-macos-sdk.py`、纯 Linux IPSW 解密与 `make-systemos-linux.sh` / `make-k273-data-seed-linux.sh` / `gpt-layout.py`）。如果你手头已有已验证的单包，可直接跳至步骤四。

## 3. 步骤二：生成本机身份

每台设备必须生成自己的身份，不能复制别人的（查看 [`tools/gen-identity.py`](../../tools/gen-identity.py) · [直接下载](https://github.com/mccding/Snapdragon8Elite-Hackintosh/raw/main/tools/gen-identity.py)）：

```bash
python3 tools/gen-identity.py
```

该方法改编自 `sqlsec/Snapdragon-Hackintosh` 的
`gen-identity.py`（MIT 授权，见 `NOTICE`）。它生成五个字段，写入未入库的
`config/machine.env`（权限 0600），构建时由 `tooling/adt/make-piano-adt.py`
自动读取并注入：

| 字段 | 注入位置 |
| --- | --- |
| `PIANO_SERIAL`（10 位 Apple 随机化序列号） | ADT 根 `serial-number` |
| `PIANO_MLB`（17 位 Crockford 主板序列号） | ADT 根 `mlb-serial-number` + NVV3 bank |
| `PIANO_ROM`（6 字节本地管理单播 Wi-Fi MAC） | `/chosen/mac-address-wifi0` + NVV3 bank |
| `PIANO_MAC_PREFIX`（4 字节 MAC 前缀） | `PIANO_ROM` 的一致性校验基准 |
| `PIANO_PLATFORM_UUID`（UUIDv4） | 每台设备独立生成 |

`make-piano-adt.py` 同时注入 64 KiB 的 `NVV3` `/chosen/nvram-proxy-data`
（CRC32 校验，在 XNU 的 `4D1EDE05-…` GUID 下携带 `{MLB,ROM}`，配对
`/chosen/nvram-raw = 0`）——这就是 iCloud / Apple ID 依赖的 MLB/ROM 注入点
（早期文档的「无注入点」说法已失效；`--unique-chip-id` 仍按设备单独提供，
不由 `gen-identity.py` 生成）。身份不完整时构建会输出
醒目的 stderr 警告（`--require-identity` 则直接失败）。

## 4. 步骤三：按内存自动适配并构建

### 单包布局

```
Snapdragon8Elite-Hackintosh-package/
├── boot-piano-macos-ram-24g.img      # 24 GB 变体（21 GiB 窗口）
├── boot-piano-macos-ram-16g.img      # 16 GB 变体（13 GiB 窗口）
├── boot-piano-macos-ram-12g.img      # 12 GB 变体（8 GiB 窗口）
├── boot-piano-uefi-ram.img           # 仅 UEFI 镜像（菜单/调试用）
├── install-volatile.py               # 统一入口：检测内存 → 选变体 → 校验
├── manifest.json                     # 每个变体的 SHA-256、内存等级与窗口
├── ISSUE_TEMPLATE.md                 # 反馈模板
└── LICENSES/                         # 各组件许可证
```

总大小约 655 MiB（三个 macOS 镜像各约 214 MiB + UEFI 镜像
约 11 MiB）。选择预建变体 + 自动选择脚本，而不是在用户电脑
上重打包镜像：FD / DTB / KC / trustcache / seed 与内存无关，
只构建一次并共享，变体之间只差 ADT 的 `--ram-window` 与
`data-volatile-mib` 两个参数。预建变体都在构建机上验证过，
用户电脑端零重写，杜绝重打包引入的启动故障。

开源边界：公开仓库不分发 `.img`、KC、seed 或 Apple / 高通
二进制。公开用户用自己的 IPSW 和设备固件，本地构建出上面
完全相同的单包布局；拿到已验证包的人走同一入口
`install-volatile.py`。

### 内存窗口映射

| 内存 | XNU 窗口 | 临时 Data 盘 | 状态 |
| --- | --- | --- | --- |
| 24 GB | 21 GiB（`0x540000000`） | 3 GiB | **已验证**（fix14-21g） |
| 16 GB | 13 GiB（`0x340000000`） | 3 GiB | 待验证 |
| 12 GB | 8 GiB（`0x200000000`） | 2 GiB | 待验证 |

### 为什么只有两个参数随内存变化

FD、DTB、内核集合（KC）、trustcache 和 seed 与内存无关，构建
一次、三个内存等级共用。随内存变化的只有：

- ADT 的 `--ram-window`（内存窗口）；
- `data-volatile-mib`（临时 Data 盘大小）。

### 内存自动判定规则

主方法：`adb shell cat /proc/meminfo`，解析 `MemTotal`（单位 kB）：

| `MemTotal` | 变体 | XNU 窗口 | 临时 Data 盘 | 状态 |
| --- | --- | --- | --- | --- |
| ≥ 18 GiB（约 18,874,368 kB；24 GB 机读数约 22,966,628 kB） | `24g` | 21 GiB（`0x540000000`） | 3 GiB | ✅ 已验证（24 GB / OS4.0.5） |
| ≥ 13 GiB 且 < 18 GiB | `16g` | 13 GiB（`0x340000000`） | 3 GiB | ⏳ 待实机验证 |
| < 13 GiB | `12g` | 8 GiB（`0x200000000`） | 2 GiB | ⏳ 待实机验证 |

12 GB 够用：压缩后的 seed 只有约 82.9 MB 非零页常驻内存，
加上 8 GiB 窗口与 2 GiB 临时 Data 盘仍有余量。

**不用 `fastboot getvar` 判定内存**：小米 / 高通 ABL 在不同
Bootloader 版本间不保证有标准化的 DDR / RAM 大小变量。

`adb` 不可用时（例如平板已进 fastboot 或未开 USB 调试）：
安全回退到 `12g` 变体（8 GiB 窗口能安全装入 12 / 16 / 24 GB
硬件），或经用户确认后显式指定 `--ram 24|16|12` 覆盖。

### `install-volatile.py` 做什么

```bash
python3 install-volatile.py
```

1. 按上表自动判定内存并选变体；
2. 按 `manifest.json` 校验变体 SHA-256；
3. 打印确切的 `fastboot boot` 命令。

### 容量自动判定规则

- **路径 A（`data-persist=0`）**：不依赖 UFS 容量（256 GB /
  512 GB / 1 TB 完全相同），不读不写任何 UFS 分区。
- **路径 B/C（未来持久化）**：只读检测——`adb shell`
  （`cat /sys/block/sda/size`、`sgdisk -p /dev/block/sda`）
  或支持时的 `fastboot getvar partition-size:macos`。按 GPT
  标签查找分区（`native-ufs-root-part=macos`），不用写死的
  分区号或固定结束 LBA（`257780730` 只是本机 1 TB 设备的
  数值）；动态计算
  `data-store-lba = store_first(macos_end_lba, store_blocks)`
  并用 `check_store_size` 校验后才可写入。检测器必须识别并
  排除 Android 分区（`userdata`、`super`、`metadata`、
  `boot_b`、全部固件分区）和任何预留的 `windows` 分区；
  计划 LBA 与它们重叠或布局无法识别时，立即以非零状态退出。

### 构建门禁与固件钉

每个变体在打包前都必须通过 `tools/check-kc-gates.py` 的 5 项
KC / 镜像二进制硬门禁（keep-set 闭包、NativeUfs 符号 ABI、
存储守卫、trustcache 配对、内存窗口上限），`build.sh` 会在
链接前自动运行它；构建前 `gen/` 会被自动清理，防止旧 ROM
的固件钉残留。

GPU 固件钉由 `tooling/metal/stage-piano-gpu-firmware.py
--auto-pins` 从用户自己提取的固件 blob 自动生成匹配的
`Pins.h` + `Firmware.c`，同时支持 OS3.0.303 与 OS4.0.5；
提取出的专有固件 blob 永远不要提交到仓库。

### 构建者步骤（纯 Linux 零 Mac 完整链路）

完整命令与依赖清单见 [`docs/zh-CN/build-and-install.md`](build-and-install.md)（或运行 `bash tooling/linux/build-all-linux.sh --dry-run`）：

1. 运行 `sudo bash tooling/linux/install-host-deps.sh` 安装全部 Debian/Ubuntu 依赖、`apfs-dkms`/`apfsprogs`、`ipsw`、`/opt/unixnu-linux`（`ld64-956.6`）与 Rust `nightly`；
2. 用 `7z x` + `tooling/linux/extract-macos-sdk.py` 纯 Linux 提取 `MacOSX.sdk`；
3. 运行 `tooling/repro/fetch-ipsw.py`（Linux `ipsw fw aea` + `lzfse`）、`tooling/k273/make-systemos-linux.sh`（10240 MiB）、`tooling/userland/make-k273-data-seed-linux.sh` 与 `tooling/k273/make-root-image.sh`；
4. `python3 tools/gen-identity.py` 生成本机三码；
5. 构建内核、FD、kext、Metal V2、KC 与 120 Hz RAM 镜像并过 `tools/check-kc-gates.py` 6/6 硬门禁；
6. 用 `tooling/linux/gpt-layout.py` 校验分区后安全写入 `/dev/disk/by-partlabel/macos`，随后 Windows `fastboot boot`。

## 5. 步骤四：路径 A——零写入临时 RAM 启动

推荐给所有人先走这一步：`data-persist=0`、零 UFS 写入、
不依赖 UFS 容量。

1. **前置条件**：OS3.0.303.0 或 OS4.0.5、Bootloader 已解锁、
   电脑装有 `adb` + `fastboot` + Python 3。
2. **连接并运行入口脚本**：

   ```bash
   python3 install-volatile.py
   ```

   自动判定内存 → 选变体 → 按 `manifest.json` 校验 SHA-256 →
   打印命令。
3. **进入 fastboot 并启动**：

   ```bash
   fastboot boot boot-piano-macos-ram-<variant>.img
   ```

   `<variant>` 为 `24g` / `16g` / `12g`。
4. **首次启动检查**：UniXNU 菜单出现后进入 macOS 桌面
   （Finder / Dock / Terminal 可用），首次启动需要几分钟。
   系统只在内存里运行，关机即消失，设备没有任何改动。
5. **返回 Android**：正常关机再开机即可（全程没有刷机）。
6. **提交反馈**：用包内 `ISSUE_TEMPLATE.md` 提交 GitHub Issue，
   写明系统版本、内存大小、镜像变体 SHA-256 与控制台日志。

## 6. 步骤五：路径 B/C——持久化与三系统切换

> [!WARNING]
> 这是高级方法，自动化脚本尚未就绪。不要自行分区，不要碰
> Android 分区或任何 `windows` 分区。

持久化 Data 需要一个名为 `macos` 的 GPT 分区。`data-store-lba`
必须按该分区的**实际结束 LBA** 计算
（`store_first(end, store_blocks)`），不能写死
`257780730`——那只是本机 1 TB 设备的数值。计算结果须通过
`check_store_size` 校验与只读的 `detect-layout.py` 检查。

启动架构是 UniXNU 菜单：`boot_a` 里的 BootShim + UniXNU FD
→ ESP 上的 `unixnu.toml` → macOS / Android（MiOS）/ Debian；
可选的 `windows` 分区严格排除在外。

自动化分区 / 安装脚本（`detect-layout.py` / `plan.py` /
`apply.sh`）尚未发布，发布前不会写入任何分区。

### 6.1 已装机老用户一键热升级（免重刷系统卷）

已装机老用户无需重刷系统卷即可升级到新运行时，三步：

1. 解锁历史手工不可变标志：

   ```bash
   sudo chflags -R nouchg,noschg /private/var/piano /usr/local/libexec/piano-*
   ```

2. 首次或系统大版本更新后，用本机原生 MenuBarAgent 预置灵动岛（bindfs 零系统卷写入、不触 TrustCache）：

   ```bash
   sudo ./tooling/native/piano-bluetooth/install-dynamic-island.sh --binary <原生MenuBarAgent路径> --mode bindfs
   ```

   回滚：`sudo umount /System/Library/CoreServices/MenuBarAgent.app/Contents/MacOS`

3. 一键同步（PianoStatus 为 Aqua LaunchAgent，重登桌面自动拉起，**勿 `launchctl bootstrap`**）：

   ```bash
   sudo ./tooling/userland/sync-runtime.sh --apply --gpu-bundle <GPU目录> --bt-runtime-dir <BT运行时目录> --piano-status <PianoStatus产物目录> --dynamic-island <BT运行时目录>
   ```

## 7. 当前就绪度

| 项目 | 状态 |
| --- | --- |
| 24 GB / 1 TB / OS4.0.5 持久化 RAM 启动（`data-persist=2`，fix14-21g） | ✅ 已验证 |
| 24 GB 纯内存临时模式（`data-persist=0`） | ✅ 已验证（2026-11-12） |
| 12 / 16 GB 窗口变体 | ⏳ 待实机验证 |
| 256 / 512 GB 容量 | ⏳ 待验证 |
| `install-volatile.py` | ✅ 已实现（离线单测通过，待 12/16 GB 真机验证） |
| `gen-identity.py` | ✅ 已实现（[直接下载](https://github.com/mccding/Snapdragon8Elite-Hackintosh/raw/main/tools/gen-identity.py)，离线单测通过） |
| 纯 Linux 零 Mac IPSW → SystemOS → Seed → `root.img` → 镜像全链路 | ✅ 已实现（`install-host-deps.sh`、`extract-macos-sdk.py`、`make-systemos-linux.sh`、`make-k273-data-seed-linux.sh`、`gpt-layout.py`、`build-all-linux.sh`） |
| 持久化（路径 B/C） | ✅ `gpt-layout.py` 只读规划与保护校验已就绪，按 [`build-and-install.md`](build-and-install.md) §7 操作 |

有问题先看 [故障排查](troubleshooting.md)，再提交 Issue。
