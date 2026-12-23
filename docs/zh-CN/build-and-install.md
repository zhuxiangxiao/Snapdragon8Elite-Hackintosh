# 小米平板 8 Pro（SM8750）纯 Linux 构建与安装指南（含构建时注入三码）

本指南面向希望从源码在 **纯 Linux（零 Xcode、零 Apple KDK）** 环境下完整构建并安装 macOS 27.3（`26C5035r`）的开发者与进阶用户，覆盖：

1. 纯 Linux 构建环境准备（容器 / 原生 Debian・Ubuntu）
2. **构建阶段注入本机三码（Serial / MLB / ROM + NVV3 NVRAM 注入）**
3. 内核、UEFI FD、驱动、Metal V2、Data Seed、KC 与 120 Hz RAM 镜像全流程构建
4. 6 项二进制硬门禁校验与零写入 `fastboot boot` 安装启动
5. 首次开机三码 / iCloud / Wi-Fi `en0` / AirDrop / 原生 Metal V2 验证

> [!WARNING]
> - **测试阶段只允许 `fastboot boot`（内存启动），严禁 `fastboot flash` 任何分区**（特别是 `boot_a`/`boot_b`、`vendor_boot`、`init_boot`）。
> - **严禁写入** Android 分区（`userdata`/`super`/`metadata`）及任何预留的 `windows` 分区。
> - **严禁提交或泄露个人三码与专有文件**：`config/machine.env`（权限 `0600`）、`private/`、`out/`、`local/` 均已在 `.gitignore` 中排除，切勿强制 `git add -f`。
> - 本仓库仅包含开源代码与构建脚本，不分发 Apple IPSW / SDK / KDK 及高通 / 小米固件。

---

## 一、支持范围与用户自备输入

### 1.1 支持范围

| 项目 | 说明 |
| --- | --- |
| 设备 | 小米平板 8 Pro（`piano`，SM8750 / 骁龙 8 至尊版 / Adreno 830） |
| 原厂 ROM | OS3.0.303.0 或 OS4.0.5（需已解锁 Bootloader） |
| 内存档位 | 24 GB（已实机验证，21 GiB 窗口）/ 16 GB（13 GiB 窗口）/ 12 GB（8 GiB 窗口） |
| 显示刷新率 | 仅支持 **120 Hz**（`piano-dpu-modes=120`） |
| 构建宿主机 | **纯 glibc Linux**（`x86_64` 或 `aarch64`），支持 Docker / Podman 容器或原生 Debian / Ubuntu，**无需 macOS 与 Xcode** |

### 1.2 需要自行准备的专有输入（不随仓分发）

| 输入 | 获取渠道 | 用途 |
| --- | --- | --- |
| macOS 27.3（`26C5035r`）UniversalMac IPSW | Apple 官方下载 | 提取基础 KernelCache（`kc273-mac17j.bin`）与系统 DMG 模板（构建 Data Seed） |
| `MacOSX.sdk`（推荐 `MacOSX26.1.sdk` 或 Xcode 16+ SDK） | **无需拥有 Mac**：可在纯 Linux 上直接从 Apple 官方 Command Line Tools `.pkg` 解包提取，或直接下载本仓 GitHub Actions `Build Artifacts` 产物跳过本地编译 | 编译原生 kext 与 `NativeAdrenoMetalV2.bundle`（仅需头文件与 `.tbd` stub） |
| 平板原厂固件（`vendor_a` / `odm_a`） | 从自己平板备份或官方同版本 OTA 提取 | 提取 Adreno 830 GPU 固件（`gen80000_sqe.fw` 等）与 Wi-Fi/BT/传感器固件 |

---

## 二、准备纯 Linux 构建环境（二选一）

### 方式 A（推荐）：直接使用官方 GHCR Linux 构建容器

仓库已由 GitHub Actions 自动构建并发布开箱即用的 Linux 构建镜像（内置 `/opt/unixnu-linux` 交叉工具链、LLVM/LLD、Rust nightly + `rust-src`、Meson/Ninja 等）：

```bash
git clone https://github.com/mccding/Snapdragon8Elite-Hackintosh.git
cd Snapdragon8Elite-Hackintosh

# 拉取官方构建容器镜像（支持 linux/amd64 与 linux/arm64）
docker pull ghcr.io/mccding/snapdragon8elite-hackintosh-builder:latest

# 挂载当前仓库与本地输入目录进入容器
docker run --rm -it \
  -v "$PWD":/work \
  -w /work \
  ghcr.io/mccding/snapdragon8elite-hackintosh-builder:latest bash
```

> 如需本地自行构建容器镜像：`docker build -f container/Containerfile -t piano-builder container`

### 方式 B：原生 Debian / Ubuntu Linux 宿主机

```bash
git clone https://github.com/mccding/Snapdragon8Elite-Hackintosh.git
cd Snapdragon8Elite-Hackintosh

# 1. 拉取上游固定版本源码树（configs/unixnu.lock）
python3 scripts/fetch-pins.py

# 2. 一键安装 /opt/unixnu-linux 交叉工具链（无需 Xcode、无需 KDK）
sudo python3 unixnu-research/UniXNU/scripts/linux/setup-toolchain.py /opt/unixnu-linux

# 3. 宿主机构建环境自检（纯构建模式，不要求接平板 adb/fastboot）
bash tools/doctor.sh --mode build
```

---

## 三、构建前填写三码（核心步骤）

本仓库在构建 ADT（Apple Device Tree）时原生支持直接注入每机独立的 **三码（Serial / MLB / ROM）** 以及配套的 **64 KiB `'NVV3'` NVRAM 银行（带 CRC32 校验）**，这是登录 Apple ID / iCloud、启用 AirDrop 与接力的前提。

### 3.1 三码字段格式与自动注入位置

| 环境变量 / 字段 | 格式要求 | 构建时自动注入位置（`tooling/adt/make-piano-adt.py`） |
| --- | --- | --- |
| `PIANO_SERIAL`（序列号） | **10～12 位**大写字母或数字（如 Apple 2021+ 10 位随机码或经典 12 位码） | ADT 根 `serial-number` |
| `PIANO_MLB`（主板序列号） | **17 位**大写字母或数字（Crockford Base32 / Apple MLB） | ADT 根 `mlb-serial-number` + `NVV3` (`4D1EDE05-...:MLB`) |
| `PIANO_ROM`（网卡 ROM / Wi-Fi MAC） | **6 字节单播非零 MAC**（12 位小写 hex；工具支持带 `:`/`-` 输入并自动标准化） | `/chosen/mac-address-wifi0` + `NVV3` (`4D1EDE05-...:ROM`)，配对 `/chosen/nvram-raw = 0` |
| `PIANO_MAC_PREFIX` | 自动取 `PIANO_ROM` 前 4 字节（`xx:xx:xx:xx`） | 与 `PIANO_ROM` 做一致性校验 |
| `PIANO_PLATFORM_UUID` | 大写 RFC 4122 UUIDv4 | 平台唯一 UUID（写入 `config/machine.env`） |

> [!TIP]
> `tools/gen-identity.py` 会把三码写入 git 忽略的 `config/machine.env`（自动设置权限 `0600`）。后续运行 `make-piano-adt.py` 时会自动读取该文件，**无需手动改任何仓库内 `.toml`**。

### 3.2 四种填写三码的方式（任选其一）

#### 方式 1：命令行直接填入自己的三码（推荐给已有三码的用户）

```bash
python3 tools/gen-identity.py --force \
  --serial "<你的10~12位序列号>" \
  --mlb "<你的17位MLB主板码>" \
  --rom "<你的6字节单播MAC，支持 xx:xx:xx:xx:xx:xx 或 12位hex>"
```

- 可选追加 `--uuid "<你的RFC4122-UUID>"`；不传则自动生成新的 UUIDv4。
- `--rom` 自动去除冒号/横线并转为 12 位小写 hex，同时自动推导 `PIANO_MAC_PREFIX`，并校验非多播/非全 0/非全 FF。

#### 方式 2：交互式逐项输入三码（留空回车即自动随机生成）

```bash
python3 tools/gen-identity.py --interactive --force
```

#### 方式 3：一键随机生成全新合规三码

```bash
python3 tools/gen-identity.py
```

#### 方式 4：单次构建环境变量直传（不写磁盘，优先级高于 `config/machine.env`）

```bash
export PIANO_SERIAL="<你的序列号>"
export PIANO_MLB="<你的17位MLB>"
export PIANO_ROM="<12位小写hex>"
export PIANO_MAC_PREFIX="<前4字节 xx:xx:xx:xx>"
```

### 3.3 可选本机私有参数

- **蓝牙固定 MAC**：将单播蓝牙 MAC 写入未入库的 `private/bluetooth-address`（单行 `xx:xx:xx:xx:xx:xx`），`make-piano-adt.py` 会自动注入 `/arm-io/piano-bt:bt-address`。
- **芯片唯一 ID（`UNIQUE_CHIP_ID`）**：生成 ADT 时通过 `--unique-chip-id <HEX>` 传入（16 进制 64 位整数），用于确定性派生 `/chosen/unique-device-id`（也可在 `config/machine.env` 中通过 `PIANO_UNIQUE_DEVICE_ID` 指定 32 位 hex）。
- **自定义 Root Volume UUID**：如持久化场景需覆盖默认根卷 UUID，可在 `config/machine.env` 设置 `PIANO_ROOT_VOLUME_UUID`。

---

## 四、纯 Linux 完整构建流水线（8 步出包）

假设当前位于仓库根目录，且已设置：

```bash
export UNIXNU_RESEARCH="${UNIXNU_RESEARCH:-$PWD/unixnu-research}"
export MACOS_SDK="${MACOS_SDK:-/opt/unixnu-linux/sdks/MacOSX26.1.sdk}"
export JOBS="${JOBS:-$(nproc)}"
```

### 第 1 步：拉取上游锁版本并暂存本机 GPU 固件

```bash
python3 scripts/fetch-pins.py

# 从用户自备的平板 vendor/odm 固件目录暂存并自动生成与当前 ROM 匹配的固件钉
# （OS3.0.303 / OS4.0.5 均支持，避免旧钉引发 FW bad）
python3 tooling/k27/stage-piano-gpu-firmware.py \
  --source /path/to/your/tablet-gpu-firmware \
  --auto-pins --profile custom --pins-file out/firmware/gpu-pins.json
export PIANO_GPU_FW_PROFILE=custom
export PIANO_GPU_PINS_FILE="$PWD/out/firmware/gpu-pins.json"
```

### 第 2 步：纯 Linux 编译原生 `k27` XNU 内核（零 Xcode / 零 KDK）

```bash
OUT="$PWD/out/k27-linux" \
WORK="$PWD/out/linux-k27-work" \
bash tooling/linux/bootstrap-k27-linux.sh
```

完成后会在 `out/k27-linux/` 生成 `kernel-k27-native.macho` 与驱动编译配方（`k27-tree/out/x12377`）。

> [!TIP]
> 也可以直接从本仓库 GitHub Actions（`Build Artifacts` 的 `kernel-k27-linux-*` 产物）下载纯 Linux 编好的 `kernel-k27-native.macho` 与 `piano-recipes.tar.gz`，省去本步编译时间。

### 第 3 步：编译 UEFI FD（Mu-Silicium + pianoPkg + DarwinBoot + BootShim）

```bash
JOBS="$JOBS" bash tooling/firmware/build-fd.sh
# 产物：out/fd/piano-uefi-A-bundled.fd（内置 21 GiB 窗口上限，向下兼容 13/8 GiB）
```

### 第 4 步：重链接 27.3 内核并编译全部原生 kext 驱动

将从 Apple 27.3 IPSW 提取的基础内核缓存路径导出为 `K273_KC`（或 `K273_INPUTS`），并固定 `WORK`/`OUT` 供第 7 步复用：

```bash
export K273_KC=/path/to/kc273-mac17j.bin
export K27_DIR="$UNIXNU_RESEARCH/k27-tree"
export WORK="$PWD/out/ci"
export OUT="$WORK/out"

# 按 configs/k27-native-kexts.txt 顺序准备 27.3 树并编译原生 kext
bash tooling/ci/build-kexts.sh
```

> 如仅做无固件结构编译验证，可加 `PIANO_CI_NO_FIRMWARE=1`；真机启动必须使用第 1 步暂存的本机固件钉。

### 第 5 步：纯 Linux 编译并 4K 签名 `NativeAdrenoMetalV2.bundle`

```bash
ALLOW_HIGH_JOBS=1 JOBS="$JOBS" AUTO_FETCH_MESA=1 \
  bash metal-v2/build-bundle-f1-a830-debian.sh
```

脚本会自动拉取固定版本的 Mesa（`85fda3b36405bcaea8bffc64aa4f2651dc90770d`）、打上 Gen8/A830 补丁、编译 Rust FFI + AIR→NIR→IR3→PM4 管线，并完成 4 KiB AMFI 签名，输出：

- `metal-v2/build-bundle/f1-stageA-nmv2.tar.gz`
- `metal-v2/build-bundle/NativeAdrenoMetalV2.cdhash`（记下 40 位 hex 作为 `BUNDLE_CDHASH`）
- `metal-v2/build-bundle/f1-stageA-nmv2.manifest.txt`

> [!TIP]
> 也可以直接从本仓库 GitHub Actions（`Build Artifacts`）下载已 4K 签名的 `NativeAdrenoMetalV2.bundle` 与 `CDHash` 跳过本步。注意：`.github/workflows/build-artifacts.yml` 的 `metal-v2-bundle` 任务选用 `macos-15` 仅是为了在公共 CI 上借用 runner 预装的 `MacOSX.sdk`，**并非需要 macOS 才能构建**——本地纯 Linux 执行上方 `build-bundle-f1-a830-debian.sh` 已 100% 跑通。

### 第 6 步：制作 Data Seed 与 Trustcache

> [!NOTE]
> 本步全程在 **纯 Linux** 完成（无需 macOS）：`make-k273-data-seed-linux.sh` 仅依赖内核模块 `apfs-dkms` 与 `losetup` 挂载 APFS 镜像，请在**加载了 `apfs-dkms` 的 Linux 宿主机**（或带 `--privileged` 且宿主机已加载 `apfs-dkms` 的容器内）以 `sudo` 执行。

```bash
# 1. 在 Linux 宿主机用 mkapfs + apfs-dkms 从 27.3 系统 DMG 生成独立 Data Seed
sudo bash tooling/userland/make-k273-data-seed-linux.sh \
  /path/to/26C5035r-os.dmg \
  out/inputs/k273/root/scratch-data.img \
  12288

# 2. 将 NativeAdrenoMetalV2.bundle 与用户态组件写入 seed，并基于基础 trustcache
#    生成包含 BUNDLE_CDHASH 的 out/userland/stage/kernel.macho.trustcache
export BUNDLE_CDHASH="$(cat metal-v2/build-bundle/NativeAdrenoMetalV2.cdhash)"
python3 tooling/userland/stage.py \
  --seed out/inputs/k273/root/scratch-data.img \
  --trust out/inputs/kernel.macho.trustcache \
  --gpu-bundle metal-v2/build-bundle/NativeAdrenoMetalV2.bundle \
  --out out/userland/stage
# 产物：out/userland/stage/scratch-data.img 与 out/userland/stage/kernel.macho.trustcache
```

> [!CAUTION]
> 如果平板已经装过持久化 macOS（`PIANO_DATA_PERSIST=2`），**切勿重建 `scratch-data.img`**，否则 seed 身份变化会导致原有持久化 Data 卷被拒绝挂载。

### 第 7 步：链接 27.3 Kernel Collection（KC）

严格按 `configs/k27-native-kexts.txt` 的依赖顺序渲染 `tooling/k27/kext/<Name>.json` 模板（`NativeUfs` 必须在 `NativeRamBlock` 之前）并链接 KC：

```bash
mkdir -p out/k27/kext out/k273
OUT_JSON="$(python3 -c 'import json, sys; print(json.dumps(sys.argv[1])[1:-1])' "$PWD/out")"
OUT_SED="$(printf '%s' "$OUT_JSON" | sed 's/[\\&#]/\\&/g')"
DESCRIPTORS=()
for k in $(awk 'NF && $1 !~ /^#/ {print $1}' configs/k27-native-kexts.txt); do
  sed "s#@OUT@#$OUT_SED#g" "tooling/k27/kext/$k.json" > "out/k27/kext/$k.json"
  DESCRIPTORS+=("$PWD/out/k27/kext/$k.json")
done

PIANO_K27_TREE="$WORK/k273-tree" \
KC_BASE="$K273_KC" \
KC_BUILDER=k27/kc-build273-piano.py \
bash tooling/kc/build-kc-k27.sh \
  "$OUT/kernel-k273-native.macho" \
  out/k273/kc-k273-native.bin \
  "${DESCRIPTORS[@]}"
```

### 第 8 步：注入三码生成 ADT、打包 120 Hz RAM 镜像并过 6 项硬门禁

1. **生成注入三码的 27.3 ADT**（加上 `--require-identity`，若三码缺失会直接报错拦截，杜绝空码出包）：

```bash
# 按设备内存选择窗口：24 GB -> 0x540000000；16 GB -> 0x340000000；12 GB -> 0x200000000
export UNIQUE_CHIP_ID="0x0000000000000001"  # 替换为本机 ECID / 唯一 64-bit hex
export RAM_WINDOW="0x540000000"             # 24 GB=0x540000000 / 16 GB=0x340000000 / 12 GB=0x200000000

python3 tooling/adt/make-piano-adt.py out/adt/piano.adt \
  --dtb-out out/adt/piano.dtb \
  --unique-chip-id "$UNIQUE_CHIP_ID" \
  --ram-window "$RAM_WINDOW" \
  --identity configs/k273-adt.toml \
  --machine-env config/machine.env \
  --require-identity \
  --data --trust
```

2. **打包 120 Hz RAM 启动镜像**（首次测试一律 `PIANO_DATA_PERSIST=0` 零写入；**必须设置 `PIANO_FW_ADDON=1`** 以打入音频 `fs19xx.fsm` 与视频 VPU 固件，缺省会导致进桌面无声音/无硬解）：

```bash
PIANO_FW_ADDON=1 \
PIANO_DATA_PERSIST=0 \
python3 tooling/bootimg/build-ram-images.py \
  --fd out/fd/piano-uefi-A-bundled.fd \
  --dtb out/adt/piano.dtb \
  --fd-name A-bundled \
  --kc out/k273/kc-k273-native.bin \
  --trust out/userland/stage/kernel.macho.trustcache \
  --seed out/userland/stage/scratch-data.img \
  --adt out/adt/piano.adt \
  --utc "$(date +%s)" \
  --profile configs/profiles/piano-120hz-v2.toml \
  --out out/ram
```

3. **上机前强制执行 6 项二进制硬门禁（必须 6/6 PASS）**：

```bash
RAM_IMAGE="out/ram/boot-piano-macos-ram-A-bundled.img"

python3 tools/check-kc-gates.py \
  --ram-img "$RAM_IMAGE" \
  --firmware-dir out/firmware \
  --expect-bundle-cdhash "$BUNDLE_CDHASH" \
  --kc-log out/k273/kc-k273-native.bin.log \
  --check-git-clean "$PWD"
```

Gate 6A 会硬校验三码注入生成的 64 KiB CRC32 `'NVV3'` `/chosen/nvram-proxy-data`、`/chosen/nvram-raw = 0` 及 27.3 全部必需启动属性；若有上一版实机验证过的镜像，可追加 `--baseline-img <last-booted.img>` 启用 Gate 6B 零漂移比对。

---

## 五、安装与启动

### 5.1 路径 A（强烈推荐）：零写入临时 RAM 启动

不修改平板任何 UFS 分区，断电重启即回到原厂 Android：

```bash
# 1. 如已打包成 24g/16g/12g 单包目录，可用统一入口自动检测内存并校验 SHA-256
python3 tools/install-volatile.py

# 2. 平板关机后按 音量下 + 电源键 进入 fastboot，用 RAM 启动（严禁使用 flash！）
fastboot boot out/ram/boot-piano-macos-ram-A-bundled.img
```

内存档位对应关系（不可超配窗口，否则启动阶段内存越界）：

| 平板物理内存 | XNU 内存窗口（`--ram-window`） | 临时 Data 盘（`data-volatile-mib`） | 实机验证状态 |
| --- | --- | --- | --- |
| 24 GB | 21 GiB（`0x540000000`） | 3 GiB | ✅ 已验证（OS4.0.5） |
| 16 GB | 13 GiB（`0x340000000`） | 3 GiB | ⏳ 待实机验证 |
| 12 GB | 8 GiB（`0x200000000`） | 2 GiB | ⏳ 待实机验证 |

### 5.2 路径 B（进阶）：UFS 持久化安装与三系统切换

仅在路径 A 已稳定进入桌面、且你明确了解 UFS GPT 分区风险后再考虑持久化：

1. **禁止照抄他人 `data-store-lba`**：`data-store-lba` 必须按本机 GPT 中 `macos` 分区的**真实结束 LBA**动态计算（`store_first(macos_end_lba, store_blocks)` 并经 `check_store_size` 校验）。
2. **禁止触碰预留分区**：任何分区/安装操作都必须显式避开 Android 分区（`userdata`/`super`/`metadata`/`boot_*`/固件分区）以及预留的 `windows` 分区。
3. **已有持久化系统升级**：保留原有 `scratch-data.img`（`PIANO_DATA_PERSIST=2`）；首次进入新系统后可执行 `/usr/local/bin/piano-sync-runtime --apply --fix-wifi-en0` 保持内置 Wi-Fi 绑定 `en0`。

更多安装细节见 [`docs/zh-CN/install.md`](install.md)。

---

## 六、首次开机验收清单（含三码与生态核对）

进入 macOS 桌面后打开 Terminal，运行以下命令确认三码、NVRAM、Wi-Fi `en0` 与原生 Metal V2 均已生效（注意：平板端不要直接运行未装 CLT 的 `/usr/bin/python3` / `clang` stub，使用系统自带 `ioreg`、`nvram`、`sysctl`、`ifconfig`）：

```bash
# 1. 核对三码注入（Serial / MLB / PlatformUUID）
ioreg -rd1 -c IOPlatformExpertDevice | grep -E 'IOPlatformSerialNumber|mlb-serial-number|IOPlatformUUID|model'

# 2. 核对 64 KiB NVV3 NVRAM 银行里的 MLB 与 ROM
nvram 4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:MLB 4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:ROM

# 3. 核对虚拟化标志关闭与 SoftAKS / FairPlay 状态
sysctl kern.hv_vmm_present machdep.piano_aks_auth machdep.piano_fairplay_diag

# 4. 核对 Wi-Fi 落在 en0 且 AWDL 正常（AirDrop / 接力依赖）
ifconfig en0 | head -n 6
ifconfig awdl0 | head -n 4

# 5. 核对蓝牙（piano-bt=5）与原生 Metal V2
ioreg -l | grep -E 'NativeAdrenoMetalV2|PianoBluetooth' | head -n 10
```

预期全部通过后再到「系统设置」登录 Apple ID / iCloud、测试蓝牙配对与 AirDrop 双向传输。

---

## 七、常见问题速查

| 现象 | 常见原因 | 处理方式 |
| --- | --- | --- |
| 构建 ADT 报错 `PIANO_ROM: must be 12 lowercase hex characters` | 手动编辑 `config/machine.env` 时带了冒号或大写 | 改用 `python3 tools/gen-identity.py --force --serial ... --mlb ... --rom ...` 自动标准化并校验 |
| `check-kc-gates.py` Gate 3 失败 | GPU 固件钉缺失或与当前 ROM 不匹配 | 用 `--auto-pins` 重新运行 `stage-piano-gpu-firmware.py`，避免混用 OS3/OS4 固件钉 |
| `check-kc-gates.py` Gate 6A 失败 | 未注入三码导致缺少 `NVV3` NVRAM 或 27.3 必需属性 | 用 `make-piano-adt.py --identity configs/k273-adt.toml --machine-env config/machine.env --require-identity` 重新生成 ADT |
| `fastboot boot` 卡在 fastboot 不进 UEFI | 镜像体积超过 250 MB 限制或误用不支持的内存窗口 | 检查镜像大小 `< 250000000` 字节，并先用 `12g`（8 GiB 窗口）安全档位验证 |
| 更多启动 / 驱动排查 | — | 见 [`docs/zh-CN/troubleshooting.md`](troubleshooting.md) 与 [`docs/BUILD-GUIDE.md`](../BUILD-GUIDE.md) |
