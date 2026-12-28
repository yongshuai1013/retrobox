# PortQuarry iOS 6 客體（vendored）

RetroBox 的第二種客體引擎：iPhone 4 原廠 iOS 6.0 userland，由
[PortQuarry](https://github.com/atomsprout/portquarry)（Apache-2.0）的 Rust ARMv7
直譯器＋Darwin 相容層執行，Android 版預設開 JIT。沒有專門入口：匯入韌體時選 `.ipsw` 就交
`dev.portquarry.android.MainActivity` 安裝（上游 Android 宿主原樣接線，
package 名保留是因為 JNI 符號綁它），裝好後客體清單多一張「iPhone 4／iOS 6.0」
卡片，與 Android 客體同列，開機／刪除同形狀。

- 上游版本：commit `3835aa3`（2026-12-28 main，0.9.0 後）。
- vendor 範圍：`cpu/`、`runtime/`、`mobile/` 的 Cargo 檔與 `src/`（＋ runtime 測試
  fixtures）、`android/src` 宿主 Java、`android/build-openal.sh`、`LICENSE`、
  `THIRD-PARTY-NOTICES.txt`。iOS 宿主、網站、範例與測試未帶入。
- 本地修改：`MainActivity.copyBuzzBee()` 讓 BuzzBee.ipa 變成可選
  （它要用 Apple 的 ld 建，Linux CI 建不出來；沒有它 iOS 6 主畫面照常，
  只是少一支內建遊戲）；匯入 `.ipsw` 的 intent 接線；三格假形狀（下）。
  其餘與上游逐檔一致，方便日後同步。
- 介面形狀（永帥定）：iOS 模擬器搬進我們客體窗口，不自創介面。
  上游宿主 Activity 改名抽象基類 `IosGuestHost`，RetroBox 的
  `ScreenActivity` 繼承它：Android／iOS 客體共用同一個窗口、同一條
  下巴列代碼（◁ ○ ☰ ⌕ ⏻ ⋮ ✕，⋮ 在 ✕ 左邊開宿主選單、✕ 離開畫面
  客體留著），沒有手機框／齒輪／圓形 Home，也沒有獨立 iOS Activity
  （manifest 已刪該入口，匯入與卡片開機都進 ScreenActivity）。
  ◁／○ 回主畫面、☰／⋮ 開宿主選單（安裝 APP／匯入檔案／設定，
  同 Android 客體形狀）、⌕ 右滑進 Spotlight、⏻ 睡眠／喚醒客體畫面。
  清單卡片也照 Android 客體：執行中顯示畫面／關機、更多有客體設定
  （備份／還原／壓回 IPSW）／重新匯入／刪除；
  ✕ 回清單客體留著。簡訊模擬 iOS 引擎無注入路徑，不假裝。開機不用上游 P 圖標（`boot_logo.png` 已刪），蘋果圖示用映像
  自己的：匯入時從 IPSW 的 `applelogo@2x.s5l8930x.img3` 解出原圖
  （132×164、offset 1/−72）存 `.retrobox-boot-logo`，舊匯入則讀根
  檔案系統 ProgressUI 的 `apple-logo@2x~iphone.png`；黑底、原廠大小
  與位置淡入、第一幀淡出進鎖屏，不放大、無進度條、不手畫。
- 三格假形狀（同 Android 客體哲學，假形狀夠用、不做真掃描真配對）：
  宿主不設總開關，狀態跟客體內部 Settings 的開關走——客體裡開什麼
  顯示什麼、關什麼消失什麼。Wi-Fi 假 AP 名稱 `RetroBox`，客體 Wi-Fi
  開關閘網路；藍牙圖標跟客體 `com.apple.Bluetooth.plist`
  ControllerPowerState（種預設開；客體設定頁的藍牙 daemon 協定未接、
  真配對不做）；飛航跟客體 `com.apple.radios.plist`，開飛航訊號／
  電信商／3G 消失、出飛航圖標、行動流量斷。行動網路假狀態為
  RetroBox 電信商＋滿格，Wi-Fi 關時顯示 3G 且流量走宿主網路；客體
  Cellular Data 開關要 CommCenter daemon 形狀、尚未接，該格先跟飛航走。
- 建置：CI 的 `portquarry/build-android.sh` 用 Rust `aarch64-linux-android`
  建 `libportquarry_mobile.so`，OpenAL Soft 由上游腳本建 `libopenal.so`
  （原始碼 tar 與 notices 進 APK assets，LGPL 要求）。
- 韌體不包進 APK：匯入自備 iPhone 4 iOS 6.0 IPSW（約 930 MB，
  解包需約 3.2 GB），存在 RetroBox 的
  filesDir 下（`firmware-<uuid>`、`Documents/`、`ios6-data/`），與 Android
  客體的 `g`、`g2`… 不撞名。一次一台 iOS 客體。
- 授權：Apache-2.0，見 `LICENSE` 與 APK assets 內的
  `PORTQUARRY-LICENSE.txt`／`PORTQUARRY-THIRD-PARTY-NOTICES.txt`。
