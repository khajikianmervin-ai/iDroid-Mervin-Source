<p align="center">
  <img src="assets/idroid-logo.svg" alt="iDroid" width="96" height="96">
</p>

<h1 align="center">iDroid</h1>

<p align="center">
  在普通 App 裡，讓未經修改的 iOS 原生跑在 Android 上。<br>
  不用刷機。不用 root。不做 CPU 模擬。
</p>

<p align="center">
  <a href="https://idroid.run/">官網</a> ·
  <a href="https://github.com/tiann/iDroid/releases/latest">下載 APK</a> ·
  <a href="https://youtube.com/shorts/Af5EwiU-crM">演示影片</a> ·
  <a href="KNOWN-ISSUES.md">已知問題</a> ·
  <a href="https://github.com/tiann/iDroid/discussions">討論區</a>
</p>

> [English](README.md) · 简体中文

---

iDroid 讓一套未經修改的 iOS 系統跑在 Android 上——一直進到主畫面與應用程式——用的是你手機
arm64 CPU 的原生執行能利，裝在一個普通 App 裡，不需要 root，也不需要刷機。這裡沒有 CPU
模擬，也沒有虛擬機器監視器：一個叫 `ikernel` 的小程式代替了 Apple 的 XNU 內核。

> **仍在開發中。** 會有粗糙的地方，也會有缺失的功能。iDroid 本身不含任何 Apple 的軟件：
> 固件是 App 直接從 Apple 的伺服器下載到你裝置上的。

## 演示

<p align="center">
  <a href="https://youtube.com/shorts/Af5EwiU-crM">
    <img src="https://img.youtube.com/vi/Af5EwiU-crM/maxresdefault.jpg" alt="iOS 27.2 在 Android 上、在一個普通 App 裡執行" width="600">
  </a>
</p>

<p align="center">
  <a href="https://youtube.com/shorts/Af5EwiU-crM">在 YouTube Shorts 觀看：iOS 27.2 在 Android 上、在一個普通 App 裡執行</a>
  · 互動式預覽：<a href="https://idroid.run/">idroid.run</a>
</p>

## 能做什麼

- **普通 App，不刷機、不 root。** 你的 Android 系統和資料不受影響。切到別的 App，iOS
  仍在後台繼續跑；強行停止或解除安裝 App，它會乾淨地關機。
- **原生速度。** iOS 的程式碼直接跑在手機的 CPU 上，沒有指令翻譯。首次準備完成之後，
  iOS 開機到主畫面不到一分鐘。
- **硬件加速繪圖（最高 120 FPS）。** 在支援的 GPU 上，Metal 透過 Vulkan 跑在手機的 GPU
  上，最高可到螢幕重新整理率；不支援時 iOS 回退到 CPU 繪圖。
- **全屏觸控、手勢、按鍵和聲音。** 畫面延伸到攝像頭開孔四周，支援 iOS 的邊緣滑動手勢
  （回主畫面、控制中心）和 Android 的音量鍵，iOS 的聲音直接從揚聲器播放。
- **聯網。** iOS 裡的應用共用 Android 裝置的外網連線，而內部監聽的服務只留在 loopback
  裡。
- **安裝 `.ipa`。** 把 `.ipa` 檔案分享給 iDroid，或者用「安裝到 iOS」打開它，就能把
  未加密的構建裝到主畫面。（App Store 下載的包是加密的，跑不起來。）同一個安裝器也接受
  IPA 格式的 `.tipa` 檔案。要在 iOS 內下載，先在 iDroid 裡的 Android 設定中安裝
  **iDroid Assistant**，然後在「檔案」裡把檔案分享給 iDroid，並在 iOS 裡確認。這不會帶來
  TrollStore 的權限。

## 它是怎麼做到的

Android 手機和 iPhone 都是 arm64 架構，所以 iDroid 只替換內核：

- **`ikernel` 扮演 XNU。** iOS 發出的每一次系統呼叫都被 `seccomp` 截住，由 `ikernel`
  應答（BSD 呼叫、Mach IPC、IOKit 等）。
- **真實的程序。** 每個 iOS 程序都是 App 沙箱裡的一個 Linux 程序，內核狀態透過共享記憶體
  共用。
- **Metal 跑在你的 GPU 上。** 在支援的 GPU 上，Metal 經
  [reims-vgpu](https://github.com/steelbrain/reims-vgpu) 和 `metal2vulkan` 翻譯成 Vulkan，
  不能時回退到 CPU 繪圖。
- **硬件是"描述"出來的，不是模擬的。** 螢幕、觸控、音量鍵、揚聲器和運動感測器
  （加速度計、陀螺儀、磁力計，連同裝置運動與手機朝向，所以螢幕會跟著轉）都作為 iOS
  自己的裝置直接暴露給它。

技術細節見 [docs/architecture.md](docs/architecture.md) 與
[gpu/README.md](gpu/README.md)。

## 要求

App 內的設定嚮導會自動檢查你的裝置。目前的機型與 GPU 相容情況見
[KNOWN-ISSUES.md](KNOWN-ISSUES.md)。

| 項目 | 要求 |
| --- | --- |
| **處理器** | arm64，且支援 LSE 原子指令 |
| **內核** | Linux 4.19 或更新，且不帶指標認證（PAC）。如果帶 PAC，則需要 Linux 5.13 或更新，或者是把 PAC 密鑰控制回移到內核的版本（例如 Android 5.10 GKI） |
| **記憶體** | iOS 要 6 GB，建議 8 GB。4 GB 為實驗性支援，機型有記憶體擴充功能的請開啟 |
| **可用儲存** | 50 GB（用手機本地的 IPSW 檔案時更少） |
| **GPU** | 可選。Vulkan 硬件渲染需要 Android 11 或更新、以及支援的 GPU；否則 iOS 用 CPU 繪圖 |
| **固件** | iPhone 14 用的 iOS 27.2.1，在準備過程中從 Apple 的伺服器下載（屬 Apple 的軟件，按 Apple 的許可協議使用，是否遵守由你負責） |

## 上手

1. 從 [Releases](https://github.com/tiann/iDroid/releases/latest) 下載最新的
   `iDroid-*.apk`，安裝並打開。每次改動都會自動構建、但沒測試過的最新程式碼版本在
   [beta](https://github.com/tiann/iDroid/releases/tag/beta) 預發佈裡；在
   **設定 → Beta 版本** 中打開，就能在 App 裡收到這些版本。
2. 跟著首次執行嚮導走：
   - **檢查裝置：** 檢查處理器、內核、記憶體、存儲和 GPU。
   - **允許程序：** 解除 Android 對子程序（"幽靈程序"）的數量限制（Android 13 及以上在
     開發者選項裡，Android 12 用 ADB），並允許後台執行。
   - **獲取固件：** 從 Apple 的伺服器下載所需固件（約 11 GB，可續傳），也可以直接選手機
     上已有的 IPSW 檔案。
   - **準備：** 在手機上解包並準備固件（約兩分鐘）。
3. **啟動 iOS。** 首次啟動會在 Apple 標誌停留幾分鐘，就像給一台剛恢復的 iPhone 做設定。
   以後啟動不到一分鐘，直接進主畫面（沒有鎖屏，側邊鍵也不會鎖屏）。

### 在 Docker 裡執行

也可以在 arm64 的 Linux 主機（Linux 5.13+）或 Apple Silicon 的 Mac 上跑（用 OrbStack、
Docker Desktop 或 Colima），要求能分給 Docker 至少 8 GB 記憶體（macOS 上要給 Docker 虛擬
機分配至少 8 GB）和大約 40 GB 空閒磁盤：

```sh
docker run --rm -it \
  --platform linux/arm64 \
  --security-opt seccomp=unconfined \
  -p 127.0.0.1:8080:8080 \
  -v idroid-data:/data \
  ghcr.io/tiann/idroid:latest
```

映象裡不含任何 Apple 固件：首次啟動時它會從 Apple 的伺服器把所需的 iOS 固件（約 11 GB）
下到 `idroid-data` 卷裡並準備好 rootfs，之後再啟動就複用這個卷。啟動完成後打開
http://127.0.0.1:8080 就是網頁版互動介面。想本地構建或掛載可選客體元件，見
[Dockerfile](Dockerfile) 與 [docker-compose.yml](docker-compose.yml)。

### 排錯與報 bug

開 issue 之前先讀 [KNOWN-ISSUES.md](KNOWN-ISSUES.md)。要附日誌的話，在問題發生後馬上
長按 iDroid 圖標 → **設定** → **分享日誌**（別先重開 App，每次啟動都會覆蓋日誌），把 ZIP
附到 [bug report](https://github.com/tiann/iDroid/issues/new/choose) 裡。

## 文件

想自己從源碼編譯、研究它怎麼工作，或者参与貢獻？

| 文件 | 內容 |
| --- | --- |
| [docs/building.md](docs/building.md) | 從源碼編譯、從電腦部署、在電腦側準備固件 |
| [docs/development.md](docs/development.md) | 跑測試、`ikernel` 的參數、遠端面板與音訊工具、除錯 |
| [docs/architecture.md](docs/architecture.md) | 系統內部結構、Android App 細節、主機鏈路、倉庫結構 |
| [gpu/README.md](gpu/README.md) | 硬件渲染、GPU 構建、測試、幀率基準 |
| [docs/gpu/README.md](docs/gpu/README.md) | GPU 工程筆記與驅動變通做法 |
| [KNOWN-ISSUES.md](KNOWN-ISSUES.md) | 已知問題、機型要求、GPU 支援情況 |
| [CONTRIBUTING.md](CONTRIBUTING.md) | 許可規則、DCO 簽署、淨室實現政策 |

## 法律

iDroid 是一個獨立項目，與 Apple、Google 無隸屬關係，也未獲其背書。iOS 與 iPhone 是
Apple Inc. 的商標；Android 是 Google LLC 的商標。

本倉庫不含任何固件，也不含 Apple 的程式碼。`kernel/gen/` 裡是從 Apple 開源的 XNU 表格中
取來的系統呼叫名與 MIG 例程名；`gpu/bundle/compat/` 按那些源碼的寫法聲明了少量呼叫與
結構體，並為連絡點出一個固件 IOGPU framework 的類名。

App 圖標和開機畫面裡的 Android 機器人，取自 Google 創作並分享的作品，按
[Creative Commons 3.0 署名許可](https://creativecommons.org/licenses/by/3.0/)的條款使用，
可能經過修改。蘋果圖案是本項目自己畫的。

## 許可

Copyright (C) 2026 the iDroid authors（git 歷史中每個提交的作者）。

iDroid 是自由軟件：你可以按自由軟件基金會發佈的 GNU 通用公共許可證第 3 版，或（由你
選擇）任何更新版本，分發和/或修改它（[LICENSE](LICENSE)）。分發它是希望它有用，但不提供
任何擔保，也不保証適銷性或適用於特定用途。每個源檔案的第一行都寫著自己的許可證
（`SPDX-License-Identifier`）。

按 GPL 第 7(e) 節的允許，本許可證不授予「iDroid」這個名稱和本項目圖案的任何商標權：
修改過的版本要換自己的名字和圖標（[TRADEMARKS.md](TRADEMARKS.md)）。

倉庫裡和 App 裡別人的作品仍按各自的許可證：

- `gpu/patches/` 是對 `reims-vgpu` 與 `metal2vulkan` 的改動，版權屬其作者，按 GNU GPL
  （第 2 版或更新）或 LGPL（第 3 版或更新）授權；這些補丁，以及 bundle 構建用到的
  `gpu/bundle/compat/`，都帶該許可證（`GPL-2.0-or-later OR LGPL-3.0-or-later`）。App 裡帶
  的是按 `gpu/sources.lock` 釘住的提交、加上這些補丁構建出來的兩個庫。
- `tools/fwprep/aea/` 是 blacktop 的作品，MIT 許可
  （[其 LICENSE](tools/fwprep/aea/LICENSE)）。

貢獻按所改檔案的許可證授權，並按開發者原創聲明（DCO）簽署：
[CONTRIBUTING.md](CONTRIBUTING.md)。
