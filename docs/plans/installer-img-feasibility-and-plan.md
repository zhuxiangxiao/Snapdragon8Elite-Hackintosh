<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 小米平板 8 Pro（`piano`）独立启动安装器 `installer.img` 可行性评估与实现规划

> **参考对象**：[`yzddmr6/onepluspad-2pro-macos`](https://github.com/yzddmr6/onepluspad-2pro-macos)（`erhai` / OnePlus Pad 2 Pro `installer.img`）
> **目标平台**：`piano-macos`（小米平板 8 Pro / `SM8750`，基线 `v0.7.4` `827cd28`，macOS 27.3 `26C5035r`，主线 Linux `7.4` 内核来自 [`yzddmr6/xiaomipad-8pro-mainline`](https://github.com/yzddmr6/xiaomipad-8pro-mainline)）
> **文档状态**：已合入 `v0.7.4` 独立子代理架构评审修订（B1–B4 与主要风险均已闭环），待审阅后进入 M0 编码实施

---

## 1. 项目目标与已锁定设计决策

通过逐项架构访谈，本项目实现 `installer.img` 的核心需求、安全边界与技术路线已全部锁定如下：

| 维度 | 已锁定设计决策 | 关键约束与目标 |
|---|---|---|
| **1. 目标形态与推进策略** | 一步到位以完整 **LVGL 触控安装器** 为目标规划（同步包含 USB ACM `/dev/ttyGS0` 宿主通道与物理按键/键鼠兜底） | 不单独交付纯命令行/ACM 中间版本；支持平板端纯触控全流程安装、重装、升级与还原 |
| **2. 启动链与 `boot_a` 边界** | 完整支持免电脑冷启多系统 | 安装器自身始终通过 `fastboot boot installer.img` 启动；写盘前自动备份原厂 GPT 与 `boot_a`/`init_boot_a`/`vendor_boot_a` 到 ESP；经屏幕二次确认后用本机自签 AVB 写入组合 `boot_a`（[selector.c](../../firmware/selector/selector.c) + 原厂 Android + UniXNU UEFI FD）并标记 A 槽 `successful`；内置一键 `restore-android` 还原 |
| **3. 分区布局与多系统保护** | 双模式兼容 + `windows` 硬保护 | 原厂未改分区表时提供一加同款预设重切 `userdata`（`macOS + HyperOS` / `macOS + HyperOS + Linux` / `纯 macOS`，可调容量）；检测到已有 `macos`/ESP 或 `windows` 分区时自动进入「安全复用模式」，严禁修改或覆盖 `windows`、Android 固件及 Linux 分区 |
| **4. 固件/标定解耦与合规** | 运行时彻底解耦 + Zero-Leak 开源合规 | 将 `PianoTouch`（Novatek 固件迁至 `EFI/UniXNU/firmware/`，`kUnitCalibration` 迁至 ADT `/chosen/piano-touch-calibration`）、`PianoKeyboard`（MCU 固件）、`PianoA830`（GPU SQE/GMU/AQE/ZAP 固件）迁移为运行时载荷；GitHub Release 仅发纯开源预构建包（含预编译的用户态 C/ObjC 组件）；平板 `installer.img` 只读提取本机原厂 `super`（`odm_a`/`vendor_a`）/`dsp_a`/`modem`/`persist` 中的固件、DSP 运行时库、标定、MAC 与传感器注册表，直连 Apple CDN 拉取 IPSW 在平板端纯 Python + `ipsw`/`lzfse` 组装 |
| **5. 底层 Linux 与触控/Wi-Fi** | 复用锁定版本 `xiaomipad-8pro-mainline` 内核 + DTB + `piano-thp` | `init` 启动阶段只读解析本机 `super`（`odm_a`/`vendor_a`）动态提取 Novatek 触控与 `ath12k` Wi-Fi 固件（实现 `installer.img` 本身零专有固件分发），按面板自动适配 BOE `invert_y: true` 后拉起 `piano-thp` → LVGL 触控 UI；同时保留物理音量/电源键、磁吸键盘/USB 鼠标与 USB ACM 兜底 |
| **6. 磁盘格式、内存与自启** | 借本次安装器同步迁移到原生 **APFS Volume Group**（[ADR-001](../archive/adr/ADR-001-apfs-volume-group.md)） | 放弃 `SHNGROOT + PersistOverlay`（`data-persist=2`），改用原生单卷 `PianoSystem (S)` + `Data (D)` Volume Group；安装器自动读取 `/proc/iomem` 适配 8/12/16/24 GB 内存窗口；同步实现 ESP 菜单自启安装器（`piano-self-image`） |
| **7. 构建规范与门禁** | 100% 纯 glibc Linux 构建与可复现门禁 | 所有编译、打包与签名仅在 Linux 构建主机（Debian / 容器 CI）运行；严格遵守仓库 Git 卫生、零泄漏扫描及 `inventory.json` 登记规范 |

---

## 2. 可行性评估：`onepluspad-2pro-macos` vs. `piano-macos` 对比矩阵

### 2.1 架构与组件对比

| 评估维度 | 一加参考实现（`onepluspad-2pro-macos`） | 小米当前基线（`piano-macos` `v0.7.4` / `827cd28`） | 迁移可行性与工作量评估 |
|---|---|---|---|
| **SoC 与内存档位** | SM8750（12 / 16 GB） | SM8750（8 / 12 / 16 / 24 GB，已具备 HOB-FDT 动态内存采纳；`v0.7.4` `BOOT-004` 进一步回收 `+530 MiB` region0，24 GB 机型可用内存达 **22.97 GiB** 且黑名单保护 `pil-tail` 70 MiB DMA 区） | **高可行**：安装器直接读取 `/proc/iomem` 对齐 `0x8c0000000` 以上连续块，动态生成 ADT `--ram-window`（支持 8/12/16/24 GB 四档）并继承 region0 回收参数 |
| **安装器 Linux 内核** | 复用 `onepluspad-2pro-mainline` 预编译内核/DTB + 自编 `apfs.ko`/`socinfo.ko` | 可复用 `xiaomipad-8pro-mainline`（如 `v1.6.7`）Linux 7.4 内核/DTB + 同源编译 `apfs.ko`/`socinfo.ko` | **高可行**：主线驱动（UFS/USB Type-C/UCSI/Wi-Fi/Panel/PMIC SDAM）均已验证 |
| **触摸屏驱动栈** | 主线内核直接上报 `/dev/input/event*` | Novatek NT36532E 宿主处理型（THP），依赖用户态 `piano-thp` + Novatek 固件 + `thp-calibration.json`（BOE 屏须 `"invert_y": true`）；`v0.7.3`（`TOUCH-002`）已落地 IRQ-first `serve()` + 连通域 4 邻域质心 + 线性斜坡 EMA（将重压拖拽抖动从 `46.99 px` 降至 `~1.43 px`） | **中等复杂度（关键差异）**：需在 `initramfs` 集成 `piano-thp` 及早期只读 `super`/`odm_a` 提取逻辑，且 M0 运行时解耦必须零回归保留 `TOUCH-002` 算法 |
| **macOS 驱动固件加载** | 全部预构建进开源 Release，运行时载入专有固件 | `PianoAudio`/`PianoVideo`/`PianoPower` 与 `v0.7.4` 新增的 `PianoCdsp`（[PianoCdspFirmware.c](../../drivers/PianoCdsp/PianoCdspFirmware.c) 直读 `modem_a` / `/usr/local/lib/dsp`）均已运行时载入；**仅剩 `PianoTouch`/`PianoKeyboard`/`PianoA830` 为编译期嵌入** | **高可行**：仅需改造上述 3 个驱动与 Gate 3 门禁，同时安装器需集成 `extract_dsp_ext4.py` 从 `dsp_a` 提取 NPU/ANE 运行时库 |
| **组合 `boot_a` 与选择器** | `boot/stage0/` + `tools/boot-hook.py`（v2 容器） | 已具备 [selector.c](../../firmware/selector/selector.c)、[pack-selector.py](../../tooling/switch/pack-selector.py)（v4 96 MiB + AVB footer + `sdam@7100` 偏移 `0x49`）与 [sign-on-remote.sh](../../tooling/bootimg/sign-on-remote.sh) | **高可行**：核心选择器与 v4 重打包逻辑已存在于仓库，需把 AVB 签名封装为平板端 `avbtool.py` 自签流水线 |
| **ESP 多系统菜单** | `EFI/UniXNU/` + `EFI/erhai-installer/` | 已具备 [deploy-esp-multiboot.py](../../tooling/linux/deploy-esp-multiboot.py) 与 `0003-UniXNULib-piano-boot-flag-menu-actions.patch`；`v0.7.3`（`BOOT-003`）合入 [0003-pianoPkg-bds-unixnu-skip-esp-loader.patch](../../firmware/patches/0003-pianoPkg-bds-unixnu-skip-esp-loader.patch) 与 [0001-armdt-exclude-options.patch](../../k27/patches/platform/0001-armdt-exclude-options.patch)；`v0.7.4`（`BOOT-004`）进一步把 `deploy-esp-multiboot.py` 升级为支持 `Windows`/`Linux`/`Android`/`macOS` 3/4 系统自动探测与 `sunuefi_esp` 兼容 | **高可行**：扩展 `deploy-esp-multiboot.py` 增加自启安装器条目（`piano-installer`）即可，3/4 系统 ESP 探测逻辑已现成 |
| **macOS 磁盘格式** | 原生 APFS 容器（`apfs-add-volumes.py` + `grow-data-store.py`） | 当前生产仍为 `SHNGROOT` + `PersistOverlay`；`v0.7.3` 新增 [migrate-pianosystem-vg.sh](../../tooling/persist/migrate-pianosystem-vg.sh) 与 `PIANO_SINGLE_VOLUME_UUID`；`v0.7.4`（`STORAGE-002`）修复了 `NativeUfs.cpp` `hostSlotGive()` 并发竞态与 `bindfs` `vfs_busy` 守卫 | **核心攻关项**：需基于 `v0.7.4` 竞态修复后的 `NativeUfs` 改造直挂 `NXSB` 容器，并完善 XNU 单卷启动与纯 Linux 离线建卷 |
| **分区安全保护** | 严格校验 `userdata` 前 14 个受保护分区，仅支持预设重切 | [gpt-layout.py](../../tooling/linux/gpt-layout.py) 已内置 `WINDOWS_TYPE_GUIDS`、`FORBIDDEN_EXACT`、`FORBIDDEN_PREFIXES` 保护逻辑；`v0.7.4` 新增 `detect_multiboot_partitions()` 与只读 `--wizard`（按 256G/512G/1TB 自动输出 3/4 系统规划） | **高可行**：复用 `gpt-layout.py` 的保护表与 `--wizard` 扩展双模式规划器 |

### 2.2 已证实事实 vs. 待实机验证项

- **已证实事实（可直接基于代码复用/改造）**：
  1. 一加仓库的 `boot/installer/init`、`boot/installer/device`、`boot/installer/server`、`boot/installer/ui/`、`tools/installer/`、`tools/installer-build`、`tools/installer-pack` 构成完整的端到端闭环，且均以 BSD-2-Clause-Patent / GPL-2.0-only 开源。
  2. 本仓库审计确认只有 3 个驱动存在编译期固件/标定耦合：[PianoTouch.cpp](../../drivers/PianoTouch/PianoTouch.cpp)（`kUnitCalibration`、`kUnitCalibrationPresent`、`kUnitInvertYOverride` 及 `.incbin` Novatek 固件）、[PianoKeyboard.cpp](../../drivers/PianoKeyboard/PianoKeyboard.cpp)（`.incbin` MCU 固件）和 [PianoA830Board.cpp](../../drivers/PianoA830/board/PianoA830Board.cpp)（`PianoGpuFirmwarePins.h` 与 `native_adreno_*_firmware_image`）。
  3. 本仓库已有全套纯 Linux IPSW 拉取解密（[fetch-ipsw.py](../../tooling/repro/fetch-ipsw.py)）、SystemOS/Data 构建脚本（[make-systemos-linux.sh](../../tooling/k273/make-systemos-linux.sh)）、三码生成（[gen-identity.py](../../tools/gen-identity.py)）、ADT 生成（[make-piano-adt.py](../../tooling/adt/make-piano-adt.py)）、选择器打包（[pack-selector.py](../../tooling/switch/pack-selector.py)）以及 ESP 部署脚本（[deploy-esp-multiboot.py](../../tooling/linux/deploy-esp-multiboot.py)）。
  4. `v0.7.3` 与 `v0.7.4` 已落地多项直接支撑本规划的底座能力：[0002-k27-single-volume-pianosystem.patch](../../k27/patches/k273/0002-k27-single-volume-pianosystem.patch) 配合 [migrate-pianosystem-vg.sh](../../tooling/persist/migrate-pianosystem-vg.sh) 与 [build-k273-image.sh](../../tooling/k273/build-k273-image.sh) 的 `PIANO_SINGLE_VOLUME_UUID` 打通了单卷 `PianoSystem (S)` 启动；`BOOT-003` + `BOOT-004` 解决了已有 ESP 启动、`+530 MiB` region0 回收、3/4 系统 ESP 自动探测（[deploy-esp-multiboot.py](../../tooling/linux/deploy-esp-multiboot.py)）和只读多系统分区向导（[gpt-layout.py](../../tooling/linux/gpt-layout.py) `--wizard`）；`STORAGE-002` 修复了 `NativeUfs` 并发竞态；`NPU-001`（[PianoCdspFirmware.c](../../drivers/PianoCdsp/PianoCdspFirmware.c) + [extract_dsp_ext4.py](../../tooling/cdsp-npu/extract_dsp_ext4.py)）实现了开箱 Hexagon V79 NPU/ANE；`DISPLAY-006` 与 `CAM-003` 实现了原生自动亮度和零点击离线烘焙相机 `sysext-seed`。

- **待实机验证项与假设（需在里程碑门禁中实测确认）**：
  1. **HyperOS `super` 动态提取兼容性**：需在 OS3.0.303 与 OS4.0.5 上实测只读解析 `super` LP 元数据并挂载 `odm_a`/`vendor_a`（EROFS 或 ext4）提取 Novatek 触控固件、校准配置、Wi-Fi 固件与 GPU `.mbn` 的稳定性和耗时。
  2. **原生 APFS Volume Group 脱去 `SHNGROOT` 后的 XNU 引导校验**：[ADR-001](../archive/adr/ADR-001-apfs-volume-group.md) 原方案仍假设存在 `NativeRamBlock` Data 盘与内核引导路径；彻底退役 `SHNGROOT + PersistOverlay` 后，需实机验证：① `AppleAPFSContainer` 是直接挂载无内层 GPT 的裸 APFS `IOMedia`（块 0 偏移 `0x20` 为 `NXSB`），还是要求外包一层单分区内层 GPT（LBA 1 为 `EFI PART`）；② 不挂 `DataDisk`（`packed_data_ramdisk = false`）时，XNU `native_verified_block_root_authorized`、`apfs.kext` Volume Group（`rosp = 2`）以及 `.pkg` / 系统设置存储统计的完整通过。
  3. **小米 ABL 对组合 `boot_a` 本机自签 AVB 的校验行为**：需在解锁 Bootloader 的实机上验证 `pack-selector.py` + 平板自生成 RSA-4096 密钥（`avbtool.py add_hash_footer` 保留原厂 `com.android.build.boot.security_patch` 与 `rollback_index`）在 96 MiB（`100663296` 字节）分区上限内冷启动 HyperOS 与 UniXNU 菜单均不被 ABL 拦截，且 GPT A 槽 `successful` 标志写入不会触发计数回退。
  4. **8 GB 内存机型在平板端组装 25+ GiB APFS 镜像的峰值内存控制**：平板在 `initramfs` 中没有磁盘 Swap，组装与 `apfsck` 校验必须使用流式拷贝与基于分区的直接 I/O（或按需在目标分区上建卷而非全量放进 `tmpfs`），避免 8 GB 机型 OOM。

---

## 3. 端到端系统架构与运行流程

### 3.1 构建与分发分离架构（Zero-Leak 开源边界）

```mermaid
flowchart TD
    A["Linux 构建主机 / CI (Debian/Ubuntu)"] --> B["tools/installer-build"]
    A --> C["tools/installer-pack"]
    B --> D["xiaomipad-8pro-mainline 内核 + DTB + piano-thp + apfs.ko"]
    B --> E["Ubuntu noble arm64 deb 锁 + LVGL 触控前端 + Python 组装工具"]
    D --> F["installer.img (Android v2 RAM 镜像, 零专有固件)"]
    E --> F
    C --> G["XNU 内核 + 27 个去耦合原生 Kext + UEFI FD + Metal V2 + selector.bin"]
    G --> H["piano-macos-release.tar.zst (纯开源预构建包 + manifest.json)"]
```

### 3.2 平板端启动与安装事务流水线

```mermaid
flowchart TD
    S0["fastboot boot installer.img (或 UniXNU 菜单自启)"] --> S1["init: blockdev --setro /dev/sda, 挂载 proc/sys/dev/pstore"]
    S1 --> S2["只读解析 super(odm_a/vendor_a) 与 persist: 提取触控/Wi-Fi/GPU/音频固件与 BOE invert_y"]
    S2 --> S3["拉起 piano-thp (uinput) + wpa_supplicant + USB ConfigFS ACM (/dev/ttyGS0)"]
    S3 --> S4["piano-setup (Python) 启动 LVGL UI (erhai-installer-ui 改造版 piano-installer-ui)"]
    S4 --> S5{"预检: 电量>=30%或充电 / 槽位=A / 解锁=yes / /proc/iomem 内存"}
    S5 -->|全新原厂 GPT| S6A["预设/自定义切分 userdata (保留 HyperOS/Linux/纯 macOS)"]
    S5 -->|含 macos/ESP 或 windows| S6B["安全复用模式 (严禁触碰 windows/Android/Linux 分区)"]
    S6A --> S7["自动备份原厂 GPT + boot_a/init_boot_a/vendor_boot_a 到 ESP"]
    S6B --> S7
    S7 --> S8["Wi-Fi (含代理) 下载: GitHub 开源预构建包 + Apple CDN IPSW/KEA"]
    S8 --> S9["平板端两阶段组装: SystemOS + APFS Volume Group (S+D) 扩容 + apfsck + 3码/触控校准 ADT + KC + 6/6 门禁"]
    S9 --> S10["部署 EFI/UniXNU + EFI/piano-installer 自启包 + 本机自签 AVB 写入组合 boot_a + A槽 successful"]
    S10 --> S11["10 秒倒计时重启 -> UniXNU 多系统冷启动菜单"]
```

---

## 4. 五大核心子系统详细技术设计

### 4.1 驱动运行时解耦（`PianoTouch` / `PianoKeyboard` / `PianoA830`）

为使同一份开源预构建 `Kext` 集合兼容所有个体平板（BOE/CSOT 屏幕、个体触控标定、OS3/OS4 高通固件），需将剩余 3 个编译期耦合驱动统一迁移到本仓既有的运行时加载架构（参考 [PianoFirmware.h](../../drivers/include/PianoFirmware.h)、[PianoFirmware.cpp](../../drivers/common/PianoFirmware.cpp)、[PianoFirmwareCore.h](../../drivers/common/PianoFirmwareCore.h) 与 [firmware.py](../../tooling/persist/firmware.py)）：

1. **统一 `PianoFirmware` 路径空间与多版本 Pin / ESP 查找（B1 闭环）**
   - **路径统一到 `EFI/UniXNU/firmware/`**：[PianoFirmware.h](../../drivers/include/PianoFirmware.h) 定义 `#define PIANO_FW_DIR "EFI/UniXNU/firmware"`，[firmware.py](../../tooling/persist/firmware.py) 定义 `ESP_DIR = 'EFI/UniXNU/firmware'`（`EFI/UniXNU/Payloads/` 仅用于 `kernel.macho` 等主载荷）。M0 同步修正 [deploy-esp-multiboot.py](../../tooling/linux/deploy-esp-multiboot.py) 当前把 `PianoAudio`/`PianoVideo` 错写到 `Payloads/` 的路径，统一落盘到 `EFI/UniXNU/firmware/`。
   - **升级单 Pin 模型为多版本白名单**：当前 `PianoFirmwarePin` 与 [firmware.py](../../tooling/persist/firmware.py) 的 `pins_in()`/`staged()` 仅允许每个固件对应编译进 KC 的唯一 `(size, sha256)`。M0 扩展为**多版本已验证摘要白名单数组**（覆盖 OS3.0.303 / OS4.0.0 / OS4.0.5 等已验证固件摘要，或配合平板端生成的签名 manifest），继续拒绝任何未登记或 0 字节固件。
   - **补齐 `NativeUfs` Kext 库依赖**：`PianoFirmware.cpp` 直接导入 `native_ufs_part_find` / `native_ufs_part_read`。必须在 [PianoA830.json](../../tooling/k27/kext/PianoA830.json)、[PianoKeyboard.json](../../tooling/k27/kext/PianoKeyboard.json) 与 [PianoTouch.json](../../tooling/k27/kext/PianoTouch.json) 的 `"libraries"` 中显式声明 `"com.unixnu.driver.NativeUfs": "1.0.0"`。
   - **泛化 ESP 分区标签查找**：[PianoFirmware.cpp](../../drivers/common/PianoFirmware.cpp)（`kEsp = "esp"`）、[AudioPreset.h](../../drivers/PianoAudio/AudioPreset.h)（`AUDIO_PRESET_PARTITION "esp"`）与 [SensorsLoad.h](../../drivers/PianoSensors/SensorsLoad.h)（仅查 `"esp"`/`"sunuefi_esp"`）必须扩展为依次探测 `"macos_esp"`、`"esp"`、`"sunuefi_esp"`（并支持按 GPT EFI System Type GUID `C12A7328-F81F-11D2-BA4B-00A0C93EC93B` 回退匹配），否则 Mode A 下所有运行时固件与音频/传感器包将报 `PIANO_FW_NO_ESP`。
2. **`PianoTouch`（最高优先级，防拖拽/方向回归）**
   - **现状**：[build-native-piano-touch.sh](../../tooling/k27/build-native-piano-touch.sh) 与 [gen-touch-calibration.py](../../tooling/k27/gen-touch-calibration.py) 在编译期生成 `PianoTouchFirmware.o`（`.incbin` Novatek `boe`/`csot` 固件）和 `PianoTouchCalibration.h`（硬编码 `kUnitCalibration`、`kUnitCalibrationPresent`、`kUnitInvertYOverride`）。
   - **改造方案**：
     - 固件分离：接入 `PianoFirmware` 从 `EFI/UniXNU/firmware/PianoTouch/novatek_nt36532_piano_fw_{boe,csot}.bin` 加载，启动时由 `PianoTouch::probe/start` 按 `gpio100` 面板 ID 匹配多版本白名单加载。
     - **个体标定改走 ADT 注入（不走 `PianoFirmwarePin`）**：因每台平板 `thp-calibration.json` 唯一，无法预埋进开源 KC 的 SHA-256 Pin。改为由 [make-piano-adt.py](../../tooling/adt/make-piano-adt.py) 将 40×60 `row_map`/`column_map`、`invert_y`、`project_vendor_id` 与 CRC32 序列化注入 **ADT `/chosen/piano-touch-calibration`**，[PianoTouch.cpp](../../drivers/PianoTouch/PianoTouch.cpp) 运行时优先读取该 ADT 属性并保留线性兜底。
     - **保留 `TOUCH-002` 与解耦 `PianoTouch.o` 锁**：修改 `PianoTouch.cpp` 需经 Lead 批准解除 `AGENTS.md §2` 对 `PianoTouch.o` 的重编锁定，并在真机 BOE 面板上重新验收；重构过程**严格零回归保留 `v0.7.3` `TOUCH-002`**（`TouchMatrix.h` `calibratedBlobCentroid()` + IRQ-first `serve()` + 线性斜坡 EMA）及全部主机单元测试。
3. **`PianoKeyboard`（磁吸键盘 MCU 固件解耦）**
   - **现状**：[build-native-piano-keyboard.sh](../../tooling/k27/build-native-piano-keyboard.sh) 通过 `.incbin` 嵌入 `_piano_keyboard_firmware`；[PianoKeyboard.cpp](../../drivers/PianoKeyboard/PianoKeyboard.cpp) 读取 `piano_keyboard_firmware[]` 与 `piano_keyboard_firmware_size`。
   - **改造方案**：改为通过 `PianoFirmware` 从 `EFI/UniXNU/firmware/PianoKeyboard/` 运行时读取（允许未配对键盘或无固件文件时降级为只读状态而不阻塞 kext 启动）。
4. **`PianoA830`（Adreno 830 GPU 固件解耦与 Gate 3/Gate 6 升级）**
   - **现状**：[stage-piano-gpu-firmware.py](../../tooling/k27/stage-piano-gpu-firmware.py) 生成 `PianoGpuFirmwarePins.h` 与 `PianoA830Firmware.c`，[NativeAdrenoFirmware.cpp](../../drivers/PianoA830/adreno830/NativeAdrenoFirmware.cpp) 仍硬编码旧 pins，[Adreno830Start.cpp](../../drivers/PianoA830/adreno830/Adreno830Start.cpp) `validateBoard()` 与 [check-kc-gates.py](../../tools/check-kc-gates.py) Gate 3 强制检查单一 `gen80000_sqe.fw` 字节链接进 KC。
   - **改造方案**：
     - 升级 `PianoGpuFirmwarePins.h`、`NativeAdrenoFirmware.cpp` 与 `Adreno830Start.cpp` `validateBoard()`，支持已验证 ROM（OS3/OS4）的合法多版本 SHA-256 白名单，实际 `gmu`/`sqe`/`aqe`/`zap` 固件移至 `EFI/UniXNU/firmware/PianoA830/` 运行时载入。
     - 同步升级 [check-kc-gates.py](../../tools/check-kc-gates.py)：Gate 3 区分「开源预构建 KC 模式（允许运行时载入、严禁弱定义/0 字节占位）」与「平板组装后模式（校验 `EFI/UniXNU/firmware/PianoA830/` 真实固件与 manifest SHA-256）」；Gate 6 新增 `--esp-dir` 模式以直接检验挂载中的真实 FAT32 ESP 目录。

### 4.2 原生 APFS Volume Group 迁移（ADR-001，替代 `SHNGROOT + PersistOverlay`）

按已锁定决策，借本次安装器全面迁移至原生 APFS Volume Group（`PianoSystem (S)` + `Data (D)`），不再使用 `SHNGROOT` 与 `PersistOverlay`：

1. **存储驱动直接暴露与异步写引擎重建（`NativeUfs`，B2 闭环）**
   - **修正 `NXSB` 探测偏移与内层容器契约**：APFS 容器超级块 `nx_superblock_t` 的魔数 `NXSB` 位于块 0 的**字节偏移 32（`0x20`）**（前 32 字节为 `obj_phys_t` 校验和/OID/XID），而非 [RootLayout.h](../../drivers/NativeUfs/RootLayout.h) 中位于偏移 0 的 `magic0`。改造 `RootLayout.h`、`RootPublication.h` 与 [NativeUfs.cpp](../../drivers/NativeUfs/NativeUfs.cpp) 支持识别偏移 `0x20` 的 `NXSB`（或单分区内层 GPT 包装）后，放开 `manifestStatus == 0` / `"OS"+"SystemOS"` 强校验并发布整块可读写（`RW`）的 `macos` 分区 `IOMedia`（保留 GPT 边界守卫）。
   - **下沉并发异步写引擎与 TRIM（防 APFS 卡顿）**：当前 [NativeUfs.cpp](../../drivers/NativeUfs/NativeUfs.cpp) 仅在 `NATIVE_UFS_UNVERIFIED_ROOT` 宏下允许写入，且 `NativeUfsBlock::doAsyncReadWrite()` 调用的 `writeWindow()` 仅为同步单 bounce 阻塞写，无并发队列也无 `doUnmap`（TRIM）。M1 必须解除生产模式的只读限制（仅在已验证 APFS 容器边界内可写），并将 [NativeRamBlock.cpp](../../drivers/NativeRamBlock/NativeRamBlock.cpp) 的多槽异步并发引擎（`DirectAsync` / 批量提交）与 `doUnmap` (`kIOStorageFeatureUnmap`) 完整下沉到 `NativeUfsBlock`。
2. **XNU 单卷引导链与 `NativeRamBlock` 完整退役（B2 闭环）**
   - `v0.7.3` 已通过 [migrate-pianosystem-vg.sh](../../tooling/persist/migrate-pianosystem-vg.sh) 与 [build-k273-image.sh](../../tooling/k273/build-k273-image.sh) 的 `PIANO_SINGLE_VOLUME_UUID` 验证了在线迁移；M1 在此基础上完成无 `NativeRamBlock` 闭环：
     - 移除 [k273-adt.toml](../../configs/k273-adt.toml) 对 `packed_data_ramdisk = true` 的强依赖，并在 [deploy-esp-multiboot.py](../../tooling/linux/deploy-esp-multiboot.py) 中将 `--seed` 改为可选；
     - 验证不挂载 `DataDisk`（`NativeRamBlock::start()` 退场）时 DarwinBoot 与 XNU（[0002-k27-single-volume-pianosystem.patch](../../k27/patches/k273/0002-k27-single-volume-pianosystem.patch)）能直接通过 `/chosen/root-matching` 定位 `PianoSystem (S)` 并由 `apfs.kext` 挂载同容器 `Data (D)`（`vfs.generic.apfs.rosp = 2`）；
     - 同步更新 [live-regression-probe.sh](../../tools/live-regression-probe.sh) 第 12 项探针：将原硬编码检查 `data-persist=2` 与 `NativeRamBlock` 改为检查 `NativeUfs` 读写错误计数、`diskutil apfs listVolumeGroups` 与 `vfs.generic.apfs.rosp == 2`。
3. **纯 Linux / 安装器内离线 APFS Volume Group 组装工具链**
   - 引入并锁定与一加项目同源的 `image/apfs-tools/`（源自 `Droid-VM/macOS-DroidVM`）：
     - `apfsprogs`（`mkapfs`、`apfsck` + `0001-apfsck-weird-compressed-metadata.patch`）；
     - `linux-apfs-rw` 内核模块（编译匹配安装器 Linux 7.4 内核 ABI 的 `apfs.ko` + 归档标志/数据块计数补丁）；
     - `apfs-add-volumes.py` 与 `grow-data-store.py`：在平板安装器中直接基于解压的 Apple `SystemOS` DMG（与 `Data` 初始种子）在 `macos` 分区创建/合并单一 `PianoSystem (S)` 卷与 `Data (D)` 卷（绑定同一 Volume Group UUID 与 `APFS_FEATURE_VOLGRP_SYSTEM_INO_SPACE`），随后离线扩容容器至目标全容量，并强制跑通 `apfsck` 零错误校验才算落盘完成。
4. **内存采纳（`BOOT-004`）、8/12 GB 缩容与 Boot-Args 清理**
   - 继承 `v0.7.4` `BOOT-004` 机制：统一启用 [make-piano-adt.py](../../tooling/adt/make-piano-adt.py) `--memory-adoption` + `piano-mem-mode=adopted` + `piano-outside-pil=1`（24 GB 机型达 **22.97 GiB**），同时补齐 `make-piano-adt.py` 对 **`< 13 GiB`（8/12 GB）`/memory@8c0000000` 节点的缩容逻辑**（结合 `/proc/iomem` 实测连续区），并为 8/12 GB 动态下调 `piano-gpu-mem-proc-cap-mib`（24 GB 默认 `5632`）与 `vm_compression_limit`（默认 `1572864`）。
   - 清理 [piano-120hz-v2.toml](../../configs/profiles/piano-120hz-v2.toml) 中已退役的 6 个 `NativeRamBlock` 参数：`data-persist`、`data-store-lba`、`data-volatile-mib`、`data-volatile-reserve-mib`、`data-store-concurrent`、`data-store-write-back`，使 [boot_args.py](../../tooling/adt/boot_args.py) `legacy_clip()` 始终充裕低于 `1023` 字节红线。

### 4.3 双模式 GPT 规划、安全事务与组合 `boot_a` 自签

1. **双模式 GPT 分区规划器（基于 [gpt-layout.py](../../tooling/linux/gpt-layout.py) 扩展）**
   - 保留 [gpt-layout.py](../../tooling/linux/gpt-layout.py) 的所有硬性保护规则：`WINDOWS_TYPE_GUIDS`、`FORBIDDEN_EXACT`、`FORBIDDEN_PREFIXES`（含 `windows`/`win*`、所有 A/B 固件分区、`super`、`persist`、`metadata` 等）。
   - **模式 A（原厂未改动分区表 — 预设重切模式）**：
     - 严格核对 `userdata` 之前的所有原厂分区起止 LBA 与 Type GUID（适配 `piano` LUN0 实际结构，区分 256G/512G/1TB 总扇区）。
     - 收缩 `userdata` 尾部，按所选布局创建：
       - `macos_esp`（FAT32 EFI System Partition `C12A7328-...`，**默认 `1024 MiB` (`1 GiB`)**，与 `gpt-layout.py --wizard` 推荐一致，确保充足容纳：原厂启动分区备份 ~168–200 MiB + 自启安装器 ≤ 96 MiB + `EFI/UniXNU/` 55–70 MiB + 可选 `--keep-prev` 回滚 55–70 MiB + 共存 Linux/Windows EFI 文件）；
       - `macos`（APFS 容器 `7C3457EF-...`，剩余全部安全空间，需 ≥ 40 GiB）；
       - 可选 `linux_rootfs`（≥ 60 GiB）+ `linux_data`（若用户选择「Android + Linux + macOS」三系统布局）。
     - 同步更新 [gpt-layout.py](../../tooling/linux/gpt-layout.py) `detect_multiboot_partitions()` 识别 `macos_esp`（并允许受控工具写入自己创建的 `macos_esp`），写入前校验 `sgdisk` 零重叠与 CRC32，先写备份 GPT 再写主 GPT 并 `partprobe`。
   - **模式 B（检测到 `windows` 分区或已有 `macos` / `EFI` / `linux_*` — 安全复用模式）**：
     - 若检测到 `windows`（如 #37 分区）或非原厂自定义分区表，**自动锁定禁止改写 GPT 分区表**：
       - 若已存在有效 ESP（`esp`/`sunuefi_esp`/`macos_esp`）与 `macos` 分区（≥ 40 GiB），允许「仅复用已有 `macos` + ESP」执行安装、重装或升级；
       - 针对既有小容量 ESP（如 260–512 MiB），对 `EFI/piano-installer/backup/` 的原厂启动分区镜像启用 `zstd` 压缩，并依据 ESP 实时剩余空间动态降级（空间紧张时自动禁用 `--keep-prev` 或跳过 `piano-self-image` 持久化，确保 `EFI/UniXNU/` 与原厂备份永不写满）；
       - 对任何已有 `EFI/Microsoft`、`EFI/ubuntu`、`EFI/debian`、`EFI/systemd`、`loader/` 目录只读不碰，写入严格限定在 `EFI/UniXNU/` 与 `EFI/piano-installer/`。
2. **交易事务护栏与电源/看门狗安全**
   - 默认全局 `blockdev --setro /dev/sda`，仅在经过用户 UI 确认后的原子写盘事务窗口临时 `setrw`，完成后立即恢复或 `sync`。
   - **写盘前置硬门禁**：电量 `< 30%` 且未接充电器拒绝开写；必须 `unlocked == yes` 且 `current-slot == a`（若当前在 B 槽，明确报错提示用户先在 HyperOS 本地更新全量包同步 A 槽，绝不盲目切换）。
   - 接入 Gunyah 看门狗喂狗守护进程与无操作超时机制（宿主驱动超时退回 fastboot；触控交互无操作超时正常重启）。
3. **组合 `boot_a` 本机自签与一键还原（`restore-android`）**
   - **首次备份**：写任何分区前，将原始 6 个 LUN GPT 备份以及 `boot_a`、`init_boot_a`、`vendor_boot_a` 原厂镜像与 SHA-256 清单原子写入 `EFI/piano-installer/backup/`（且永不覆盖初次原厂备份）。
   - **组合 `boot_a` 生成与自签**：
     - 在平板端调用 [pack-selector.py](../../tooling/switch/pack-selector.py) 将原厂 `boot_a` + `firmware/selector/selector.bin` + UniXNU UEFI Payload 打包，生成 `.avb.json`（提取原厂 `com.android.build.boot.security_patch` 与 `rollback_index`）；若未来 OTA 导致原厂 `boot_a` 膨胀超过 `UNSIGNED_LIMIT`（95 MiB），必须拦截并向 UI 给出明确提示后安全中止；
     - 安装器在平板内存生成或从 ESP 持久化本机专属 `RSA-4096` AVB 密钥（`EFI/piano-installer/keys/avb.pem`），调用内置的 `avbtool.py 1.3.0` 执行 `add_hash_footer --partition_size 100663296 --algorithm SHA256_RSA4096` 并立即 `verify_image`；
     - 写入 `/dev/disk/by-partlabel/boot_a` 后执行 SHA-256 逐字节读回校验，并由纯 Python `boot_slot.py`（`O_DIRECT` 双份 GPT 校验修改）将 `boot_a` 的 A/B 属性字节置为 `0x7F`（active + successful + retries=7）。
   - **`restore-android`**：从 `EFI/piano-installer/backup/` 读取原厂 `boot_a`/`init_boot_a`/`vendor_boot_a` 写回并校验后，还原原厂 GPT 并清零 `sdam@7100` 引导标志。

### 4.4 `installer.img` Linux 运行环境与 LVGL 触控前端

1. **基座镜像构建（`tools/installer-build` + `pins/installer.lock.toml`）**
   - 锁定引用 `xiaomipad-8pro-mainline` 发布的 Linux 7.4 `Image`、`piano.dtb`、`piano-thp` 二进制及模块编译头，并在构建机容器内编译同一版本 ABI 的 `apfs.ko` 与 `socinfo.ko`。
   - `pins/installer.lock.toml` 锁定 Ubuntu 24.04 (`noble`) arm64 `.deb`（`busybox-static`、`gdisk/sgdisk`、`e2fsprogs`、`dosfstools`、`util-linux`、`device-tree-compiler` 供 `dtc`/`fdtput`、`wpa_supplicant`、`zstd`、`tar`、`cpio`、`ca-certificates`、`python3.12` + `cryptography` 等）以及 **`linux/arm64` 原生 `blacktop/ipsw` 与 `lzfse` ELF 二进制**（[decrypt-aea.py](../../tooling/k273/decrypt-aea.py) 与 [decompress-kernelcache.py](../../tooling/k273/decompress-kernelcache.py) 均直接调用这两枚原生二进制，含各自精确 SHA-256）。
   - `pins/installer-ui.lock.toml` 外部锁定 `lvgl`、`cJSON` 与 `NotoSansCJKsc-Regular.otf`（> 10 MiB 字体文件仅构建时拉取，绝不提交到 Git 以严守 `check-oss-parity.py` 2 MiB 限制）。
   - 打包为标准 Android v2 `installer.img`（`gzip` 压缩内核 + `cpio` 压缩 `initramfs` + DTB，严格控制在 `boot_a` 容量上限 `100663296` 字节以内）。
2. **`init` 早期硬件提取与触控/网络拉起（零专有文件进镜像）**
   - 等待 UFS 块设备与 UDC 就绪后建立 `/dev/disk/by-partlabel/*` 并锁定磁盘只读。
   - **只读提取原厂资产**：
     - 挂载 `persist`（`-o ro,noload`）提取传感器注册表（兼容 `v0.7.4` `sunuefi_esp` / `make-sensor-pack.py`）；
     - 挂载或只读解析 `dsp_a`（复用 `v0.7.4` [extract_dsp_ext4.py](../../tooling/cdsp-npu/extract_dsp_ext4.py)）提取 Hexagon V79 CDSP/ANE 运行时（`fastrpc_shell_unsigned_3`、`libc++.so.1`、`libc++abi.so.1`、`fastrpc_shell_3`）；
     - 纯 Python 解析 `super` 动态分区表（Android `liblp` 元数据格式），通过只读 loop/offset 挂载 `vendor_a`/`odm_a`（自动兼容 `erofs` 与 `ext4`），一次性提取：
       1. Novatek 触控固件 + `thp_config` 标定（自动识别面板 `project_vendor_id`，BOE 自动注入 `"invert_y": true`），立即写入 `/run/piano/thp-calibration.json` 并启动 `piano-thp` 守护进程生成 `/dev/input/event*` 触控节点；
       2. `ath12k` Wi-Fi 固件与 `bdwlan` BDF 供 `wpa_supplicant` 连接 Wi-Fi；
       3. 高通 GPU（`gen80000_*`）、VPU（`vpu35_4v.mbn`）、Audio（`fs19xx.fsm`）等 macOS 运行时所需固件，暂存 `/run/piano/firmware/`；
       4. Wi-Fi/蓝牙原生 MAC 地址（供 ADT 注入）。
   - 同时配置 USB ConfigFS ACM Gadget（`/dev/ttyGS0`，绑定 UCSI partner 就绪后生效，防 Type-C 重枚举断链），运行宿主通道服务端，并支持物理按键 / 磁吸键盘 / USB 鼠标输入作为触控异常时的完整兜底。
3. **LVGL 触控 UI（`boot/installer/ui/` + `pins/installer-ui.lock.toml`）**
   - 复用一加已成熟的静态编译 LVGL 架构（`lvgl` + `cJSON` + `NotoSansCJKsc-Regular.otf`，静态链接 `aarch64-linux-gnu` `erhai-installer-ui` → `piano-installer-ui`），通过标准输入/输出单行 JSON 协议与 Python `piano-setup` 解耦通信。
   - 界面流程覆盖：语言选择（中/英）→ 模式选择（全新安装 / 重装 macOS / 仅升级 / 恢复 Android）→ 布局与容量规划（展示受保护 `windows`/Android 分区摘要，支持预设及滑块）→ Wi-Fi 列表/密码/HTTP 代理配置（自动通过 HTTP `Date` 校准时钟以保障 TLS）→ 写前二次确认（展示电量、分区变化与操作清单）→ 分阶段进度条与速率/ETA 显示（预检/备份/分区/下载/组装/引导）→ 完成页（10 秒倒计时重启）。
   - 引入 `--host` 无头回归测试能力与协议校验脚本，支持在 Linux 构建机直接渲染关键界面截图并校验全流程状态机。

### 4.5 平板端纯 Python 组装流水线与 ESP 自启

1. **纯开源 Release 束清单（由 `tools/installer-pack` 在 Linux 构建机产出，B4 闭环）**
   - 构建前置：先运行 [fetch-ubuntu-camera-sources.sh](../../tooling/camera/fetch-ubuntu-camera-sources.sh) 与 [sensor-tables.py](../../tooling/camera/sensor-tables.py) `extract` 生成被 `.gitignore` 忽略的 `data/camera/`，再编译 `PianoCamera` kext。
   - **构建机预编译全量开源 C/ObjC 用户态产物**：因 [build-runtime.py](../../tooling/native/piano-bluetooth/build-runtime.py)（`QcaBTType0.dylib`、`BlueTool`）、[build-di-runtime.py](../../tooling/native/dynamic-island/build-di-runtime.py)（`piano-di-mount`）与 [build-linux-camera.py](../../tooling/camera/extension/build-linux-camera.py)（`PianoCamera.app`、`PianoCameraExtension.systemextension`、`PianoCameraCapture.app`、`mount-sysextd`）当前依赖 `darwin-a830-cc` + `MACOS_SDK`，必须在 `tools/installer-pack` 阶段**全部预编译并完成 4K 签名**打包进 Release 束，彻底消除平板端对 C 编译器与 SDK 的依赖。
   - Release 束同时包含：XNU 27.3 内核镜像、全量去耦原生 `.kext` `.o`/`.json` 集合（含 `PianoCdsp`、`PianoAlsService`）、`kc-build273-piano.py` + `scripts/kc-build.py` + `fileset_kc.py` + `kc_native.py` + `k27/segaddrs.json`（重写 `@OUT@` 相对路径）、UniXNU UEFI FD、`firmware/selector/selector.bin`、Native Metal V2（已 4K 签名）、`PianoStatus.app` / `piano-npud` / `piano-aned` 与 `release.json`（含各组件 SHA-256）。**不包含任何 Apple 镜像、Qualcomm 固件、`dsp_a` 专有库或私钥**。
2. **平板端零编译器组装与两阶段磁盘中转（B4 & 40 GiB / 8 GB OOM 闭环）**
   - **两阶段磁盘工作区（禁止多 GiB 数据进 `tmpfs`）**：依据 `pins.json`，27.3 IPSW `OS.dmg.aea`（10.62 GiB → 解密后 `OS.dmg` 13.50 GiB）与 `SystemOS.dmg.aea`（2.31 GiB → 2.72 GiB）共需 ~16.2 GiB 暂存；在 `macos` 最小 40 GiB 分区且 8 GB 机型无磁盘 Swap 下，安装器先在 `macos` 前段建立初始 APFS 容器、尾段划出临时 `ext4` 中转区存放下载与解密 DMG，完成 `PianoSystem (S) + Data (D)` 写入并提取用户态系统二进制后，删除尾段临时区并通过 `grow-data-store.py` 将 APFS 容器扩满整块 `macos` 分区并执行 `apfsck` 校验（Python KC 链接与 `check-kc-gates.py` 峰值 RAM 约 500–800 MiB，8 GB 机型可安全运行）。
   - **纯 Python 用户态修补与 4K 签名**：在平板端仅运行纯 Python 修补 + [sign_macho_4k.py](../../tooling/k27/sign_macho_4k.py) + [bake-sysext.py](../../tooling/camera/extension/bake-sysext.py)（`prepare_linux_runtime` 子模式），处理从 `OS.dmg` 提取的 `bluetoothd`、`MenuBarAgent`、`sysextd`。
   - **三码、ADT、KC 与运行时固件落盘**：生成本机三码（`tools/gen-identity.py`），结合 `/proc/iomem`（`--memory-adoption` + 8/12 GB 缩容）、蓝牙/Wi-Fi MAC 及本机 `thp-calibration.json`（注入 `/chosen/piano-touch-calibration`）生成 `kernel.macho.adt`；运行 `kc-build273-piano.py` 链接 `kernel.macho`；生成包含全部用户态 Mach-O 的 `kernel.macho.trustcache`；将 `PianoTouch`/`PianoKeyboard`/`PianoA830`/`PianoAudio`/`PianoVideo` 固件统一落盘到 `EFI/UniXNU/firmware/`，NPU/DSP 运行时库落盘到 `/usr/local/lib/dsp`（或 Data 预置目录）。
   - 在平板端调用升级版 `tools/check-kc-gates.py --esp-dir <ESP_MOUNT>/EFI/UniXNU` 执行 6/6 硬门禁（全部通过后才允许写入组合 `boot_a`）。
3. **ESP 自启安装器（`piano-self-image`）**
   - 安装器向 ESP 写入 `EFI/UniXNU/` 的同时，校验自身正在运行的 `installer.img` 哈希并将其拆分为 `Image`、`initramfs.img`、`piano.dtb`、`cmdline` 写入 `EFI/piano-installer/`（含 `installer.initrd_sha256` 自检），并在 `unixnu.toml` 增加 `Installer` 入口，实现日后免电脑从启动菜单一键进入升级与恢复环境。

---

## 5. 目标仓库目录布局与关键改动文件清单

```text
piano-macos/
├── boot/
│   └── installer/                       # [新增] 安装器 initramfs 运行时与 LVGL UI
│       ├── init                         # PID 1 启动脚本（RO 提取/看门狗/USB ACM/UI 启动）
│       ├── extract-stock.py             # 只读解析 super (liblp) + erofs/ext4/persist 提取器
│       ├── device                       # 只读块设备检查、sdam 读取与安全写入辅助
│       ├── server                       # /dev/ttyGS0 ACM 宿主通道服务端
│       ├── piano-net                    # wpa_supplicant + udhcpc + 代理 + HTTP 时钟校准
│       ├── piano-self-image             # 校验并持久化安装器自身到 ESP 供菜单自启
│       └── ui/                          # 静态 LVGL 触控前端 (main.c/ui.c/ui.h/lv_conf.h/build)
├── pins/
│   ├── installer.lock.toml              # [新增] Ubuntu arm64 .deb + 内核/piano-thp/avbtool 锁
│   └── installer-ui.lock.toml           # [新增] LVGL + cJSON + NotoSansCJKsc 锁
├── tooling/
│   ├── installer/                       # [新增] 平板端 & 宿主端共享事务引擎
│   │   ├── main.py                      # 宿主端 USB ACM 客户端与预检入口
│   │   ├── piano-setup                  # 平板端安装主程序入口
│   │   ├── setup_server.py              # UI JSON 协议驱动、进度/速率/日志管理
│   │   ├── tablet.py                    # 平板端安装/重装/升级/还原事务编排
│   │   ├── layout.py                    # 双模式 GPT 规划器（含 windows/Linux 保护）
│   │   ├── boot_slot.py                 # O_DIRECT 双份 GPT A 槽 successful 标记与回滚
│   │   ├── identity.py                  # 本机三码与 AVB 密钥管理
│   │   └── transport.py                 # USB ACM 通道协议封装
│   ├── apfs-tools/                      # [新增] 源自 Droid-VM 的 APFS Volume Group 组装/扩容工具
│   ├── k27/
│   │   ├── build-native-piano-touch.sh  # [修改] 移除编译期固件/标定 .incbin 强绑定
│   │   ├── build-native-piano-keyboard.sh # [修改] 改为运行时固件载荷
│   │   ├── build-native-piano-a830.sh   # [修改] 改为运行时固件载荷 + 多版本白名单 Pin
│   │   └── kext/Piano{Touch,Keyboard,A830}.json # [修改] 补齐 com.unixnu.driver.NativeUfs 依赖
│   ├── adt/
│   │   └── make-piano-adt.py            # [修改] 支持 /chosen/piano-touch-calibration 与 8/12G 缩容
│   └── linux/
│       ├── gpt-layout.py                # [修改] 识别 macos_esp 并与 installer/layout.py 共享规则
│       └── deploy-esp-multiboot.py      # [修改] 统一固件路径至 firmware/、--seed 可选与 Installer 菜单
├── tools/
│   ├── installer-build                  # [新增] Linux 侧打包 installer.img 及其单文件组件
│   ├── installer-pack                   # [新增] Linux 侧打包纯开源 Release 束与预编译用户态产物
│   ├── check-kc-gates.py                # [修改] Gate 3 双模式 + Gate 6 --esp-dir 支持
│   ├── live-regression-probe.sh         # [修改] 第 12 项迁至 NativeUfs + APFS Volume Group 校验
│   └── tests/
│       ├── test_installer_layout.py     # [新增] 双模式 GPT + windows 保护 + 容量规划单测
│       ├── test_installer_boot_slot.py  # [新增] GPT A 槽属性位 O_DIRECT 模拟单测
│       ├── test_installer_extract.py    # [新增] liblp/BOE invert_y 提取逻辑单测
│       └── test_installer_ui.py         # [新增] LVGL 无头协议与页面渲染单测
├── drivers/
│   ├── include/PianoFirmware.h          # [修改] 支持多版本 SHA-256 Pin 白名单
│   ├── common/PianoFirmware.cpp         # [修改] 支持 macos_esp/esp/sunuefi_esp/GUID 查找
│   ├── PianoAudio/AudioPreset.h         # [修改] 支持 macos_esp/esp 多候选查找
│   ├── PianoSensors/SensorsLoad.h       # [修改] 支持 macos_esp/esp/sunuefi_esp 多候选查找
│   ├── PianoTouch/                      # [修改] ADT 读取校准 + 运行时 Novatek 固件（保留 TOUCH-002）
│   ├── PianoKeyboard/                   # [修改] 支持运行时加载 MCU 固件
│   ├── PianoA830/                       # [修改] 支持运行时加载 GPU 固件并校验多版本 Pin
│   └── NativeUfs/                       # [修改] 偏移 0x20 NXSB 识别 + 并发异步写引擎 + TRIM + RW 发布
├── k27/patches/k273/                    # [修改] 完善 ADR-001 单卷 PianoSystem(S)+Data(D) 引导补丁
└── docs/reproducible-build/             # [修改] 同步更新 inventory.json 与 INPUT-INVENTORY.md
```

---

## 6. 分里程碑实现路线图（M0–M6）

```mermaid
flowchart LR
    M0["M0: 3 驱动运行时解耦"] --> M1["M1: ADR-001 原生 APFS 迁移"]
    M1 --> M4["M4: 平板端零编译组装与 OSS 包"]
    M2["M2: installer.img 基座与 RO 提取"] --> M3["M3: 双模式 GPT 与组合 boot_a"]
    M3 --> M4
    M4 --> M5["M5: LVGL 触控 UI 与兜底交互"]
    M5 --> M6["M6: 多规格实机验收与门禁发布"]
```

| 里程碑 | 核心工作内容 | 主机端验证门禁 | 实机出口验收标准 |
|---|---|---|---|
| **M0：驱动运行时解耦** | 统一 `PianoFirmware` 路径至 `EFI/UniXNU/firmware/`、多版本 SHA-256 Pin、补齐 `Piano{Touch,Keyboard,A830}.json` 的 `NativeUfs` 库依赖、泛化 `macos_esp`/`esp`/`sunuefi_esp` 查找；`PianoTouch` 校准迁入 ADT（经批准解除 `PianoTouch.o` 锁并保留 `TOUCH-002`）；升级 `check-kc-gates.py` Gate 3 | 全部驱动主机单测（`CC=clang CXX=clang++`）、`check-kc-gates.py`（含 Gate 4 `>=30` bundles / `>=74` keeping / USB-Host A2 / `ArmDTPlatform ('options')\0`）与 `check-oss-parity.py` 全绿 | 通用编译产出的 KC 仅替换 `EFI/UniXNU/firmware/` 与 ADT 校准即可正常驱动触控（含 BOE `TOUCH-002` 精度）、键盘与 Adreno 830 GPU，且 [live-regression-probe.sh](../../tools/live-regression-probe.sh) `12/12 PASS` |
| **M1：原生 APFS Volume Group 迁移** | 引入 `apfs-tools` 与 `apfs.ko` 补丁；改造 `NativeUfs`（偏移 `0x20` `NXSB` 识别 + 下沉并发异步写/TRIM 引擎）；退役 `NativeRamBlock`/6 个旧 boot-args，完善 `k27` ADR-001 单卷启动链并更新 `live-regression-probe.sh` #12 | `NativeUfs` 单测、Linux 侧离线生成 APFS Volume Group 容器并通过 `apfsck` | `fastboot boot` RAM 引导直挂 `macos` 分区 `PianoSystem (S) + Data (D)` 成功进桌面，`rosp=2`，`.pkg` 安装、存储设置及 `live-regression-probe.sh` `12/12 PASS` |
| **M2：`installer.img` Linux 基座与 RO 提取** | 编写 `pins/installer.lock.toml`（含 `dtc`、`ipsw`、`lzfse`）与 `tools/installer-build`；实现 `init` 早期解析 `super`（`odm_a`/`vendor_a`）/`dsp_a`/`persist` 提取固件、BOE `invert_y`、MAC 与 DSP 运行时，拉起 `piano-thp`、`wpa_supplicant` 与 USB ACM | `test_installer_extract.py`、`installer-build` 容器产物二进制探针全绿，体积 `<= 96 MiB` | `fastboot boot installer.img` 在实机拉起 `piano-thp` 触控、连上 Wi-Fi 并枚举出可用 `/dev/ttyGS0` ACM 串口 |
| **M3：双模式 GPT、自签 `boot_a` 与还原** | 实现 `layout.py`（Mode A 默认 `1 GiB` `macos_esp` + Mode B 安全复用/小 ESP `zstd` 备份降级 + `windows` 硬保护）、`boot_slot.py`、`avbtool.py` 自签与 `95 MiB` OTA 门禁、`deploy-esp-multiboot.py` 扩展与 `restore-android` | `test_installer_layout.py`、`test_installer_boot_slot.py`、模拟原厂/多系统/含 `windows` 与小 ESP 样本集 100% 通过 | 在测试机验证：原厂分区重切、安全复用含 `windows` 分区、`boot_a` 自签冷启动 HyperOS/UniXNU、`restore-android` 100% 还原 |
| **M4：平板端零编译组装与 OSS Release 打包** | 实现 `tools/installer-pack`（含 `data/camera` 生成与预编译蓝牙/灵动岛/相机 C/ObjC 用户态产物）、两阶段磁盘中转区、4 档内存 `--memory-adoption` 与 8/12 GB 缩容 ADT、纯 Python KC 链接、Trustcache、`piano-self-image` 与 `--esp-dir` 门禁 | `test_release_assets`、`repro-check.py`、零泄漏扫描与模拟端到端组装测试 | 在安装器环境内零电脑交互完成下载、两阶段组装并通过平板端 `check-kc-gates.py --esp-dir` 6/6 |
| **M5：LVGL 触控前端与兜底交互** | 移植并定制 `boot/installer/ui/`（中英双语、布局/滑块、Wi-Fi/代理、二步确认、进度/ETA、错误诊断），接入物理键/键鼠/USB ACM 兜底 | `boot/installer/ui/build --host` 无头截图回归与全协议状态机单测 `test_installer_ui.py` 全绿 | 触控屏全程流畅点选完成一次全新安装、一次原地升级、一次菜单自启安装器与一次恢复 Android |
| **M6：多规格实机验收与开源发布** | 覆盖 OS3/OS4、BOE/CSOT 面板、8/12/16/24 GB 内存、256G/512G/1TB 存储与多系统共存场景，补充用户文档、KB 快照与 `INPUT-INVENTORY.md` | `test-doc-links.py`、`privacy-scan.py`、`check-oss-buildability.py`、`repro-check.py`、`check-kb-sync.py` 全部 0 错误 | 输出全规格实机验收报告（含 [live-regression-probe.sh](../../tools/live-regression-probe.sh) `12/12 PASS`）与开源 `installer.img` + 纯开源 Release 束 |

---

## 7. 核心风险登记簿与缓解策略

| 编号 | 风险描述 | 严重度 | 缓解与 fail-closed 机制 |
|---|---|---|---|
| **R1** | **APFS Volume Group 迁移后 `VerifiedRoot` 或 `apfs.kext` 拒挂** | **高** | 在 M1 阶段先保留现有双系统手工建盘回退验证路径，仅用 `fastboot boot` 验证 `NativeUfs` + `0002-k27-single-volume-pianosystem.patch` 直到 `rosp=2` 与桌面功能全通后再合并到安装器 |
| **R2** | **BOE 屏幕触控 `invert_y` 或校准回归导致安装界面无法点击** | **高** | `init` 根据 `gpio100` / `project_vendor_id` 强制校准 `invert_y`；同时在 LVGL UI 保留物理音量键移动焦点+电源键确认、磁吸键盘/USB 鼠标支持，以及 USB ACM `/dev/ttyGS0` 无屏接管 |
| **R3** | **HyperOS 3 / 4 的 `super` 动态分区压缩格式或文件名差异导致提取失败** | **中** | 在 M2 兼容 EROFS 与 ext4 双文件系统及多路径固件搜索；若缺失非关键固件（如无键盘固件）降级告警，若缺失核心触控/Wi-Fi 固件则在 UI 明确报错并允许通过 USB ACM 或 HTTP 补齐 |
| **R4** | **小米 ABL 对自签 AVB `boot_a` 拒绝启动、触发防回滚或 OTA 超 95 MiB 上限** | **高** | 严格复用经验证的 [pack-selector.py](../../tooling/switch/pack-selector.py) 保留原厂 `com.android.build.boot.security_patch` 与 `rollback_index`；强制校验输出镜像精确等于 `100663296` 字节并在触发 `UNSIGNED_LIMIT` (95 MiB) 时 fail-closed 中止报错；写前完整备份到 ESP，并在刷写前提示安全回滚方式 |
| **R5** | **8 GB / 12 GB 机型无 Swap 组装 ~16.2 GiB IPSW 导致 `tmpfs` 爆满或 OOM** | **高** | Python KC 链接与门禁峰值 RAM 约 500–800 MiB，严禁将 16.2 GiB IPSW 放入 `tmpfs`（`/run`）；采用「`macos` 前段 APFS + 尾段临时 ext4 中转 → 删除中转 → `grow-data-store.py` 扩满 + `apfsck`」两阶段磁盘流转，彻底解除 40 GiB 最小分区与 8 GB 内存约束 |
| **R6** | **中国大陆网络下直连 GitHub Release 或 Apple CDN 超时/失败** | **中** | 在 LVGL Wi-Fi 配置页内置完整的 HTTP 代理配置（`host:port`），下载器实现断点续传、超时重试与基于 HTTP `Date` 的自动校时，并记录带脱敏的 `install.log` 到 ESP 便于排查 |
| **R7** | **多系统与 `windows` 分区误擦除风险** | **极高** | 复用并强化 [gpt-layout.py](../../tooling/linux/gpt-layout.py) 的硬保护名单；检测到 `windows` 或自定义分区时**自动禁止修改 GPT 分区表**；写入任何分区前强制通过电量/解锁/槽位/二次 UI 确认四重关卡 |
| **R8** | **`installer.img` 体积膨胀超出 `boot_a`（96 MiB）导致无法自启或引导失败** | **中** | 裁剪 Python stdlib（移除 `test`/`tkinter`/`idlelib`/`unittest` 等），仅保留最小运行 `.deb` 与 `NotoSansCJKsc` 子集/常规字重，并在 `tools/installer-build` 设立 `<= 96 MiB` 硬门禁 |
| **R9** | **Mode B 复用既有小容量 ESP（260–512 MiB）时空间写满失败** | **中** | Mode A 默认建 `1024 MiB` ESP；Mode B 下对原厂启动分区备份开启 `zstd` 压缩，并在剩余空间不足时自动关闭 `--keep-prev` 与/或跳过 `piano-self-image` 持久化，确保核心启动链写入安全 |

---

## 8. 强制验证门禁与开源合规清单

每次代码合并与构建发布前必须全部通过以下验证（当前工作区尚未修改任何源码/构建文件）：

1. **文档与链接一致性**：`python3 scripts/ci/test-doc-links.py`
2. **隐私与零泄漏扫描**：`python3 scripts/ci/privacy-scan.py`
3. **开源构建与仓库卫生检查**：`python3 tools/check-oss-parity.py` 与 `python3 tools/check-oss-buildability.py --ref HEAD`
4. **可复现输入清单与知识库同步校验**：`python3 tools/repro-check.py --public` 与 `python3 tools/check-kb-sync.py`（后续 M0–M6 每次修改源码/脚本/锁文件须同步更新 [inventory.json](../reproducible-build/inventory.json) 与 [INPUT-INVENTORY.md](../reproducible-build/INPUT-INVENTORY.md)）
5. **主机端单元测试**：`python3 -m unittest discover -s tools/tests -q`（M0–M6 逐步补齐 `test_installer_*.py`）
6. **KC 与镜像二进制门禁（M0/M1 起在 Debian 构建机执行）**：`python3 tools/check-kc-gates.py` 6/6 PASS（含 Gate 4：`>= 30` 个 kext bundle、`>= 74` keeping、USB-Host A2 与 `ArmDTPlatform ('options')\0`）
7. **实机回归探针（M0/M1/M6 实机必过）**：[live-regression-probe.sh](../../tools/live-regression-probe.sh) `12/12 PASS`（含 `v0.7.4` `NPU-001`、`DISPLAY-006`、`CAM-003`、`STORAGE-002` 与 `BOOT-004` 回归项；M1 起第 12 项适配 `NativeUfs` + APFS Volume Group 校验）

---

## 9. 架构评审闭环记录（`v0.7.4` Subagent Review）

独立 `research` 子代理对本规划对照 `v0.7.4` (`827cd28`) 全量源码交叉审计后，已将全部 4 项 Blocker 与 6 项主要技术风险直接合入正文：
- **B1 闭环（§4.1）**：统一固件目录至 `EFI/UniXNU/firmware/`、个体触控校准改走 ADT `/chosen/piano-touch-calibration`、升级多版本 SHA-256 白名单、补齐 3 个 kext `.json` 的 `NativeUfs` 库依赖、泛化 `macos_esp`/`esp`/`sunuefi_esp` 查找，并明确 M0 解除 `PianoTouch.o` 锁定与保留 `TOUCH-002`。
- **B2 闭环（§2.2、§4.2）**：修正 `NXSB` 块偏移为 `0x20`、要求下沉 `NativeRamBlock` 并发异步写与 TRIM 引擎至 `NativeUfsBlock`、补充内层 GPT vs 裸容器与无 `DataDisk` 引导验证项，并同步规划退役 6 个旧 boot-arg 与更新 `live-regression-probe.sh` 第 12 项。
- **B3 闭环（§4.3、§7）**：Mode A ESP 默认容量提升至 `1024 MiB`（`1 GiB`），Mode B 增加 `zstd` 备份压缩与剩余空间动态降级策略。
- **B4 闭环（§4.4、§4.5、§7）**：在 `tools/installer-pack` 阶段预编译所有开源 C/ObjC 用户态组件及生成 `data/camera/`；`pins/installer.lock.toml` 明确锁定 `dtc`、`ipsw` 与 `lzfse` 原生 arm64 二进制；补齐 `make-piano-adt.py` 8/12 GB 缩容与 `--memory-adoption` 档位分级；增加两阶段磁盘中转区方案消除 40 GiB / 8 GB OOM 风险。
