# 小米平板 8 Pro（`piano` / SM8750）零基础三系统实战教程：保留 Android + 安装 Ubuntu 26.04 + 100% 纯 Linux 编译并启动 macOS 27.3

> **适用机型**：小米平板 8 Pro（代号 `piano`，骁龙 8 至尊版 / SM8750，支持 8 GB / 12 GB / 16 GB / 24 GB 内存、256 GB / 512 GB / 1 TB 存储）  
> **目标形态**：**免 Root** 保留原厂 Android + A 槽冷启动 Ubuntu 26.04 主线 Linux + 在平板 Ubuntu 内 **100% 纯 Linux（零 Mac 编译机、零 Xcode、零 Apple ID）** 从零编译、签名、打包并启动 **120 Hz 原生硬件加速（Native Metal V2）+ 大容量持久化 Data 卷** 的 macOS 27.3 (`26C5035r`)  
> **适用读者**：普通上手用户（照命令复制执行）与 AI Agent（每章均附前置条件、破坏性操作确认闸口与验收断言）

---

## 目录

- [第 0 章：架构总览、安全红线与前置准备](#第-0-章架构总览安全红线与前置准备)
- [第 1 章：免 Root 纯内存备份、本机标定提取与 HyperOS 4 适配](#第-1-章免-root-纯内存备份本机标定提取与-hyperos-4-适配)
- [第 2 章：三系统 GPT 分区规划与安装 Ubuntu 26.04（A 槽冷启动）](#第-2-章三系统-gpt-分区规划与安装-ubuntu-2604a-槽冷启动)
- [第 3 章：平板 Ubuntu 纯 Linux 构建环境配置（含国内加速源）](#第-3-章平板-ubuntu-纯-linux-构建环境配置含国内加速源)
- [第 4 章：100% 纯 Linux 构建并写入 macOS 27.3 系统卷 (`root.img`)](#第-4-章100-纯-linux-构建并写入-macos-273-系统卷-rootimg)
- [第 5 章：100% 纯 Linux 编译内核、UEFI FD、原生驱动与 Native Metal V2](#第-5-章100-纯-linux-编译内核uefi-fd原生驱动与-native-metal-v2)
- [第 6 章：三码 ADT、持久化大容量 Data 卷、6/6 硬门禁与 RAM 镜像打包](#第-6-章三码-adt持久化大容量-data-卷66-硬门禁与-ram-镜像打包)
- [第 7 章：主机拉回镜像、`fastboot boot` 进桌面与三系统切换/回滚](#第-7-章主机拉回镜像fastboot-boot-进桌面与三系统切换回滚)
- [第 8 章：接入纯 UniXNU ESP 多系统菜单（`tooling/linux/deploy-esp-multiboot.py`，免电脑直启，与 HyperOS / Linux 共存）](#第-8-章接入纯-unixnu-esp-多系统菜单toolinglinuxdeploy-esp-multibootpy免电脑直启与-hyperos--linux-共存)
- [附录：AI Agent 执行检查点与隐私保护规范](#附录ai-agent-执行检查点与隐私保护规范)

---

## 第 0 章：架构总览、安全红线与前置准备

### 0.1 核心思路与职责分工

整个流程无需 Android Root（不需要 Magisk / KernelSU），无需另一台 Mac 参与编译，也无需登录 Apple ID：

| 设备 | 职责 |
|---|---|
| **宿主电脑**（Windows / macOS / Linux 均可） | 仅用于：① 运行 `fastboot` / `telnet` / `ssh` / `scp`；② 保存原厂 UFS 全量备份；③ 从平板拉回编译好的 macOS RAM 引导镜像并执行 `fastboot boot` |
| **小米平板 8 Pro（Ubuntu 26.04 模式）** | 承担 **100% 编译、交叉链接、4K AMFI 签名、Trustcache、APFS 镜像封装、KC 链接、ADT 注入与 `macos` 分区写入** |

### 0.2 四条不可逾越的安全红线

| 编号 | 红线 | 原因 |
|---|---|---|
| **R1** | **绝对禁止对 macOS 镜像执行 `fastboot flash boot_a` / `boot_b`** | macOS 始终通过 **`fastboot boot <ram-image.img>`** 内存引导；写入引导槽位极易导致无法开机 |
| **R2** | **改写 GPT 分区表前，必须完成 6 个 UFS LUN + 关键原厂分区冷备份** | 任何时候都可 100% 无损恢复原厂 Android |
| **R3** | **若平板已有预留系统分区（如 `windows`），严禁触碰或覆盖其边界** | 任何分区规划仅重切原 `userdata` 末尾空间 |
| **R4** | **持久化 Data 卷（`PIANO_DATA_PERSIST=2`）启用并锁定基础种子后，严禁重新覆盖 `scratch-data.img` 或更改 `data-store-lba`** | 防止清空 macOS 个人数据卷 |

### 0.3 前置依赖与参考仓库

1. **平板前提**：
   - 小米平板 8 Pro 已解锁 Bootloader（**不需要 Root**）；
   - 已充满电（建议电量 `>= 70%`），准备一根稳定的 USB 数据线。
2. **宿主电脑软件**：
   - `fastboot`、`adb`（Android Platform Tools）
   - `git`、`python3`、`curl`、`ssh`、`scp`、`telnet`（或 `nc`）
   - 若涉及自定义 GPT 分区：`sgdisk`（`gdisk`）或直接在维护模式/Ubuntu 中操作
3. **克隆两个上游开源仓库到宿主电脑工作目录 `<WORK_DIR>`**（例如 `~/piano-work`）：

```bash
export WORK_DIR=~/piano-work
mkdir -p "$WORK_DIR" && cd "$WORK_DIR"

git clone https://github.com/yzddmr6/xiaomipad-8pro-mainline.git
git clone https://github.com/mccding/Snapdragon8Elite-Hackintosh.git
```

### 0.4 存储容量规划参考（256 GB / 512 GB / 1 TB）

> **硬约束**：
> - `xiaomipad-8pro-mainline` 预构建的 `root.sparse.img` 为固定 **60 GiB**，因此 **`linux_rootfs` 必须 `>= 60 GiB`**；
> - 若要在平板 Ubuntu 内 100% 本地完成 macOS 27.3 编译、IPSW 解密与镜像组装，**`linux_data`（挂载为 `/home`）建议 `>= 80 GiB`**（峰值占用约 65–75 GiB；将 `root.img` 刷入 `macos` 分区并清理中间镜像后可释放约 34 GiB）。

| 机型存储 | `userdata` (Android) | `linux_rootfs` (`/`) | `linux_data` (`/home`) | `macos` 分区（含 `root.img` + 持久化 Data 卷） |
|---|---|---|---|---|
| **1 TB**（推荐示例） | `80 GiB` | `60 GiB` | `80 GiB` | 剩余全部（约 `717.5 GiB` → `25.2 GiB` 系统卷 + **`680 GiB`** 持久化 Data 卷 + `1 GiB` 保留区） |
| **512 GB** | `64 GiB` | `60 GiB` | `80 GiB` | 剩余全部（约 `265 GiB` → `25.2 GiB` 系统卷 + **`230 GiB`** 持久化 Data 卷 + `1 GiB` 保留区） |
| **256 GB** | `48 GiB` | `60 GiB` | `72 GiB` | 剩余全部（约 `50 GiB` → `25.2 GiB` 系统卷 + **`20 GiB`** 持久化 Data 卷 + `1 GiB` 保留区） |

### 0.5 内存规格适配总表（8 GB / 12 GB / 16 GB / 24 GB）

不同内存规格之间，**UEFI FD、XNU 内核、27 个原生驱动、Native Metal V2、`root.img` 全部 100% 通用，不需要按内存重新编译**。唯一需要按内存规格区分的，是 **ADT 中的 XNU 连续主内存窗口（`/chosen:darwinboot-memory-size` / `PIANO_RAM_WINDOW`）**，以及 8 GB / 12 GB 机型在平板本地编译时的 Swap 配置。

**硬件原理**：SM8750 低段约 **3 GiB**（`0x80000000` 附近 + `0x880000000..0x8c0000000`）包含高通固件、Gunyah Hypervisor 与开机显存空洞，无法直接交给 XNU 当单段主内存；从 **`0x8c0000000` 往上** 才是无空洞连续内存区（因此 XNU 可得主内存约等于 `总内存 - 3 GiB`，扣除 2 MiB 块对齐余量）。低段剩余零散空闲内存则由 `--extra-ram` 统一回收为 GPU Tier 专用池。

| 内存规格 | `0x8c0000000` 以上连续区 | 推荐窗口值 (`PIANO_RAM_WINDOW`) | `~/.config/piano/env` 关键变量 | 本地编译 Swap 建议 | 实测支持状态 |
|---|---|---|---|---|---|
| **24 GB** | **21 GiB** (`0x8c0000000..0xe00000000`) | `0x53fe00000`（21 GiB - 2 MiB） | `PIANO_RAM_GB=24`<br>`PIANO_EXTRA_RAM=1` | 无需额外 Swap（`JOBS=$(nproc)`） | 完整实机验证（含 ~802 MiB GPU 池） |
| **16 GB** | **13 GiB** (`0x8c0000000..0xc00000000`) | `0x33fe00000`（13 GiB - 2 MiB，仓库默认） | `PIANO_RAM_GB=16`<br>`PIANO_EXTRA_RAM=1` | 无需额外 Swap（`JOBS=$(nproc)`） | 完整实机验证，开箱即用 |
| **12 GB** | **9 GiB** (`0x8c0000000..0xb00000000`) | `0x23fe00000`（9 GiB - 2 MiB）或保守 `0x200000000`（8 GiB） | `PIANO_RAM_GB=12`<br>`PIANO_EXTRA_RAM=1` | 建议开 **8 GiB** Swapfile（`JOBS=6`） | 开箱支持（DarwinBoot > 8 GiB 自动收缩保底 8 GiB） |
| **8 GB** | **约 4–5 GiB**（低于 8 GiB） | **不可用默认/12G/16G 档**；按实机 `/proc/iomem` 显式设 `0x100000000`（4 GiB）或 `0x13fe00000`（5 GiB - 2 MiB） | `PIANO_RAM_WINDOW=0x100000000`（或实测 `0x13fe00000`）<br>`PIANO_EXTRA_RAM=1` | **必须**开 **12–16 GiB** Swapfile（`JOBS=4`）防 LLVM/XNU 编译 OOM | 实验档位（详见第 6.3 节 8 GB 专项步骤） |

> **为什么 8 GB 机型不能直接拿 12G/16G/24G 镜像启动？**  
> DarwinBoot 的自动缩容下限（`DARWIN_WINDOW_FLOOR`）固定为 **`8 GiB` (`0x200000000`)**：只要 ADT 请求超过 8 GiB，而本机连续区不足 8 GiB，DarwinBoot 会直接拒启。相反，只要在 ADT 中**直接请求 `<= 本机实际连续块`**（`256 MiB` 至 `21 GiB` 间任意 `2 MiB` 对齐值，如 `0x100000000` = 4 GiB），同一份 UEFI FD 会精确按该值分配，无需改动 UEFI 固件。

---

## 第 1 章：免 Root 纯内存备份、本机标定提取与 HyperOS 4 适配

### 1.1 下载 `xiaomipad-8pro-mainline` Release 资产

前往 `https://github.com/yzddmr6/xiaomipad-8pro-mainline/releases` 下载最新 Release（本文以 `v1.6.7` 为例）到 `$WORK_DIR/release/`，至少包含：

- `boot-ram-maintenance.img`（免 Root 纯内存维护环境）
- `boot-ram-check.img`（纯内存 Ubuntu 试启动镜像，不改写槽位）
- `root.sparse.img.zst`（Ubuntu 26.04 根文件系统稀疏镜像）
- `boot.img`、`vendor_boot.img`、`init_boot.img`、`dtbo.img`（Ubuntu 引导四件套）
- `SHA256SUMS`（校验文件）

下载后务必校验完整性并解压 `root.sparse.img.zst`：

```bash
cd "$WORK_DIR/release"
sha256sum -c SHA256SUMS   # macOS 主机使用 shasum -a 256 -c SHA256SUMS
zstd -d root.sparse.img.zst -o root.sparse.img
```

### 1.2 启动免 Root 维护镜像并建立 USB 网络

1. 平板关机后按住 **音量下 + 电源键** 进入 **Fastboot** 模式，连接 USB 线到宿主电脑。
2. 确认设备已识别，并用 **纯内存引导** 启动维护环境（不刷写任何分区）：

```bash
fastboot devices
fastboot boot "$WORK_DIR/release/boot-ram-maintenance.img"
```

3. 等待约 10–15 秒，宿主电脑会出现一块 USB 网卡（RNDIS / CDC Ethernet）。将宿主端该网卡配置为静态地址（维护镜像默认子网：宿主网关位 `.1`、平板维护地址位 `.2`，子网段见 `xiaomipad-8pro-mainline` docs/INSTALL.md；若未自动获取），然后测试连通性（下文 `<MAINT_IP>` 即平板维护地址）：

```bash
ping -c 2 <MAINT_IP>
telnet <MAINT_IP> 2323
```

> **提示**：维护镜像内的可写内存盘在 **`/run/`**（tmpfs），请把临时打包文件放在 `/run/` 下而不要放在 `/tmp/`。

### 1.3 全量只读备份 6 个 UFS LUN GPT 与原厂分区

在维护模式 shell（`telnet <MAINT_IP> 2323`，即第 1.2 节的平板维护地址）中执行只读备份检查，并将备份拉回宿主电脑 `$WORK_DIR/backup/`（**严禁把个人备份目录提交到任何 Git 仓库**）：

1. 在维护模式中检查分区表与当前活跃槽位：

```sh
mkdir -p /run/backup
for d in sda sdb sdc sdd sde sdf; do
  dd if=/dev/$d of=/run/backup/gpt-${d}-primary.bin bs=4096 count=34
  sgdisk -p /dev/$d > /run/backup/sgdisk-${d}.txt
done
cat /proc/cmdline > /run/backup/cmdline.txt
```

2. 按 `xiaomipad-8pro-mainline/docs/INSTALL.md` 与 `docs/RESTORE-STOCK.md` 中的只读备份步骤，把当前槽位原厂 `boot`、`init_boot`、`vendor_boot`、`dtbo`、`vbmeta`、`vbmeta_system` 以及 `persist`、`modemst1/2`、`fsg`、`nvdata` 等关键分区全部导出并传回宿主电脑 `$WORK_DIR/backup/`，校验非零大小与 SHA-256。

### 1.4 提取本机 7 项私有硬件标定与无线地址

仍在维护模式中，遵循 `xiaomipad-8pro-mainline/docs/INSTALL.md` 提取本机专属文件并保存到宿主电脑 `$WORK_DIR/device-private/`：

| 文件名 | 用途 |
|---|---|
| `thp-calibration.json` | 屏幕触控 IC（Goodix / BOE 等）出厂标定参数 |
| `wlan-address` | 本机固定 Wi-Fi MAC 地址 |
| `bluetooth-address` | 本机固定蓝牙 MAC 地址（**后续 macOS 蓝牙/隔空投送必须传入**） |
| `sensor-registry.tar` | 本机传感器注册表 |
| `boot-profile.json` | 本机原厂 AVB 引导头参数与回滚索引 |
| `boot-signing.pem` | 本机 AVB 重签密钥 |
| `boot-partitions.json` | 本机引导分区布局元数据 |

### 1.5 BOE 屏幕关键检查：必须设置 `"invert_y": true`

在维护模式（或首次进入 Ubuntu 后）检查当前平板面板厂商：

```sh
dmesg | grep -iE 'panel|boe|csot|thp'
cat /run/private/thp-calibration.json
```

> **BOE 屏铁律**：如果屏幕为 **BOE 面板**（例如 `thp-calibration.json` 中 `project_vendor_id` 为 `26`，或内核日志明确显示 `BOE` 面板），**必须在 `thp-calibration.json` 顶层显式加入 `"invert_y": true`**，否则进入 Ubuntu 后触摸上下颠倒！

```json
{
  "invert_y": true,
  "project_vendor_id": 26
}
```

### 1.6 HyperOS 4 回滚索引适配（仅原厂系统较新时需要）

如果原厂 Android（例如 HyperOS 4）的 `boot-profile.json` 中 AVB `rollback_index` 高于 Release 预编译包（例如 `1785542400` 高于 `1769904000`），**无需降级 Android**——直接使用 `xiaomipad-8pro-mainline` 提供的工具，以本机提取的 `boot-profile.json` + `boot-signing.pem` 对 Release 的 Ubuntu 引导镜像重打包并重签，再使用 `avbtool.py verify_image` 校验通过即可。

**✅ 第 1 章验收断言**：
- 宿主 `$WORK_DIR/backup/` 包含 6 个 LUN GPT 备份 + 原厂引导分区备份；
- 宿主 `$WORK_DIR/device-private/` 完整包含上述 7 项文件，且 BOE 屏已确认 `"invert_y": true`。

---

## 第 2 章：三系统 GPT 分区规划与安装 Ubuntu 26.04（A 槽冷启动）

### 2.1 离线生成并校验三系统 GPT 分区表

> **⚠️ AI Agent 检查点 1**：在任何写盘操作前，必须向用户展示新旧分区起止 LBA 与容量对照表，确认 **未修改除 `userdata` 末尾以外的任何原厂分区**，获得明确确认后再写入。

以 **1 TB 机型（Android 80 GiB + `linux_rootfs` 60 GiB + `linux_data` 80 GiB + `macos` 剩余 ~717.5 GiB）** 为例（所有逻辑扇区大小为 `4096` 字节，分区 1 MiB 对齐）：

1. 在宿主电脑或维护模式中，基于 `gpt-sda-primary.bin` 仅收缩原 `userdata` 到目标容量（如 `80 GiB`），并在其后的未分配空间按顺序新建三个 GPT 分区：
   - `linux_rootfs`：`60 GiB`（Linux filesystem GUID `0FC63DAF-8483-4772-8E79-3D69D8477DE4`）
   - `linux_data`：`80 GiB`（Linux filesystem GUID `0FC63DAF-8483-4772-8E79-3D69D8477DE4`）
   - `macos`：剩余全部空间（Apple APFS GUID `7C3457EF-0000-11AA-AA11-00306543ECAC` 或基础数据分区，标签名严格为 `macos`）
2. 执行 `sgdisk --verify` 确认零重叠、CRC32 全部通过，并核对原厂分区 `1..N-1` 的起止 LBA 100% 不变。
3. 在维护模式中，**先写备份 GPT，再写主 GPT**，最后用 `partprobe /dev/sda` 与 `sgdisk -v /dev/sda` 读回校验。

> **保留原厂 Android 的说明**：缩小 `userdata` 后，若原厂 Android 需要重新格式化缩小后的 `userdata`，请在首次回切 Android 时按原厂 Recovery 提示格式化 Data（仅影响 Android 数据，不影响 `linux_*` 与 `macos` 分区）。

### 2.2 写入 Ubuntu 26.04 根文件系统并预置本机标定

> **⚠️ AI Agent 检查点 2**：向用户确认 `linux_rootfs`、`linux_data` 与 `macos` 分区号无误后再执行写入。

1. 平板重启回 Fastboot（或直接在维护模式写入），刷入 `root.sparse.img` 到 `linux_rootfs` 并格式化 `linux_data`：

```bash
# 方式 A：在 Fastboot 下由宿主电脑直接刷入 linux_rootfs
fastboot flash linux_rootfs "$WORK_DIR/release/root.sparse.img"
```

2. 再次纯内存引导 `boot-ram-maintenance.img`，在维护模式中初始化 `linux_data` 并注入本机 7 项标定文件：

```sh
# 格式化 linux_data（仅首次执行！）
mkfs.ext4 -L linux_data /dev/disk/by-partlabel/linux_data

# 挂载 linux_rootfs 并写入本机标定
mkdir -p /run/mnt/root
mount /dev/disk/by-partlabel/linux_rootfs /run/mnt/root
mkdir -p /run/mnt/root/etc/piano

# 将第 1 章提取的 7 项文件（含 BOE 的 invert_y: true）放入 /run/mnt/root/etc/piano/
cp /run/private/thp-calibration.json /run/mnt/root/etc/piano/
cp /run/private/wlan-address         /run/mnt/root/etc/piano/
cp /run/private/bluetooth-address    /run/mnt/root/etc/piano/
cp /run/private/sensor-registry.tar  /run/mnt/root/etc/piano/
cp /run/private/boot-profile.json    /run/mnt/root/etc/piano/
cp /run/private/boot-signing.pem     /run/mnt/root/etc/piano/
cp /run/private/boot-partitions.json /run/mnt/root/etc/piano/

# 在 /etc/fstab 中挂载 linux_data 到 /home（按实际 UUID 或 PARTLABEL）
grep -q 'PARTLABEL=linux_data' /run/mnt/root/etc/fstab || \
  echo 'PARTLABEL=linux_data /home ext4 defaults,noatime 0 2' >> /run/mnt/root/etc/fstab

sync && umount /run/mnt/root
```

### 2.3 纯内存试启动 Ubuntu 并提交到 A 槽冷启动

1. 重启进入 Fastboot，先用纯内存校验镜像试启动（此时不修改 A 槽）：

```bash
fastboot boot "$WORK_DIR/release/boot-ram-check.img"
```

2. 平板进入 Ubuntu 26.04 桌面后，完成首次用户设置（下文以 `<LINUX_USER>` 表示你创建的用户名），确认：
   - 触控方向正确（BOE 屏上下不颠倒）；
   - Wi-Fi / 蓝牙 MAC 与本机 `wlan-address` / `bluetooth-address` 一致；
   - 连接 Wi-Fi，打开终端启用 SSH 并记录平板局域网 IP（`<TABLET_IP>`）：

```bash
sudo apt-get update && sudo apt-get install -y openssh-server
sudo systemctl enable --now ssh
ip -4 addr show wlan0
```

3. **提交 Ubuntu 到 A 槽（保留 Android 一键回切）**：

> **⚠️ AI Agent 检查点 3**：写入 A 槽前必须得到用户明确确认。

```bash
# 导入原厂 Android 引导备份供日后互切
sudo piano-boot-switch import-android

# 为当前运行的 Ubuntu 内核生成并签名引导集（不立刻改写 A 槽）
sudo piano-boot-update "$(uname -r)"

# 正式切换 A 槽为 Ubuntu 并冷重启验证
sudo piano-boot-switch to-ubuntu --reboot
```

**✅ 第 2 章验收断言**：
- 拔掉 USB 线，平板能直接冷启动进入 Ubuntu 26.04 桌面（约 14 秒）；
- `df -h / /home` 显示 `/` 约 `60G`、`/home` 约 `80G`；
- `lsblk -o NAME,PARTLABEL,SIZE /dev/sda` 显示 `macos` 分区存在且大小符合预期；
- 宿主电脑可以通过 `ssh <LINUX_USER>@<TABLET_IP>` 稳定登录平板 Ubuntu。

---

## 第 3 章：平板 Ubuntu 纯 Linux 构建环境配置（含国内加速源）

> 以下 **第 3 章至第 6 章** 的全部命令均在 **平板 Ubuntu 26.04 终端（或通过 SSH 登录平板）** 中执行，**不在宿主电脑上编译任何代码**。

### 3.1（可选）配置国内加速源（中国大陆强烈建议）

Ubuntu 26.04 ARM64 使用 DEB822 格式源配置，执行以下命令切换至清华大学镜像源（APT、pip、Rust、LLVM）：

```bash
# 1. Ubuntu 26.04 ARM64 (ubuntu-ports) APT 源
sudo cp /etc/apt/sources.list.d/ubuntu.sources /etc/apt/sources.list.d/ubuntu.sources.bak
sudo sed -i 's|http://ports.ubuntu.com/ubuntu-ports|https://mirrors.tuna.tsinghua.edu.cn/ubuntu-ports|g' \
  /etc/apt/sources.list.d/ubuntu.sources

# 2. pip 镜像
mkdir -p ~/.config/pip
cat > ~/.config/pip/pip.conf <<'EOF'
[global]
index-url = https://pypi.tuna.tsinghua.edu.cn/simple
trusted-host = pypi.tuna.tsinghua.edu.cn
EOF

# 3. Rustup / Cargo 国内镜像（rsproxy.cn）
cat >> ~/.bashrc <<'EOF'
export RUSTUP_DIST_SERVER="https://rsproxy.cn"
export RUSTUP_UPDATE_ROOT="https://rsproxy.cn/rustup"
EOF
source ~/.bashrc
mkdir -p ~/.cargo
cat > ~/.cargo/config.toml <<'EOF'
[source.crates-io]
replace-with = 'rsproxy-sparse'
[source.rsproxy-sparse]
registry = "sparse+https://rsproxy.cn/index/"
[net]
git-fetch-with-cli = true
EOF
```

### 3.2 安装完整 Linux 构建依赖包与 `lld-24`

1. 克隆公开仓到平板 `/home/<LINUX_USER>/work/Snapdragon8Elite-Hackintosh`：

```bash
mkdir -p ~/work && cd ~/work
git clone https://github.com/mccding/Snapdragon8Elite-Hackintosh.git
cd Snapdragon8Elite-Hackintosh
```

2. 安装完整基础依赖（覆盖 XNU 交叉编译、UEFI EDK2、APFS 制作、Metal V2、Python 门禁与镜像打包）：

```bash
sudo apt-get update
sudo apt-get install -y \
  build-essential clang lld llvm llvm-dev \
  gcc-aarch64-linux-gnu g++-aarch64-linux-gnu \
  nasm acpica-tools cmake ninja-build meson pkg-config \
  bison flex gperf libssl-dev libffi-dev libzstd-dev zlib1g-dev \
  liblzma-dev libxml2-dev libncurses-dev libfuse3-dev \
  dosfstools mtools parted gdisk 7zip zstd fuse3 \
  dkms apfsprogs pahole dwarves \
  git curl wget rsync unzip cpio xz-utils \
  python3 python3-pip python3-venv python3-dev \
  python3-pefile python3-yaml python3-requests python3-cryptography \
  python3-mako python3-packaging python3-toml \
  uuid-dev libelf-dev bc kmod
```

3. **安装 `lld-24`（Native Metal V2 `arm64e` `-fixup_chains` + PAC 链接必需）**：

```bash
# 添加 apt.llvm.org / 清华镜像 llvm-apt 源并安装 lld-24
curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key | \
  sudo gpg --dearmor -o /usr/share/keyrings/llvm-archive-keyring.gpg
echo "deb [signed-by=/usr/share/keyrings/llvm-archive-keyring.gpg] https://mirrors.tuna.tsinghua.edu.cn/llvm-apt/resolute/ llvm-toolchain-resolute-24 main" | \
  sudo tee /etc/apt/sources.list.d/llvm-24.list
# 海外网络可将上方 URL 替换为 https://apt.llvm.org/resolute/
sudo apt-get update
sudo apt-get install -y lld-24 clang-24 llvm-24
```

4. **安装 Rust nightly（含 `rust-src` 组件）**：

```bash
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y --default-toolchain nightly
source "$HOME/.cargo/env"
rustup component add rust-src
```

### 3.3 为当前主线 Linux 内核编译并加载 `apfs.ko`

平板 Ubuntu 运行的是主线 7.4 内核（开启了 `CONFIG_DEBUG_INFO_BTF_MODULES`），需要确保已安装 `pahole`（上面已安装），然后从上游 `linux-apfs/linux-apfs-rw` 编译与当前运行内核 ABI 完全一致的 `apfs.ko`：

```bash
# 确认当前内核头文件存在
ls -d /lib/modules/$(uname -r)/build

mkdir -p ~/work/deps && cd ~/work/deps
git clone https://github.com/linux-apfs/linux-apfs-rw.git
cd linux-apfs-rw
make -j"$(nproc)" KERNELRELEASE="$(uname -r)"
sudo mkdir -p /lib/modules/$(uname -r)/extra
sudo cp apfs.ko /lib/modules/$(uname -r)/extra/
sudo depmod -a
sudo modprobe apfs

# 验收：必须看到 apfs 已加载，且存在 /sbin/mkapfs
lsmod | grep ^apfs
which mkapfs
```

### 3.4 免 Apple ID 提取 `MacOSX.sdk`（直连 Apple 公共软件更新 CDN）

无需登录 Apple 开发者账号、无需手动下载 `.dmg`，直接从 Apple 官方公开 CDN 拉取独立 SDK `.pkg`（仅 ~62 MB）并解压到 `/opt/unixnu-linux/sdks/`：

```bash
cd ~/work/Snapdragon8Elite-Hackintosh
sudo mkdir -p /opt/unixnu-linux/sdks
sudo chown -R "$USER:$USER" /opt/unixnu-linux

# 自动从 Apple 公共 CDN 拉取并解压 MacOSX.sdk
python3 tooling/linux/extract-macos-sdk.py \
  --fetch-apple-cdn \
  --out /opt/unixnu-linux/sdks

# 验证 SDK 软链与版本
ls -la /opt/unixnu-linux/sdks/MacOSX.sdk
```

### 3.5 构建 `/opt/unixnu-linux` 交叉工具链并配置持久环境变量

1. 运行仓库一键工具链安装脚本（在平板 8 核 ARM64 上约需 14–18 分钟，内置 `ipsw`、`lzfse`、`mig`、`iig`、Darwin `clang`/`ld` wrappers）：

```bash
cd ~/work/Snapdragon8Elite-Hackintosh
bash tooling/linux/install-host-deps.sh --toolchain
```

2. **（仅 8 GB / 12 GB 机型强烈建议）提前创建编译用 Swapfile 防止 LLVM / XNU 链接 OOM**：

```bash
# 8 GB 机型建议 16G；12 GB 机型建议 8G；16 GB / 24 GB 机型可跳过此步
SWAP_FILE="$HOME/swapfile"
sudo fallocate -l 16G "$SWAP_FILE"
sudo chmod 600 "$SWAP_FILE"
sudo mkswap "$SWAP_FILE"
sudo swapon "$SWAP_FILE"
free -h
```

3. 将环境配置写入 `~/.config/piano/env`（**请按本机实际内存规格与屏幕面板修改对应行**，并在 `~/.bashrc` 中自动加载）：

```bash
mkdir -p ~/.config/piano
cat > ~/.config/piano/env <<'EOF'
export UNIXNU_TOOLCHAIN=/opt/unixnu-linux
export MACOS_SDK=/opt/unixnu-linux/sdks/MacOSX.sdk

# ── 按本机内存规格四选一（24G / 16G / 12G / 8G）──
# 24 GB 机型：PIANO_RAM_GB=24，JOBS=8（默认）
# 16 GB 机型：PIANO_RAM_GB=16，JOBS=8
# 12 GB 机型：PIANO_RAM_GB=12，JOBS=6
#  8 GB 机型：取消下面 PIANO_RAM_WINDOW 注释并设为本机实测值（如 0x100000000），JOBS=4
export PIANO_RAM_GB=24
export PIANO_EXTRA_RAM=1
# export PIANO_RAM_WINDOW=0x100000000   # 仅 8 GB 机型启用（详见第 6.3 节实测方法）
# export JOBS=4                         # 8 GB 机型设为 4；12 GB 设为 6；16G/24G 可不设

export PIANO_TOUCH_INVERT_Y=1           # BOE 屏填 1；非 BOE 屏填 0
export PIANO_TOUCH_CALIBRATION=/etc/piano/thp-calibration.json   # 第 1.4 节提取的本机触控标定（彻底根治 BOE 拖拽抖动）
export PATH="$HOME/.cargo/bin:/opt/unixnu-linux/bin:$PATH"
EOF

grep -q '.config/piano/env' ~/.bashrc || echo 'source "$HOME/.config/piano/env"' >> ~/.bashrc
source ~/.config/piano/env
```

4. 运行宿主机构建环境自检（必须全绿）：

```bash
cd ~/work/Snapdragon8Elite-Hackintosh
bash tooling/linux/install-host-deps.sh --check
bash tools/doctor.sh --mode build
```

**✅ 第 3 章验收断言**：
- `lsmod | grep ^apfs` 有输出且 `which mkapfs` 返回有效路径；
- `lld-24 --version`、`ipsw version`、`lzfse -h`、`ls /opt/unixnu-linux/sdks/MacOSX.sdk/SDKSettings.json` 全部正常；
- `tooling/linux/install-host-deps.sh --check` 与 `tools/doctor.sh --mode build` 均退出码 `0`。

---

## 第 4 章：100% 纯 Linux 构建并写入 macOS 27.3 系统卷 (`root.img`)

### 4.1 准备本机唯一三码与无线/硬件输入

```bash
cd ~/work/Snapdragon8Elite-Hackintosh

# 1. 为本机生成全新的唯一 Apple 硬件三码（MLB / 序列号 / ROM / UUID），保存在本地 config/machine.env（已 gitignore）
python3 tools/gen-identity.py --out config/machine.env

# 2. 复制本机蓝牙 MAC（供第 6 章写入 ADT /chosen:mac-address-bluetooth0，启用蓝牙与隔空投送）
mkdir -p private
cp /etc/piano/bluetooth-address private/bluetooth-address

# 3. 提取平板当前 Linux 运行的 DTB 与摄像头传感器表、暂存本机 GPU/触控/键盘/音频/视频固件
python3 tooling/repro/boot-dtb.py <boot-ram-maintenance.img> out/inputs/piano-boot.dtb
python3 tooling/k27/stage-piano-gpu-firmware.py --source <本机固件目录> --auto-pins
```

### 4.2 一键拉取并解密 macOS 27.3 (`26C5035r`) IPSW、构建 `systemos.img` 与 `root.img`

仓库纯 Linux 编排器 `tooling/linux/build-all-linux.sh` 按阶段驱动所有步骤。先执行 `inputs`、`systemos`、`seed`、`root` 四步（首次下载解密约需 15–25 分钟，取决于网速）：

```bash
cd ~/work/Snapdragon8Elite-Hackintosh
source ~/.config/piano/env

# 1. 拉取并解密 macOS 27.3 (26C5035r) IPSW 与 KernelCache
bash tooling/linux/build-all-linux.sh inputs

# 2. 纯 Linux 制作 SystemOS APFS 镜像（10 GiB）
bash tooling/linux/build-all-linux.sh systemos

# 3. 制作初始基础 Data 种子并组装完整 root.img（约 25.2 GB）及独立 Trustcache
GPT_DEVICE=/dev/sda K273_ROOT_PART=macos \
  bash tooling/linux/build-all-linux.sh seed root
```

### 4.3 将 `root.img` 写入 `macos` 分区并执行全量 SHA-256 读回校验

> **⚠️ AI Agent 检查点 4**：写入 `/dev/disk/by-partlabel/macos` 前，必须先打印 `lsblk -o NAME,PARTLABEL,SIZE /dev/disk/by-partlabel/macos` 并获得用户明确确认。

```bash
ROOT_IMG=out/inputs/k273/root/root.img
TARGET_DEV=/dev/disk/by-partlabel/macos

# 1. 确认目标分区无误且未被挂载
lsblk -o NAME,PARTLABEL,SIZE,MOUNTPOINT "$TARGET_DEV"

# 2. 计算源镜像大小与 SHA-256
ROOT_BYTES=$(stat -c %s "$ROOT_IMG")
SRC_SHA=$(sha256sum "$ROOT_IMG" | awk '{print $1}')
echo "Source root.img: ${ROOT_BYTES} bytes, SHA256=${SRC_SHA}"

# 3. 写入 macos 分区起始位置（4 MiB 块顺序写入）
sudo dd if="$ROOT_IMG" of="$TARGET_DEV" bs=4M conv=fsync status=progress

# 4. 从分区读回精确等长字节做 SHA-256 逐比特校验
DST_SHA=$(sudo head -c "$ROOT_BYTES" "$TARGET_DEV" | sha256sum | awk '{print $1}')
echo "Verify readback: SHA256=${DST_SHA}"
test "$SRC_SHA" = "$DST_SHA" && echo "PASS: root.img bit-exact match!"
```

> **空间回收提示**：确认 `PASS: root.img bit-exact match!` 后，如 `/home` 空间紧张，可安全删除体积最大的 `out/inputs/k273/root/root.img` 和已解密中间 DMG（保留 `kc273-mac17j.bin`、`kc273-vma2.bin` 与 `trustcache`），立刻释放约 `34 GiB` 空间。

**✅ 第 4 章验收断言**：
- `SRC_SHA == DST_SHA` 逐比特一致；
- `out/inputs/k273/26C5035r/` 下存在完整 `kc273-mac17j.bin` 与 `kc273-vma2.bin`；
- `config/machine.env` 与 `private/bluetooth-address` 就绪。

---

## 第 5 章：100% 纯 Linux 编译内核、UEFI FD、原生驱动与 Native Metal V2

全部在平板 Ubuntu 内通过 `build-all-linux.sh` 依次编译四个核心子系统：

```bash
cd ~/work/Snapdragon8Elite-Hackintosh
source ~/.config/piano/env

# 1. 编译原生 XNU 27.3 内核（约 8–12 分钟）
bash tooling/linux/build-all-linux.sh kernel

# 2. 编译 UEFI DarwinBoot FD（匹配 24G/16G/12G 内存窗口，约 2–3 分钟）
bash tooling/linux/build-all-linux.sh fd

# 3. 编译全部 27 个原生内核驱动（含 GPU/DPU/触控+BOE标定/键盘/音频/视频/Wi-Fi/蓝牙/电源/传感器）
bash tooling/linux/build-all-linux.sh kexts

# 4. 编译并 4K AMFI 签名 NativeAdrenoMetalV2.bundle（原生硬件 Metal GPU 加速）
bash tooling/linux/build-all-linux.sh metal
```

**✅ 第 5 章验收断言**：
- XNU 27.3 内核、UEFI FD、全部 27 个原生 `.kext`（含 BOE 触摸校准参数）及 `NativeAdrenoMetalV2.bundle` 均零错误编译完成；
- `NativeAdrenoMetalV2.bundle` 完成 4K Mach-O 签名并输出有效 `CDHash`。

---

## 第 6 章：三码 ADT、持久化大容量 Data 卷、6/6 硬门禁与 RAM 镜像打包

### 6.1 两种 Data 卷模式说明

| 模式 | `PIANO_DATA_PERSIST` | 适用场景 |
|---|---|---|
| **易失首次验证** | `0` | 首次点亮排障，重启后不落盘，100% 零风险 |
| **持久化大容量 Data 卷（推荐日常使用）** | `2` | 完整写入 `macos` 分区尾部 `PersistOverlay` 窗口（如 1 TB 机型划 **680 GiB**），重启保留所有应用、账号与文件 |

### 6.2 规划大容量持久化 Data 卷并锁定只读基础种子

`--auto-data` 按本机 `macos` 分区实际容量动态算出最大安全整数 GiB（默认按 `--root-bytes`——未传时按 26 GiB——预留系统卷，再加 2 GiB 尾部保留区；可用不足 12 GiB 时 fail-closed 报错退出；256 GB / 512 GB / 1 TB 与含 Windows 的任意分区布局通用，也可 `--data-gib <N>` 手动覆盖）：

```bash
cd ~/work/Snapdragon8Elite-Hackintosh
source ~/.config/piano/env

# 1. 只读解析当前平板 GPT，自适应计算最大安全 Data 卷与零重叠 data-store-lba（绝不硬编码容量或 LBA）
python3 tooling/linux/gpt-layout.py --device /dev/sda --partition macos --auto-data --shell-env > out/gpt-plan.env && source out/gpt-plan.env

# 2. 生成指定容量的稀疏 APFS Data 种子（稀疏封装，仅占几十 MiB 引导镜像空间）
sudo bash tooling/userland/make-k273-data-seed-linux.sh out/inputs/k273/26C5035r/141-22233-021.dmg out/inputs/k273/root/scratch-data.img "$PIANO_DATA_SIZE_MIB"

# 3. 锁定不可变基础种子（pin）——日后升级内核/驱动均复用同一基础种子，绝不覆盖用户数据
PIANO_DATA_STORE_RELAYOUT=1 python3 tooling/persist/base-seed.py pin --seed out/inputs/k273/root/scratch-data.img --trust out/inputs/k273/root/kernel.macho.trustcache

# 4. 将持久化参数写入 ~/.config/piano/env，确保后续更新镜像自动继承
cat >> ~/.config/piano/env <<EOF
export PIANO_DATA_PERSIST=2
export PIANO_DATA_STORE_LBA=${PIANO_DATA_STORE_LBA}
export PIANO_MACOS_PART_LAST=${PIANO_MACOS_PART_LAST}
export PIANO_FW_ADDON=1
EOF
source ~/.config/piano/env
```

### 6.3 组装用户态 + 链接 KC + 注入三码/蓝牙/内存窗口 ADT + 打包 120 Hz RAM 镜像

> 关键原生特性参数（由打包流程自动联动）：
> - `--profile configs/profiles/piano-120hz-v2.toml`（120 Hz 高刷原生零拷贝显示）
> - `PIANO_EXTRA_RAM=1` / `--extra-ram`（将低段零散空闲 RAM 回收为 GPU Tier 专用池，所有内存规格均建议开启；24 GB 机型可获约 802 MiB GPU 池）
> - `--bt-address-file private/bluetooth-address`（注入 `/chosen:mac-address-bluetooth0`，启用蓝牙与隔空投送）
> - `PIANO_FW_ADDON=1`（打包完整外设与音频/视频固件附加层）
> - `build-all-linux.sh image` 经 `parity` 步（`tooling/linux/stage-full-parity-linux.sh`）自动内置 `PianoStatus.app`、蓝牙 Path 1 运行时、灵动岛覆盖层与前置+后置摄像头（`PianoCamera.app` + `camera-sysextd` 覆盖层，零 Apple 开发者证书）；平板 macOS 侧 `install.sh` 自动对 `/Library/GPUBundles` 执行 `chown -R root:wheel` + `chflags -R restricted`，开机自动生效（XNU 0078 GPU bundle 沙盒放行前提）

#### 情况 A：24 GB / 16 GB / 12 GB 机型（标准一键打包）

根据本机内存设置 `PIANO_RAM_GB`（`24` / `16` / `12`）直接打包即可：

```bash
cd ~/work/Snapdragon8Elite-Hackintosh
source ~/.config/piano/env

# 1. 注入用户态守护进程 + Native Metal V2 + 链接 KC + 生成对应内存窗口的三码 ADT + 打包 120 Hz RAM 镜像
PIANO_RAM_GB="${PIANO_RAM_GB}" \
PIANO_EXTRA_RAM=1 \
PIANO_DATA_PERSIST=2 \
PIANO_DATA_STORE_LBA="$PIANO_DATA_STORE_LBA" \
PIANO_FW_ADDON=1 \
  bash tooling/linux/build-all-linux.sh image

# 2. 运行 6/6 二进制硬门禁（含 Gate 3 SQE 固件校验与 Gate 6A/6B ADT 完整性校验）
bash tooling/linux/build-all-linux.sh gates
```

> **各档对应 ADT 窗口说明**：
> - `PIANO_RAM_GB=24` → 自动扩大 DTB `/memory` 到 `0x540000000` 并设置 `0x53fe00000`（21 GiB - 2 MiB）；
> - `PIANO_RAM_GB=16` → 使用默认 `0x33fe00000`（13 GiB - 2 MiB）；
> - `PIANO_RAM_GB=12` → 设置 `0x23fe00000`（9 GiB - 2 MiB）或保守 `0x200000000`（8 GiB）。

#### 情况 B：8 GB 机型（显式测量连续区并手动指定 `--ram-window`）

8 GB 机型由于 `0x8c0000000` 以上连续物理内存小于 8 GiB，不能走 12G/16G/24G 的默认窗口，按以下三步精确配置：

```bash
cd ~/work/Snapdragon8Elite-Hackintosh
source ~/.config/piano/env

# 1. 实测本机 0x8c0000000 往上的实际连续 System RAM 区间
sudo grep -i 'System RAM' /proc/iomem
# 示例：若看到 880000000-9ffffffff（总计 6 GiB，其中 0x8c0000000..0xa00000000 = 5 GiB），
#       则最大安全窗口为 0x13fe00000（5 GiB - 2 MiB）；
#       若连续区在 4~5 GiB 之间或想最稳妥首次点亮，直接取 0x100000000（4 GiB）。

# 2. 直接通过 PIANO_RAM_WINDOW（必须为 2 MiB 对齐）+ PIANO_EXTRA_RAM=1 打包 120 Hz RAM 镜像
PIANO_RAM_WINDOW=0x100000000 \
PIANO_EXTRA_RAM=1 \
PIANO_DATA_PERSIST=2 \
PIANO_DATA_STORE_LBA="$PIANO_DATA_STORE_LBA" \
PIANO_FW_ADDON=1 \
PIANO_PROFILE=configs/profiles/piano-120hz-v2.toml \
PIANO_METAL_V2_BUNDLE="$PWD/metal-v2/build-bundle/NativeAdrenoMetalV2.bundle" \
  bash tooling/k273/build-k273-image.sh

# 3. 同样运行 6/6 二进制硬门禁
bash tooling/linux/build-all-linux.sh gates
```

> **提示（8 GB 机型调优）**：如果 `0x100000000`（4 GiB）成功进桌面且你的 `/proc/iomem` 显示 `0x8c0000000` 往上确有整整 5 GiB 连续区，后续只需把 `PIANO_RAM_WINDOW` 改成 `0x13fe00000`（5 GiB - 2 MiB）重跑上面第 2–3 步（约 1 分钟，无需重编内核与驱动）即可多拿 ~1 GiB 可用内存。

**✅ 第 6 章验收断言**：
- `tools/check-kc-gates.py` 报告 **6/6 PASS**；
- `out/ram/` 下生成了 120 Hz 引导镜像 `boot-piano-macos-ram-A-bundled.img` 及对应 `SHA256SUMS`，记录其 SHA-256 哈希值：

```bash
sha256sum out/ram/boot-piano-macos-ram-A-bundled.img
```

---

## 第 7 章：主机拉回镜像、`fastboot boot` 进桌面与三系统切换/回滚

### 7.1 宿主电脑拉回 RAM 引导镜像并核对 SHA-256

在 **宿主电脑** 终端执行（全程唯一需要宿主电脑参与 macOS 的步骤）：

```bash
mkdir -p "$WORK_DIR/out-ram"
scp <LINUX_USER>@<TABLET_IP>:~/work/Snapdragon8Elite-Hackintosh/out/ram/boot-piano-macos-ram-A-bundled.img \
  "$WORK_DIR/out-ram/"

# 校验与平板端 SHA-256 100% 一致
shasum -a 256 "$WORK_DIR/out-ram/boot-piano-macos-ram-A-bundled.img"
```

### 7.2 纯内存启动 macOS 27.3（绝对禁止 `fastboot flash`）

1. 让平板进入 Fastboot 模式（在平板 Ubuntu 执行 `sudo reboot bootloader`，或关机后按 **音量下 + 电源键**）。
2. 在宿主电脑执行纯内存引导：

```bash
fastboot devices
fastboot boot "$WORK_DIR/out-ram/boot-piano-macos-ram-A-bundled.img"
```

3. 等待屏幕依次出现 UniXNU 引导界面 → Apple 进度条 → macOS 27.3 登录界面（首次引导初始化持久化 Data 卷约需 60–90 秒；后续重启约 25–35 秒）。
4. 使用默认公开种子账号登录桌面：
   - 用户名：`piano`
   - 密码：`piano123456`（登录后请立即在系统设置中修改密码）

### 7.3 进桌面后的完整功能验收清单

进入 macOS 27.3 桌面后，打开“终端”逐项核对：

```bash
# 1. 验证系统版本与 680 GiB（或你设定的容量）持久化数据卷已挂载
sw_vers
df -h /System/Volumes/Data

# 2. 验证持久化叠加层状态（期望 persist=2, state=3, errors=0）
sysctl machdep.piano_persist 2>/dev/null || ioreg -l | grep -i piano_data

# 3. 验证 24 GB / 16 GB GPU Tier 内存池已就绪（24 GB 机型应显示 state=ready 且约 802 MiB）
sysctl machdep.piano_gpu_tier

# 4. 验证原生 120 Hz 零拷贝显示帧率与拷贝计数（copies=0）
sysctl machdep.piano_dpu 2>/dev/null || system_profiler SPDisplaysDataType

# 5. 验证本机蓝牙 MAC 已注入且蓝牙就绪
ioreg -p IODeviceTree -n chosen -l | grep mac-address-bluetooth0
sysctl machdep.piano_bt_lerdy
# 6. 验证 GPU bundle restricted 旗标（XNU 0078 沙盒 mmap 放行前提，须显示 restricted）
ls -ldO /Library/GPUBundles/NativeAdrenoMetalV2.bundle
```

| 验收项 | 预期结果 |
|---|---|
| 持久化 Data 卷 | `/System/Volumes/Data` 容量与设定值一致（如 `680 GiB`），新建文件重启后仍保留 |
| 显示与触控 | 120 Hz 流畅渲染、零掉帧、零花图标，触控方向正确（BOE 屏上下不反），外接键盘/触控板正常 |
| GPU 硬件加速 | `machdep.piano_gpu_tier` 为 `state=ready`，Native Metal V2 正常工作 |
| 无线与生态 | Wi-Fi、蓝牙、隔空投送（AirDrop）均正常识别 |
| PianoStatus 菜单栏电量面板 | `PianoStatus.app` 已随全量一致暂存打入 Data 种子，菜单栏电量面板显示与读数正常 |
| 灵动岛 | 灵动岛覆盖层正常显示，空闲自动隐藏 |
| 磁吸键盘触摸板（MT2） | MT2 磁吸键盘触摸板多点触控与手势正常 |
| 原生应用图标 | 原生应用图标显示正常（无白块、无破损） |
| GPU bundle restricted 旗标 | `ls -ldO /Library/GPUBundles/NativeAdrenoMetalV2.bundle` 显示 `restricted` |
| 前置摄像头（Photo Booth / QuickTime） | `PianoCamera.app` 与 `camera-sysextd` 覆盖层已默认打入 Data 种子（零 Apple 开发者证书）；Photo Booth 与 QuickTime 均可选择并使用前置摄像头 |
| 后置摄像头（Photo Booth / QuickTime） | Photo Booth 与 QuickTime 均可切换并使用后置摄像头，重启后选择保持（`piano-camera-default` 自动维持前置默认） |

### 7.4 三系统日常切换与一键恢复原厂 Android

| 目标操作 | 方法 |
|---|---|
| **日常冷启动进入 Ubuntu 26.04** | 直接按电源键开机（A 槽默认即 Ubuntu） |
| **启动 macOS 27.3** | 平板进 Fastboot（Ubuntu 下执行 `sudo reboot bootloader`）→ 宿主电脑执行 `fastboot boot boot-piano-macos-ram-A-bundled.img` |
| **Ubuntu 切回原厂 Android** | 在 Ubuntu 终端执行 `sudo piano-boot-switch to-android --reboot` |
| **日后升级 macOS 内核 / 驱动（重要！）** | ① 回到平板 Ubuntu 拉取新代码，重跑第 5–6 章（**保持 `~/.config/piano/env` 中已锁定的 `PIANO_DATA_PERSIST=2` 与基础种子不变**），同时产出新的 `out/userland/userland-update.tar` 与新 RAM 镜像；② **升级前必做**：先启动当前还能进桌面的旧版 macOS，将新版 `userland-update.tar` 拷入并执行 `tar -xf userland-update.tar && sudo sh apply-update.sh`（同步新版 `NativeAdrenoMetalV2` 以匹配新 KC TrustCache，并自动自愈 `Wi-Fi → en0`）；③ 重启进 Fastboot 执行 `fastboot boot <新镜像>`，无损保留全部个人数据直接进桌面。若忘记第 ② 步导致卡在 Apple 进度条，可通过 USB 串口 root shell 补跑 `sudo sh apply-update.sh` 后重引导恢复 |
| **彻底卸载恢复原厂单系统** | 启动 `boot-ram-maintenance.img`，按第 1 章备份恢复原厂 `boot`/`vendor_boot`/`init_boot`/`dtbo`/`vbmeta` 与原始 6 个 LUN GPT 即可 100% 还原 |

---

## 第 8 章：接入纯 UniXNU ESP 多系统菜单（`tooling/linux/deploy-esp-multiboot.py`，三/四系统自动探测）

> 不必每次 `fastboot boot`：把 27.3 载荷部署到平板 ESP 的 `EFI/UniXNU/`，由打过补丁的 UniXNU UEFI FD
> （`firmware/patches/unixnu/0003-UniXNULib-piano-boot-flag-menu-actions.patch`）原生菜单在
> **macOS / HyperOS / Linux / Windows（自动接入）/ Fastboot** 之间直启切换。

### 8.1 只读分区规划向导（自适应 256 GB / 512 GB / 1 TB）

```bash
# 100% 只读，绝不修改 GPT 分区表或写入任何块设备：
python3 tooling/linux/gpt-layout.py --device /dev/sda --wizard
# 输出推荐的三/四系统容量布局（256 GB 自动推荐三系统并提示四系统空间紧张；512 GB / 1 TB 支持四系统）
```

### 8.2 一键部署（纯 Python、零第三方依赖、自动探测 LBA / Linux / Windows）

```bash
# 前提：第 4–6 章已构建 KC/ADT，且全量一致用户态暂存已完成
#（bash tooling/linux/stage-full-parity-linux.sh -> out/userland/full-parity/）
python3 tooling/linux/deploy-esp-multiboot.py \
  --esp-mount /boot/efi \
  --gpt-device /dev/sda \
  --kc out/k273/kc-k273-native.bin \
  --adt out/adt/piano.adt \
  --trust out/userland/full-parity/kernel.macho.trustcache \
  --seed out/userland/full-parity/scratch-data.img \
  --firmware-dir out/firmware
# 也可显式覆盖：--root-part macos、--data-store-lba "$PIANO_DATA_STORE_LBA"、--linux-root sunuefi_root、
#              --windows-efi '\EFI\Microsoft\Boot\bootmgfw.efi' 或 --no-windows、--keep-prev、--logo-bmp <bmp>、--dry-run
```

### 8.3 部署器保证

- 绝不触碰 `EFI/Microsoft`、`EFI/systemd`、`EFI/ubuntu`、`EFI/debian`、`loader/`（所有写入严格限定在 `EFI/UniXNU/` 下）；
- 大小写不敏感自动探测 ESP 内 `EFI/Microsoft/Boot/bootmgfw.efi` 并生成 `windows` 菜单项（`type = "efi"`），可通过 `--no-windows` 显式关闭；
- 按优先级 `EFI/UniXNU/Linux-yz/` → `Linux-yz/` → `EFI/linux/` → `Linux/` 自动探测 `vmlinuz` + `*.dtb` + 可选 `initrd`/`initrd.img`；
- 经 `--gpt-device`（或离线 `--gpt-file`）只读调用 `gpt-layout.py`，自动填充 `root-part`、`data-store-lba` 与 `linux-root`（优先级 `sunuefi_root` → `linux_rootfs` → `linux_data`），显式参数永远覆盖自动值；
- 写 `unixnu.toml` 前自动备份为 `unixnu.toml.bak-<时间戳>`；每个载荷都采用原子临时文件写入 + SHA-256 回读校验；
- 条目顺序：`macos`（默认）→（可选 `macos-prev` 回滚）→ `android`（HyperOS）→（可选 `linux`）→（可选 `windows`）→ `fastboot`（Reboot to Bootloader）；
- 零硬编码三码或 LBA：未传 `--gpt-*` 且未传 `--data-store-lba` 时保持 `data-persist=0` 易失安全。

### 8.4 菜单动作与引导标志

`android` 条目经 FD 的 PianoBootFlag 菜单动作写 SID 0 SDAM 0x7100 偏移 0x49 引导标志（一次性进 HyperOS，重启后回落
macOS 默认）；组合 boot_a 的选择器在 UEFI 之前消费该标志。音量下键直通 ABL fastboot（FD 内建，无需菜单条目）。

---

## 附录：AI Agent 执行检查点与隐私保护规范

如果由 AI Agent 协助用户执行本教程，必须严格遵守以下五条规则：

1. **四个强制人工确认闸口**：在执行以下四类不可逆或写入类操作前，必须暂停并向用户展示目标设备/分区/哈希信息，等待用户显式确认后再执行：
   - 闸口 1：写入新 GPT 分区表（第 2.1 节）
   - 闸口 2：刷入 `linux_rootfs` 与格式化 `linux_data`（第 2.2 节）
   - 闸口 3：提交 Ubuntu 到 A 槽 `piano-boot-switch to-ubuntu --reboot`（第 2.3 节）
   - 闸口 4：向 `/dev/disk/by-partlabel/macos` 写入 `root.img`（第 4.3 节）
2. **绝不 `fastboot flash` macOS 镜像**：对任何 macOS 引导镜像永远只允许执行 `fastboot boot`。
3. **编译零越界**：所有 XNU / UEFI / Kext / Metal V2 / APFS / KC / ADT 构建步骤只在平板 Ubuntu（或 Linux 构建机）上执行，绝不在 macOS 宿主电脑上编译或挂载 APFS 种子镜像。
4. **门禁不过不放行**：任何新打包的 macOS RAM 引导镜像必须先在 Linux 端通过 `tools/check-kc-gates.py` **6/6 PASS** 且与宿主拉回后的 SHA-256 一致，才可交给 `fastboot boot`。
5. **零隐私泄露**：严禁将 `$WORK_DIR/backup/`、`$WORK_DIR/device-private/`、`config/machine.env`、`private/bluetooth-address`、真实设备序列号、真实 MAC 地址或个人账号密码提交到任何公开仓库、工单或日志中。
