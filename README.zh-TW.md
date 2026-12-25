<p align="center">
  <img src="docs/assets/header.webp" alt="Snapdragon8Elite-Hackintosh" width="100%">
</p>

<h1 align="center">Snapdragon8Elite-Hackintosh</h1>

<p align="center">
  <b>在驍龍 8 至尊版平板上，從 UEFI 直接啟動 macOS 27 —— 原生零轉譯 Metal</b><br>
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
  <a href="README.md">简体中文</a> · <b>繁體中文</b> · <a href="README.en.md">English</a>
</p>

<p align="center">
  <a href="docs/zh-CN/install.md">安裝教學</a> ·
  <a href="docs/zh-CN/benchmarks.md">跑分與最佳化</a> ·
  <a href="docs/reproducible-build/PLAN.md">可重現建置</a> ·
  <a href="CONTRIBUTING.md">參與貢獻</a>
</p>

> 開發者與 AI Agent 從零建置？先看 [建置指南](docs/BUILD-GUIDE.md)。

> 遇到問題？先看 [故障排查](docs/zh-CN/troubleshooting.md)。

---

> [!WARNING]
> 本專案仍在實驗階段，一切依現狀提供。刷機或開機失敗可能讓裝置暫時無法開機，也可能損壞資料，請務必先備份，只在你不介意風險的裝置上試用。本專案是社群獨立、非營利的開源工作，與 Apple、高通、小米沒有任何官方關係。倉庫裡沒有 Apple 系統檔案，也沒有高通或小米的韌體。

| 原生零轉譯 GPU | 日常生態打通 | 安全測試與三系統 |
| --- | --- | --- |
| Metal（AIR）→ NIR → IR3 → PM4 直編，脫離 Turnip / Vulkan 轉譯層 | 120 Hz 顯示、完整藍牙（含音訊）、AirDrop / 接力、67W / 22.5W 快充 | `fastboot boot` 零寫入測試 + UniXNU 三系統切換（Android / macOS / Debian） |

## 架構與啟動鏈

```text
fastboot boot（測試）  ──► RAM 映像（UEFI FD + k27 核心 + ADT + 酬載）
                              │
                              ▼
                         DarwinBoot ──► XNU（EL1）+ 原生驅動

磁碟安裝             ──► ABL → BootShim + UniXNU FD → 啟動選單（unixnu.toml）
                              │
                              ▼
                         ESP 分區酬載 ──► DarwinBoot ──► XNU（EL1）+ 原生驅動
```

零轉譯管線對比：

```text
本專案： Metal（AIR）→ NIR → IR3 → PM4 → Adreno 830      零 Vulkan / Turnip 開銷
傳統路徑： Metal → Vulkan / Turnip → IR3 → PM4 → Adreno 830   轉譯層開銷
```

核心是 Apple 開源 XNU 的 k27 移植線（xnu-12377 + 修補 0001–0076），在本倉庫 `k27/` 內維護（基線 `5ba8df86`）。驅動基座來自 `lenzhang/UniXNU-xiaomipad8pro`；本專案在此之上增加了 Native Metal V2 原生零轉譯 GPU 路徑（AIR → NIR → IR3 → PM4）、BO/fence 閉環、完整藍牙和三系統切換等工作。所有 kext 與 macOS 27.3 附帶的 kext 一起連結成 Kernel Collection。

## 實測跑分

小米平板 8 Pro 同機實測（Geekbench 7）：

| 測試項 | macOS 27.3（原生零轉譯） | 同機參考（Debian / Windows） | 備註與對比 |
| --- | ---: | ---: | --- |
| CPU 單核 | **2,479** | Debian `2,639` / Windows `2,350` | 達同機 Debian **93.9%**（fix13 實測日誌） |
| CPU 多核 | **8,717** | Debian `9,326` / Windows `9,000` | 達同機 Debian **93.5%**（fix13 實測日誌） |
| GPU Metal | **12,095** | Windows `18,800`（文件參考） | **100% 原生零轉譯**；fix13 為 `12,022`（11/11 子項全通過） |

轉譯路徑的歷史最高分為 14,387，但主線堅持原生零轉譯。分數將在正式發布版本上重新實測。測試方法和逐版本最佳化見[跑分與最佳化](docs/zh-CN/benchmarks.md)。

## 硬體支援與待辦

| 子系統 / 功能 | 狀態 | 說明 |
| --- | :---: | --- |
| **CPU** · Oryon 8 核 | ✅ | 全核 SMP，與 Android 對齊的頻率曲線，TSENS 溫控限頻 |
| **記憶體** · 24 GB 機型可用記憶體 | ✅ | 可用 **22.05 GiB**：Mu-Silicium HOB-FDT 即時記憶體表 + 跳過可複用 CMA + 4 KiB 桌面 VM 對齊與共享 AUTH 快取 |
| **GPU** · Adreno 830 原生 Metal（零轉譯） | ✅ | 120 Hz 零拷貝合成、原生 Metal V2（AIR → NIR → IR3 → PM4，零轉譯）、4 KiB 分頁顯存、802 MiB 共享 GPU Tier 與 Adreno 830 硬體 10-bit P010 零拷貝液態/動態壁紙渲染 |
| **顯示** · 內建螢幕 120 Hz | ✅ | 120 Hz 更新率、4 檔原生 HiDPI 縮放、`GopScale` 髒矩形流暢拖窗、夜覽（DSPP PCC）、原生截圖（註：自動亮度需額外開啟 `piano-backlight-auto=1` 並提供本機 `sensors/piano-sensors.pack`） |
| **儲存** · UFS / APFS 持久安裝 | ✅ | UFS 4.0 原生 256-PRDT 零拷貝 + 8 MiB QD8 非同步引擎（GIC SPI 297 中斷 + S2R 排空屏障）、自適應容量 APFS Data 持久卷（1 TB 機型 689 GiB）與寫回加速 |
| **輸入** · 觸控螢幕 | ✅ | 原生內建多指手勢（點按、長按、捲動、雙指縮放、旋轉、防誤觸）、IRQ-first 低延遲與連通域質心防重壓抖動，綁定內建顯示器 |
| **輸入** · 鍵盤保護套 / 觸控板 | ✅ | 原生打字與觸控板，登入視窗與引導選單均可用 |
| **網絡** · Wi-Fi | ✅ | 固定綁定 `en0`（含 `--live` 跨版本升級自動自癒）、開機自動連線、開關控制、斷線自動重連 |
| **無線** · 藍牙 | ✅ | 藍牙鍵盤、藍牙滑鼠/觸控板、藍牙耳機與音箱音訊、手機配對 |
| **生態** · 隔空投送 / 接力 | ✅ | AirDrop（AWDL）雙向傳輸、接力等蘋果生態功能 |
| **音訊** · 喇叭 / 麥克風 | ✅ | 原廠杜比音效外放，內建麥克風（含 RNNoise 降噪）與主動全雙工；注：Siri 語音輸入待補 `IOAudio2` DataSource 控件（`AUDIO-003`） |
| **電源** · 電池與充電 | ✅ | 電量與充電狀態顯示，小米原裝 67W 充電器約 22.5W 快充，支援 80% 充電上限 |
| **影像** · 攝影機 | ✅ | 零憑證前後雙攝（`PianoCamera.app` + `sysextd`，純 Linux 預設建構鏈內建），Photo Booth 即時預覽與前後錄影 |
| **媒體** · 視訊硬體解碼 | ✅ | Iris 視訊核心 H.264 / HEVC 硬體解碼（Safari、QuickTime、Chrome 流暢播放） |
| **瀏覽器** · Safari / Chrome GPU 加速 | ✅ | 免參數 WebGL 2 與 WebGPU（Adreno 830 硬體適配） |
| **引導** · 三系統切換（Android / macOS / Debian） | ✅ | UniXNU 引導選單三系統切換（不觸碰預留 Windows 分區） |
| **桌面與建構鏈** · 純 Linux 全流程 | ✅ | 選單列 `PianoStatus.app`、靈動島 `MenuBarAgent`、原生液態/動態壁紙、純 Linux 零 Mac 全流程建構與安裝鏈（無 Apple ID 提取 `MacOSX.sdk`） |
| **外設** · USB 主機 / OTG（10 Gbps + UASP） | ✅ | USB-C DRD 角色切換、10 Gbps SuperSpeed+ 外接 NVMe 硬碟盒實測（順序寫 **695 MB/s** / 順序讀 **584 MB/s** / 4K 隨機讀 7.1k IOPS）、UASP 與 `fskitd` 掛載已實機驗證 |
| **應用** · 第三方 Metal 應用相容 | 🔧 | 地圖（Maps）、火炬之光 II 等已恢復正常渲染；QQ 7.0.6（Electron/ANGLE）局部渲染問題追蹤中（`GPU-005`） |
| **媒體** · 視訊硬體編碼（Iris VPU） | 🔧 | 480p / 1080p H.264 硬體編碼自檢已通過，系統級接入除錯中 |
| **顯示** · 外接顯示器（USB-C DP） | 🔧 | 除錯中 |
| **輸入** · 自動旋轉 | 🔧 | 加速度計資料已通，日常自動旋轉除錯中 |
| **電源** · 睡眠與喚醒 | ⏳ | 保護套與電源鍵策略已具備，物理實機待驗證 |
| **影像** · FaceTime | ⏳ | 攝影機與麥克風權限已就緒，視訊通話預覽待驗證 |

✅ 已在實機驗證 · 🔧 除錯中 · ⏳ 待驗證

支援範圍：小米平板 8 Pro · 原廠 ROM OS3.0.303.0 / OS4.0.5 · 不支援 144 Hz、指紋與 NPU。

## 快速開始

完整步驟見 **[安裝教學](docs/zh-CN/install.md)**。大致流程如下：

```bash
bash tools/doctor.sh
python3 tools/gen-identity.py
python3 tools/install-volatile.py
fastboot boot boot-piano-macos-ram-<variant>.img
```

- [`tools/gen-identity.py`](tools/gen-identity.py)（[直接下載](https://github.com/mccding/Snapdragon8Elite-Hackintosh/raw/main/tools/gen-identity.py)）：生成序列號、MAC 前綴和平台 UUID。
- [`tools/install-volatile.py`](tools/install-volatile.py)（[直接下載](https://github.com/mccding/Snapdragon8Elite-Hackintosh/raw/main/tools/install-volatile.py)）：自動偵測 12 / 16 / 24 GB 記憶體、驗證 SHA-256 並印出確切的 `fastboot boot` 命令。

> [!IMPORTANT]
> 每台裝置都必須用 `gen-identity.py` 生成自己的身分。不要複製別人的 `config/machine.env`，也不要把自己的提交到倉庫（該檔案權限為 0600，已被 `.gitignore` 排除）。

### 升級前必看：全新安裝 vs 已有持久化系統盤跨版本升級

- **全新安裝（首次引導或新建置的持久化 Data 卷）**：直接執行 `fastboot boot boot-piano-macos-ram-<variant>.img` 即可直進桌面，無需額外操作。
- **已有持久化系統盤跨版本升級（如 `v0.7.2.x → v0.7.3`，升級前必做！）**：
  1. **切勿直接以新映像啟動舊持久化盤**：新版 KC 的 TrustCache 會校驗 `/Library/GPUBundles/NativeAdrenoMetalV2.bundle` 等使用者層二進位簽章，若磁碟上仍是舊版檔案，直接引導會卡在 Apple 進度條。
  2. **先在目前可進入的 macOS 內執行使用者層升級包**：將新建置出的 `out/userland/userland-update.tar` 複製到平板 macOS 內解壓並執行：

     ```bash
     tar -xf userland-update.tar
     sudo sh apply-update.sh
     ```

     `apply-update.sh` 會自動更新 `NativeAdrenoMetalV2`、HiDPI 顯示器設定與使用者層常駐程式，並在 `--live` 模式下自動修復 `Wi-Fi → en0` 綁定（約 15 秒完成，無損保留全部 Wi-Fi、帳號與個人資料）。
  3. 升級完成後重啟進入 Fastboot，執行 `fastboot boot <新映像>` 即可直接進入桌面。
  4. **若忘記提前更新、已卡在 Apple 進度條的急救方式**：無需重裝或清盤——保持 USB 連線，透過 USB 除錯序列埠 root shell（如 macOS 主機 `/dev/cu.usbmodem*`）補跑一次 `sudo sh apply-update.sh`，再重啟進 Fastboot 重新引導即可無損恢復。

`build.sh`、`verify.sh` 與容器化建置仍在進行中，見 [docs/reproducible-build/PLAN.md](docs/reproducible-build/PLAN.md)。

## 儲存庫結構

| 路徑 | 內容 |
| --- | --- |
| [`tools/`](tools/) | 建置與驗證工具：`doctor.sh`、`gen-identity.py`（[直接下載](https://github.com/mccding/Snapdragon8Elite-Hackintosh/raw/main/tools/gen-identity.py)）、`install-volatile.py`、`repro-check.py` 已就緒；`build.sh` / `verify.sh` 正在準備中 |
| [`docs/`](docs/) | 文件：安裝教學、跑分、可重現建置計畫與證據 |
| [`config/`](config/) | 每機設定範本（`machine.env.example`） |
| [`reviews/`](reviews/) | 審查記錄 |
| [`refs/INDEX.md`](refs/INDEX.md) | 上游固定參考快照索引 |
| [`drivers/`](drivers/) | 原生 kext 驅動（`NativeUfs`、`PianoA830`、`PianoBluetooth` 等） |
| [`metal-v2/`](metal-v2/) | Native Metal V2：PM4 / AIR→IR3 管線與 FFI |
| [`k27/`](k27/) | k27 核心修補與 ADT 工具 |
| [`tooling/`](tooling/) | 持久化、引導映像、韌體與 KC 工具鏈 |
| [`configs/`](configs/) | kext 順序、keep-set 與使用者層清單 |
| [`tools/`](tools/) | 建置入口與門禁：`doctor.sh`、`gen-identity.py`、`install-volatile.py`、`repro-check.py`、`check-kc-gates.py`（5 項 KC/映像二進位硬門禁） |

## 參與貢獻

回饋透過 [GitHub Issues](https://github.com/mccding/Snapdragon8Elite-Hackintosh/issues) 提交，貢獻透過 Pull Request。每個 PR 都必須通過 `doctor.sh → build.sh → verify.sh`、更新 `inventory.json`、通過 `tools/repro-check.py`，且不得包含二進位檔案或個人資料；涉及裝置的變更需附 RAM 開機測試證據。詳見 [CONTRIBUTING.md](CONTRIBUTING.md)。

## 致謝

| 領域 | 專案與說明 |
| --- | --- |
| **核心、引導與工具鏈** | [apple-oss-distributions/xnu](https://github.com/apple-oss-distributions/xnu)（Apple 開放原始碼 XNU） · [Droid-VM/macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM)（k27 核心、KC 工具鏈與 seed 血統） · [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium)（UEFI 韌體框架） · [UniXNU](https://github.com/UniXNU/UniXNU)（組織：UniXNU、NativeMetal、Ath12kWifi、DarwinBoot、ArmDTPlatform、AdrenoMetal、GopFramebuffer、UniXNU-sm8550-common） · [AFK-surf/xnulinux](https://github.com/AFK-surf/xnulinux)（XNU/Linux 引導與核心參考） · [mccding/UniXNU-sheng](https://github.com/mccding/UniXNU-sheng)（UniXNU-sheng 分支參考） · [torvalds/linux](https://github.com/torvalds/linux)（`drm/msm` / `dma-buf` / `fastrpc` 設計參考） |
| **GPU 與原生 Metal 管線** | [gdsjzh/SnapMetal](https://github.com/gdsjzh/SnapMetal)（原生零轉譯 Metal 參考） · [mesa/mesa](https://gitlab.freedesktop.org/mesa/mesa)（freedreno / ir3 / adreno_pm4 設計參考） · [Snapintosh/air2ir3](https://github.com/Snapintosh/air2ir3)（AIR → IR3 著色器編譯參考） · [Snapintosh/SnapAdreno](https://github.com/Snapintosh/SnapAdreno)（Adreno 驅動參考） · [ry-diffusion/Crimson](https://github.com/ry-diffusion/Crimson)（GPU / 著色器管線參考） |
| **裝置基座與無線/生態驅動** | [lenzhang/UniXNU-xiaomipad8pro](https://github.com/lenzhang/UniXNU-xiaomipad8pro)（裝置原始碼基座） · [IssacL04/UniXNU-sm8750-common](https://github.com/IssacL04/UniXNU-sm8750-common)（Sm8750Platform 工具包） · [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos)（Adreno 830 / SM8750 參考） · [yzddmr6/xiaomipad-8pro-mainline](https://github.com/yzddmr6/xiaomipad-8pro-mainline)（主線 Linux 核心參考） · [u0er/Unixnu-WCN7860-WiFiDriver](https://github.com/u0er/Unixnu-WCN7860-WiFiDriver)（WCN7860 Wi-Fi 驅動參考） · [zheznanohana/nekodrop](https://github.com/zheznanohana/nekodrop)（AirDrop / AWDL 協定參考） · [slwyts/Project-SunUEFI](https://github.com/slwyts/Project-SunUEFI)（SunUEFI 啟動與分區命名來源） |
| **工具與社群貢獻** | [sqlsec/Snapdragon-Hackintosh](https://github.com/sqlsec/Snapdragon-Hackintosh)（重要貢獻） |

以及所有貢獻者。完整列表見 `refs/INDEX.md`。

## 授權

本專案原創程式碼以 [MIT 授權](LICENSE) 發布，第三方程式碼說明見 [NOTICE](NOTICE)。各原始檔案以檔案頭標註的授權為準。

## 支援與贊賞

如果這個專案對你有幫助，歡迎請作者喝杯咖啡：

<p align="center">
  <img src="docs/assets/wechat-donate.png" width="200" alt="微信贊賞"><br>
  微信贊賞
</p>
