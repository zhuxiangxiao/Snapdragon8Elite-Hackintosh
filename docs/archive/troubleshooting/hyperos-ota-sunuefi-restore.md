# HyperOS OTA 后恢复 SunUEFI 合体 BOOT（2026-12-12 实测）

**现象**：HyperOS OTA 会切换 A/B 活动槽，并往新槽写入纯原厂 `boot`，开机 3 秒选择页消失，直接进入澎湃 OS。
`macos`（sda38）、`windows`（sda37）、`sunuefi_esp`（sda35）、`sunuefi_root`（sda36）不受影响。

## 2026-12-12 现场

| 项 | 值 |
|---|---|
| OTA 后 ROM | `OS4.0.5.0.XPYCNXM`，活动槽 `b`，`snapshot-update-status: none`，`unlocked: yes` |
| `boot_b` 原厂（OTA 写入） | `4881ea581a4fa744315adcfc460fc4b40d03414f9c6220b394a3a74c146193cc` |
| `boot_a` 旧合体（OTA 前，未改动） | `35b9ce0ac4e9d6e78d40b2231abc80e7ec1a7ad20c4ad3a849784874a505f794`（RSTR 还原出的旧原厂 `f154cb7c…`） |
| 新合体 `boot_b`（已刷入并读回一致） | `b961828b19c88787500a38dd0e82bfc182bf1b3aafa357f478834f703986dfcb` |
| SunUEFI 载荷 | v1.0.0 模块 payload，与旧 `boot_a` 内载荷逐 SHA 一致；路线 `target=1`（UEFI） |
| 备份位置 | `local/sunuefi-restore/backup-20261212/`（`boot_a/boot_b_20261212.img`、`stock_boot_b_OS4.0.5.0.img`、`combined_b_uefi.img`） |

## 流程（无需安卓 Root）

1. 在 Android 里执行 `adb reboot bootloader`，然后运行 `fastboot getvar unlocked` 和 `fastboot getvar current-slot`。**不要** `--set-active` 回旧槽。
2. 执行 `fastboot boot SunUEFI-UEFI-Fastboot.img`（只在内存里运行，来自 v1.0.0 的 `SunUEFI-UEFI-Fastboot.zip`），再执行 `fastboot -s SunUEFI-piano oem boot-stable`，进入原有 Debian。
   在这台 Mac 上 SunUEFI fastboot 会报 `could not clear input pipe`，可以忽略；命令要包一层 `perl -e 'alarm 20; exec @ARGV'`。
3. 在 Debian 里用 `sudo dd` 读出两个 `boot_*`，拷回 Mac 并核对 SHA256。
4. 用模块 ZIP 里的 `bin/piano-boot-repack`，以文件模式依次执行：
   `repack --input stock --selector/--shim/--fd/--app payload/* --selector-memory-bytes 33344 --selector-metadata-offset 24000`，
   然后 `request --target uefi`，最后 `restore`，确认还原结果与原厂逐字节一致。
   selector 的两个数值取自同一模块里的 `policy.json`。
5. 执行 `fastboot flash boot_<当前槽> combined.img`，然后 `fastboot reboot`；回到 Debian 后用 `sha256sum` 读回分区核对。
   fastboot 输出里的 `fetch super ... unknown command` 是新版 platform-tools 的探测报错，不影响刷写。

**回滚**：执行 `fastboot flash boot_b stock_boot_b_OS4.0.5.0.img`。

**依据**：上游 `slwyts/Project-SunUEFI` 仓库里的 `docs/devel/boot/combined-boot.md`、`docs/user/recovery.md`、`docs/user/temporary-boot.md`。
