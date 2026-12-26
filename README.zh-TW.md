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
| **CPU** · Oryon 8 核 | ✅ | 全核 SMP，與原廠一致的頻率曲線與溫控排程 |
| **記憶體** · 8 / 12 / 16 / 24 GB 全容量 | ✅ | 自動記憶體偵測（24 GB 實測可用 22.99 GiB） |
| **GPU** · Adreno 830 | ✅ | 原生零轉譯 Metal V2、120 Hz 桌面合成、液態與動態壁紙 |
| **NPU / ANE** · Hexagon V79 | ✅ | Hexagon V79 NPU 與 Apple Neural Engine，支援實況文字、照片摳圖（拷貝主體） |
| **顯示** · 內建螢幕 120 Hz | ✅ | 120 Hz 更新率、4 檔原生 HiDPI 縮放、夜覽、原生截圖、系統設定自動調整亮度 |
| **儲存** · UFS 4.0 / APFS | ✅ | 原生 UFS 4.0 高速讀寫與 APFS 持久化系統碟安裝 |
| **輸入** · 觸控螢幕 | ✅ | 原生多指觸控手勢（點按、長按、捲動、縮放、旋轉、防誤觸） |
| **輸入** · 鍵盤保護套 / 觸控板 | ✅ | 原生鍵盤與絲滑觸控板（登入畫面與啟動選單均可用） |
| **輸入** · 實體按鍵 | ✅ | 平板電源鍵（短按鎖定/長按關機）與音量加減鍵預設開啟（`piano-input=1`） |
| **網絡** · Wi-Fi | ✅ | 固定 `en0`、開機自動連線、開關控制、斷線自動重連 |
| **無線** · 藍牙 | ✅ | 藍牙鍵鼠、藍牙耳機與音箱音訊、手機配對 |
| **生態** · 隔空投送 / 接力 | ✅ | AirDrop 雙向傳輸、接力等蘋果生態功能 |
| **音訊** · 喇叭 / 麥克風 | ✅ | 原廠杜比音效外放，內建麥克風（含降噪）與全雙工通話 |
| **電源** · 電池與充電 | ✅ | 電量與充電狀態顯示，67W 原廠充電器約 22.5W 快充，支援 80% 充電上限 |
| **影像** · 攝影機 | ✅ | 前後雙攝 1080p30（Spectra TFE 980）+ 後置自動對焦，支援 Photo Booth 即時預覽與錄影 |
| **生物辨識** · 面容 ID（選用） | ✅ | 獨立 GPL-3.0 倉 [RecognizeMe-piano](https://github.com/mccding/RecognizeMe-piano)（40 語系、極速刷臉解鎖與內建鎖定畫面靈動島） |
| **媒體** · 視訊硬體解碼 | ✅ | H.264 / HEVC 硬體解碼，Safari、QuickTime、Chrome 流暢播放 |
| **媒體** · 視訊硬體編碼 | ✅ | H.264 / HEVC 硬體編碼（Iris VPU / VideoToolbox） |
| **瀏覽器** · GPU 加速 | ✅ | Safari / Chrome 原生支援 WebGL 2 與 WebGPU |
| **引導** · 多系統切換 | ✅ | UEFI Silk 60 FPS 視差 4 系統啟動選單（macOS / HyperOS / Linux / Fastboot，支援磁吸鍵盤與靜默開機） |
| **桌面與建置** · 配套工具 | ✅ | 系統靈動島、支援純 Linux 全流程建置與安裝 |
| **外設** · USB 主機 / OTG | ✅ | USB-C 10 Gbps（UASP），外接 NVMe 實測讀 584 MB/s、寫 695 MB/s |
| **應用** · 第三方 Metal 應用 | 🔧 | 地圖、火炬之光 II 等可正常執行；QQ 部分介面渲染最佳化中 |
| **顯示** · 外接顯示器（USB-C DP） | 🔧 | 除錯中 |
| **輸入** · 自動旋轉 | 🔧 | 感測器資料已通，自動旋轉除錯中 |
| **電源** · 睡眠與喚醒 | ⏳ | 待實機驗證 |
| **影像** · FaceTime | ⏳ | 待實機驗證 |

✅ 已在實機驗證 · 🔧 除錯中 · ⏳ 待驗證

支援範圍：小米平板 8 Pro · 原廠 ROM OS4.0.0 / OS4.0.5 · 不支援 144 Hz 與指紋。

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
- **已有持久化系統盤跨版本升級（如 `v0.7.4 → v0.7.5`，升級前必做！）**：
  1. **切勿直接以新映像啟動舊持久化盤**：新版 KC 的 TrustCache 會校驗 `/Library/GPUBundles/NativeAdrenoMetalV2.bundle` 等使用者層二進位簽章，若磁碟上仍是舊版檔案，直接引導會卡在 Apple 進度條。
  2. **先在目前可進入的 macOS 內執行使用者層升級包**：將新建置出的 `out/userland/userland-update.tar` 複製到平板 macOS 內解壓並執行：

     ```bash
     tar -xf userland-update.tar
     sudo sh apply-update.sh
     ```

     `apply-update.sh` 會自動更新 `NativeAdrenoMetalV2`、HiDPI 顯示器設定、NPU/ANE 執行期、離線烘焙攝影機 `sysext-seed` 與使用者層常駐程式，並在 `--live` 模式下自動修復 `Wi-Fi → en0` 綁定（約 15 秒完成，無損保留全部 Wi-Fi、帳號與個人資料）。
  3. 升級完成後重啟進入 Fastboot，執行 `fastboot boot <新映像>` 即可直接進入桌面。
  4. **若忘記提前更新、已卡在 Apple 進度條的急救方式**：無需重裝或清盤——保持 USB 連線，透過 USB 除錯序列埠 root shell（如 macOS 主機 `/dev/cu.usbmodem*`）補跑一次 `sudo sh apply-update.sh`，再重啟進 Fastboot 重新引導即可無損恢復。

### 完整功能復刻必看（使用者層升級 / AirDrop / Hexagon NPU / 4 系統多引導）

1. **每次升級/部署必做：更新使用者層（`userland-update.tar` + `sudo sh apply-update.sh`）**：
   - 僅替換核心或引導映像而不執行 `apply-update.sh`，會漏掉 1080p30 攝影機擴充、AirDrop 藍牙修補、NPU 常駐程式、新版 Metal V2 以及舊元件的清理；請在目前可進入的 macOS 下解壓並執行 `sudo sh apply-update.sh` 後再重啟引導新映像。
2. **AirDrop / 隔空投送完整生效前提**：
   - 建置時務必填入有效的個人蘋果三碼（`--serial` / `--mlb` / `--rom`，且 `ROM` 與真實網卡身分對齊；公開倉嚴守隱私不內建三碼）；
   - 完整跑完 `tooling/linux/build-all-linux.sh` 的 `parity` 步驟（擷取並重簽 `bluetoothd` + 寫入 TrustCache），進入 macOS 後以 root 執行產生的 `sudo sh apply-update.sh` 刷入 `userland-update.tar` 並重新開機。
3. **Hexagon NPU（CDSP / 實況文字）完整生效前提**：
   - `build-all-linux.sh` 僅在建置機裝有支援 `--target=hexagon` 的 `clang` **且** 提供了從本機擷取的 `dsp` 分區映像（`tooling/cdsp-npu/extract_dsp_ext4.py`，或透過 `PIANO_DSP_IMG` / `PIANO_DSP_DIR` 指定；高通私有韌體受版權限制，倉庫不附帶）時才會編入 `piano-npud` 與 Hexagon DSP 執行期；
   - 若缺少 Hexagon `clang`，腳本會提示略過而不報錯，需先裝齊工具鏈與 `dsp` 韌體再重新編包。
4. **離線 4 系統多引導安裝（Silk 60 FPS 選單：`macOS / HyperOS / Linux / Fastboot`）**：
   - `build-all-linux.sh` 預設產出的是 `fastboot boot` 臨時 RAM 映像。如需離線開機直出 4 項多啟動選單：
     1. 使用 `tooling/switch/pack-selector.py` 將本機原廠 Android `boot.img` + `firmware/selector` + 新版 `PIANO.fd` 合併為雙啟動 `boot.img`，並刷入目前作用中的 `boot` 槽位；
     2. 在 Linux 下掛載 FAT32 ESP（如 `/boot/efi`），執行 `tooling/linux/deploy-esp-multiboot.py` 寫入 `EFI/UniXNU/`（自動偵測 `adopted` 記憶體模式、自動帶入磁吸鍵盤韌體 `/lib/firmware/nanosic/piano/MCU_Upgrade.bin`，支援 `--data-store-lba`、`--linux-kernel` / `--linux-dtb` 與 `--logo-bmp` 自訂開機圖）。
5. **實體按鍵（電源鍵 / 音量+ / 音量-）預設開啟與驗證**：
   - `v0.7.5` 的 `configs/profiles/piano-120hz-v2.toml` 已預設包含 `piano-input=1`（新建置映像在 split-ADT 下會自動寫入 `/chosen/piano-boot-args-ram` 尾部，非 split 下直接寫入 `unixnu.toml`）；
   - 舊版升級使用者若暫不重編 ADT，可在 Linux 下掛載 ESP，在 `/boot/efi/EFI/UniXNU/unixnu.toml` 的 `macos` `args` 中補入 `piano-input=1`（確保整行 `< 1024 B`）；重啟進 macOS 後執行 `ioreg -r -c PianoInput` 檢查節點，並實測短按鎖屏、長按關機與音量鍵。
6. **可選：面容 ID / Face ID 完整復刻步驟（獨立 GPL-3.0 倉 `RecognizeMe-piano`）**：
   - 複製並拉取 `AntiSpoofLiveness` 子模組與 Git LFS 權重：

     ```bash
     git clone --recurse-submodules -b feat/piano-camera-native-ui https://github.com/mccding/RecognizeMe-piano.git
     cd RecognizeMe-piano && git lfs pull && git submodule foreach git lfs pull
     ```

   - 在平板 macOS 上用 Xcode 命令列編譯 `RecognizeMe.app` 與 `RecognizeMe.prefPane` 並 ad-hoc 重簽：

     ```bash
     xcodebuild -project RecognizeMe.xcodeproj -scheme RecognizeMe -configuration Release -arch arm64 \
       -derivedDataPath build CODE_SIGN_IDENTITY="-" CODE_SIGNING_REQUIRED=NO CODE_SIGNING_ALLOWED=YES \
       ENABLE_HARDENED_RUNTIME=NO ENABLE_ENHANCED_SECURITY=NO AD_HOC_CODE_SIGNING_ALLOWED=YES build
     xcodebuild -project RecognizeMe.xcodeproj -scheme RecognizeMeSettings -configuration Release -arch arm64 \
       -derivedDataPath build CODE_SIGN_IDENTITY="-" CODE_SIGNING_REQUIRED=NO CODE_SIGNING_ALLOWED=YES \
       ENABLE_HARDENED_RUNTIME=NO ENABLE_ENHANCED_SECURITY=NO AD_HOC_CODE_SIGNING_ALLOWED=YES build
     codesign --force --deep --sign - --entitlements RecognizeMe/RecognizeMe.entitlements build/Build/Products/Release/RecognizeMe.app
     codesign --force --deep --sign - build/Build/Products/Release/RecognizeMe.prefPane
     ```

   - 安裝到 `/Applications/RecognizeMe.app` 與 `/Library/PreferencePanes/RecognizeMe.prefPane`。
   - 授權與自啟：在「系統設定 → 隱私權與安全性」授予**相機**與**輔助使用**權限（關閉 SIP 的測試機也可透過 `TCC.db` 預授）；建立 `~/Library/LaunchAgents/ryo.RecognizeMe.agent.plist`，參數含 `--background`、`LimitLoadToSessionType = Aqua`、`KeepAlive = { Crashed = true }`。
   - 開啟「系統設定 → 面容 ID」錄入人臉，鎖定畫面即可使用（公開版未裝外部輔助時會自動啟用內建靈動島動畫）。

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
