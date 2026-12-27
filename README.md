# RetroBox

在 Android 手機上執行舊版 Android 原廠韌體的 App。可以匯入好幾套系統，也能同時執行。

不是整機模擬器：客體的每個行程都由 QEMU 使用者模式（採用 [SENSES](https://github.com/Istratii-tech/Senses) 的修補版）直接執行，沒有客體核心；
核心該做的事（init 的裝置、binder、顯示、輸入、電源、網路、藍牙）由引擎與本專案在宿主端模擬。

## 使用方式

1. 安裝 APK（原始碼包不含 APK，見「建置」；需要 arm64 手機，Android 7.1 以上）。
2. 按「匯入韌體」，直接選原廠映像壓縮檔（例如 Nexus S 的 `soju-grk39f-factory-….tgz`，或裝著它的 `.zip`；Samsung Odin 單 tar 包如 Galaxy S 的 `JVN_JV9_JVQ.tar`／`.tar.md5` 也可，匯入器認 factoryfs.rfs＋zImage，開機修補待真機判）。不必先解壓縮。要再裝一套就按「新增一套系統」。
3. 按那套系統的「開機」。第一次開機要做 dexopt，需要幾分鐘；之後快很多。
4. 畫面下方的按鍵：返回、主畫面、選單、搜尋、電源（長按＝客體的電源選單）、⇄（有兩套以上在執行時，切換到下一套）、離開畫面（客體在背景繼續執行，通知列可以關機）。
5. 客體螢幕關閉時（逾時或按電源鍵）點一下畫面即可喚醒。

系統清單上每套的「更多」：重新命名、重新匯入韌體（保留 SD 卡）、匯出診斷紀錄、刪除。
右上角 ⋮ →「設定」：讓客體連網、GPU 加速、詳細紀錄，以及背景執行限制的說明。

![右上角選單與設定頁](docs/screenshots/app-menu-settings.png)

（在 4.1.2 客體裡跑的 App 測試版畫面；實機上會是較新的 Material 樣式。）

**Android 12 以上**請照設定頁的說明關閉「子程序限制」：系統預設所有 App 合計只能有 32 個子行程，光一套客體就超過了（開兩套更多），不關閉的話系統隨時可能殺掉客體。

出問題時：設定 → 開「詳細紀錄」→ 重新開機 → 重現問題 → 該系統的「更多」→「匯出診斷紀錄」。

## 網路、VPN 與藍牙

| 客體看到的 | 實際上 |
|---|---|
| WiFi | 一個可直接連上、不需密碼的網路，名稱是手機目前的 WiFi（讀不到時顯示「RetroBox」） |
| 行動數據 | 一張測試 SIM（001/01），流量走手機目前的網路；沒有通話和簡訊 |
| VPN | 客體裡的 VPN App 可以建立通道（`VpnService`／TUN 由引擎與 radiod 模擬），其他客體 App 的流量走通道 |
| 藍牙 | 可開關；搜尋和配對交給手機的藍牙做；沒有耳機、傳檔等資料通道。4.1 以前走 BlueZ 代答（radiod 扮演 bluetoothd）；4.2–7.1 走 Bluedroid，`bluetooth` HAL 保留、HCI 由引擎代答。搜尋與配對仍未實測 |

VPN 的限制：只轉送 TCP 和 UDP（不能 ping）；開 VPN 前就建立的連線仍走原本的網路；VPN 沒有下發 DNS 時 DNS 直接走手機網路；
只有 IPv4 全流量通道時 IPv6 不通。需要較新 Android 的 VPN App（v2rayNG、新版 WireGuard、Clash 等）裝不進目前測過的客體。

- 手機沒有網路時客體也會斷網。設定裡的「讓客體連網」可以整個關掉（預設開啟）。
- 客體直接用手機的連線，**沒有隔離**。舊系統多年沒有安全更新，不要在裡面登入重要帳號。
- 2.3 的瀏覽器只支援舊版 TLS，很多 HTTPS 網站會打不開。
- App 要求的權限：網路、網路／WiFi 狀態、藍牙（Android 11 以下另含定位，12 起為「鄰近裝置」）、前景服務、通知。

## GPU 加速

Android 2.3–4.1（API 9–16）的客體用 AOSP 模擬器的 emugl：客體的 EGL／GLES／gralloc 把指令送到主機端渲染器（`librbgl.so`），用手機的 GPU 執行，畫面再讀回給 App。

- 預設開啟，可在設定關閉（下次開機生效）。手機 GPU 缺少需要的擴充時，自動退回軟體繪圖。
- 只在 x86_64 + Mesa llvmpipe 上測過：畫面正確，但**速度提升無法在那個環境量測**，也沒在實機 GPU 上試過。
- 每一幀都要從 GPU 讀回 CPU（`glReadPixels` 再轉 RGB565），高解析度會是瓶頸。
- 2.3 沒有硬體加速的介面繪圖（HWUI），App 畫面仍由 CPU 畫；GPU 主要幫到合成、3D 和遊戲。
- 4.2 起視窗系統改了（fence），目前只用軟體繪圖。

## 多套系統

每套系統是 App 資料夾下的獨立目錄（`files/g`、`files/g2`…），各自有自己的系統、資料、SD 卡、行程、binder、網路程式和渲染器。
客體的抽象命名空間 socket（例如 `@android:debuggerd`）會加上各自的前綴，不會互撞。
同時執行的套數沒有上限，但每套都要幾百 MB 記憶體，請依手機的記憶體衡量。

## 目前驗證到哪裡

「x86_64」指的是在 Linux 上用 `desktop/` 工具、同一套 `core/` 和 x86_64 版引擎測試。

| 項目 | 狀態 |
|---|---|
| SDK 映像 1.1–7.1.1（API 2–19、21–25）：匯入、開機到桌面 | ✅ x86_64、軟體繪圖（見下表） |
| 2.3.6（soju-grk39f）：匯入、開機精靈、鎖屏、主畫面、所有應用程式、設定、關屏／喚醒、繁中與台北時區、瀏覽器（3G）、Wi-Fi、藍牙開啟 | ✅ x86_64 |
| 4.1.2（soju-jzo54k）：匯入、開機精靈、主畫面、瀏覽器 | ✅ x86_64（舊版 `keystore` 因 HAL 被刪而反覆重啟；現已保留 keystore／keymaster／gatekeeper 軟體模組，待實機重驗） |
| VPN（4.1.2）：授權對話框、Intra、OpenVPN for Android 0.7.24 ↔ SoftEther 伺服器 | ✅ x86_64 |
| GPU 加速（2.3.6、4.1.2） | ✅ x86_64 + llvmpipe |
| 兩套系統同時執行：畫面與觸控各自獨立、關掉一套不影響另一套 | ✅ x86_64（兩套 2.3.6） |
| App 介面（系統清單、右上角選單、設定頁） | ⚠️ 只用測試版在 4.1.2 客體裡看過畫面；「更多」、匯入、刪除、從 App 開機都沒有操作過 |
| Android 的 App seccomp 過濾：引擎、binderd、radiod（開機、GPU、連網開網頁） | ✅ x86_64 模擬（8.1 與 14 清單取交集），清單外呼叫 0 次 |
| 藍牙搜尋、配對 | ❌ 未驗證 |
| 手機離線時客體斷網、VPN 下的 IPv6 | ❌ 未驗證 |
| arm64 原生檔 | ⚠️ 編譯通過；引擎、radiod、binderd 只在使用者模式模擬下簡單跑過，渲染器沒跑過 |
| 在真正的 Android 手機上安裝、開機、顯示、觸控 | ❌ **還沒測過**（建置環境沒有手機或模擬器） |
| Android 8.0（API 26，arm64）匯入（Google SDK `sdk_phone_arm64` 映像／原廠映像＋vendor.img） | ⚠️ 程式碼就緒（android-8.0.profile、64 位元 binder 引擎 libqemu64.so、vendor.img 匯入、lib64 路徑修正），**尚未驗證開機到桌面**，見下方說明 |
| Android 8.0（API 26，arm64）在真正的 Android 手機上安裝、開機、顯示、觸控 | ❌ 未驗證（同上，桌面 x86_64 測試結果會陸續補上） |

各版本開機到桌面的實測時間（x86_64、軟體繪圖，同一台 2 核機器；`Displayed …Launcher` 到桌面為止）：

| Android | API | 秒 | Android | API | 秒 |
|---|---|---|---|---|---|
| 1.1 | 2 | 15 | 4.0.4 | 15 | 35 |
| 1.5 | 3 | 20 | 4.1.2 | 16 | 20 |
| 2.0 / 2.0.1 | 5 / 6 | 26 / 20 | 4.2.2 | 17 | 15 |
| 2.1 / 2.2 | 7 / 8 | – / 20 | 4.3.1 | 18 | 15 |
| 2.3.1 / 2.3.3 | 9 / 10 | 20 / – | 4.4.2 | 19 | 25 |
| 3.0 / 3.1 / 3.2 | 11–13 | 30 / 25 / 25 | 5.0.2 | 21 | 15（ART 快取暖機後） |
| 4.0.2 | 14 | 20 | 5.1.1 | 22 | 25 |
| – | – | – | 6.0 | 23 | 25（重驗 34） |
| – | – | – | 7.0 | 24 | 25 |
| – | – | – | 7.1.1 | 25 | 22–37 |

## 已知限制

- 客體架構：32 位元 ARM（Android 1.5–7.1.2，引擎 libqemu.so）與 64 位元 arm64-v8a（Android 8.0，引擎 libqemu64.so）並存，依韌體的 `ro.product.cpu.abi` 自動選引擎；Nexus S 的 2.3.6 和 4.1.2 是唯二實機韌體，其餘版本用 Google 的 SDK 映像測。
- Android 8.0（API 26）之後的版本（8.1+／9+）還沒有對應的啟動設定：8.0 起 SDK 映像改在 `/system/etc/init` 之外多了 vendor 服務定義、vold 與 fs_mgr 的行為也跟著 Treble 調整，逐版往上要逐版驗證，不能只改 sdk 範圍。
- Android 8.0 arm64 目前是「程式碼就緒、未驗證開機」：64 位元 binder 結構（協定版本 8）、`lib64` 路徑、vendor.img 匯入、24 位元組的 input_event、`--binder64` 旗標都已實作，但還沒有在實機或桌面把 8.0 映像開進桌面過。已知的未定點：Google 原廠映像的 SetupWizard 是否認 `ro.setupwizard.mode=DISABLED`、vold 對 `/storage/emulated/legacy` 的 8.0 行為、fs_mgr 對原廠映像自帶 fstab 的取捨（profile 已種下無 verity 的 fstab.retrobox 供第一階段 fs_mgr 使用）、GMS 登入。匯入成功、開機卡住時請開「詳細紀錄」匯出診斷紀錄回報。
- Android 6.0／7.x 的處理（都已在 profiles 裡）：6.0 起 vold 會把外接儲存包成 FUSE（`/system/bin/sdcard`）並等它掛好，引擎沒有 FUSE，改用 `sdcard-stub`（`/system/bin/sdcard` 替身，改寫 `/mnt/runtime/*` 後長睡）；7.0 起 init 要求 `/proc/sys/vm/mmap_rnd_bits` 讀寫成功（引擎給假檔）、`ashmem` 的 fstat 必須是字元裝置（引擎在 fstat 上回答）、服務定義搬到 `/system/etc/init/*.rc` 而 `/init.rc` 沒有 import 它（profile 補一行）；7.1 還要把 `<系統家>/owners` 當成引擎自己的檔案藏起來，並用 `ro.setupwizard.mode=DISABLED` 跳過 Google 版映像的設定精靈。
- 7.x（特別是 7.1.1 的 Google 版映像）很吃記憶體：2 GB 的機器上開到桌面時可用記憶體只剩約 100 MB。
- 沒有聲音、相機、感測器、通話、簡訊；藍牙不能傳資料。
- 沒有 GPU 加速時，3D 由軟體 OpenGL ES 1.0 繪製；依賴 RenderScript 或 GLES 2.0 的內容（2.3 的 3D 應用程式列表、動態桌布、多數遊戲）不能用，所以匯入時改用 2D 列表和靜態桌布。
- 虛擬螢幕解析度依韌體密度決定（Nexus S 為 480×800）。
- 舊核心（沒有 `memfd_create`）與 16 KB 分頁的裝置未測試。

## 專案結構

```
app/            Android App（Kotlin；系統清單、設定、前景服務、畫面、按鍵、匯入、診斷、手機端網路／藍牙橋接）
core/           純 Kotlin：韌體匯入（zip/tgz/Odin tar/稀疏映像/ext4/RFS/ramdisk/zImage）、開機前調整、執行器
desktop/        在 x86_64 Linux 上跑 core 的測試工具（匯入、開機、觸控、截圖）
native/binderd/ 本專案寫的 binder 服務程式
native/radiod/  本專案寫的網路背景程式（wifi/、telephony/、bluetooth/、vpn/；含 lwIP）
native/gl/      GPU 加速：AOSP emugl（客體函式庫）與主機渲染器
engine/         QEMU 修補（senses/ 為 SENSES 原始碼副本，rb/ 為本專案的補充）與交叉編譯腳本
docs/           截圖
```

## 建置

需要 x86_64 Linux、JDK 17 以上、Gradle 8.14、Android SDK（platform 35、build-tools 36.0.0）、Android NDK r27c。
原始碼包不含任何編譯好的檔案，第 1、2 步一定要做。

```sh
# 1. 引擎（libqemu.so：32 位元客體、libqemu64.so：arm64 客體如 Android 8.0、
#    libbinderd.so、libradiod.so）。GUESTS="arm" 或 "aarch64" 可只要一邊。
#    不需要 root；需要允許非特權 user namespace、curl、patch、網路
engine/build-native.sh

# 2. GPU 函式庫（app/src/main/assets/rbgl/）與主機渲染器（librbgl.so）
ANDROID_NDK=/path/to/android-ndk-r27c native/gl/build-gl.sh

# 2b. 原生模式執行器（可選，librbself.so）：arm64 客體在 arm64 手機原生執行，
#     不經 QEMU。沒有這支 .so 時，各客體設定頁的原生模式開關會直接報錯。
ANDROID_NDK=/path/to/android-ndk-r27c native/runner/build.sh

# 3. APK（本專案沒有附 gradlew，用系統的 gradle）
gradle :app:assembleRelease      # app/build/outputs/apk/release/app-release.apk
```

`app/testkey.p12` 是測試用簽章金鑰（密碼 `retrobox`），讓更新時不必解除安裝、不會弄丟已匯入的系統。
公開散布前請換成自己的私鑰。

### 桌面測試工具

```sh
ARCHS=x86_64 engine/build-native.sh   # 產物在 /var/tmp/rb-build/out-x86_64/
gradle :desktop:installDist
D=desktop/build/install/desktop/bin/desktop
$D import factory.tgz /tmp/rb
$D run /tmp/rb <qemu-arm> <binderd> [radiod]   # 8.0 arm64 映像改傳 <qemu-aarch64>(桌面版在 $WORK/out-x86_64/)
# 之後輸入 tap/swipe/key/shot/diag/host/quit
```

給了 `radiod` 時客體一開始是離線的，輸入 `host net online=1 dns=8.8.8.8` 連上。
其他 `host` 訊息格式見 `native/radiod/main.cpp` 開頭。
環境變數 `RB_GPU=<渲染器>:<客體函式庫資料夾>` 開啟 GPU 加速（渲染器需在有 EGL 的 x86_64 環境編譯）。

## 授權

- `engine/`（QEMU 8.2.4 的 SENSES 修補與原始檔、本專案補充）：GPL-2.0，見 `engine/senses/COPYING` 與 `engine/senses/NOTICE`。
- `native/binderd/`、`native/radiod/`：GPL-2.0-or-later；`native/radiod/lwip/` 為 lwIP（BSD，見其中的 `COPYING`）。
- `native/gl/`：Apache-2.0（含修改過的 AOSP emugl），見 `native/gl/NOTICE`。
- 如果把 APK 給別人，必須一併提供對應的原始碼（本專案的 `engine/`、`native/` 與建置腳本，加上 QEMU 8.2.4 原始碼）。
- 韌體不包含在本專案裡；使用者自行提供。
