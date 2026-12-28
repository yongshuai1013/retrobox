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
- 本地修改只有一格：`MainActivity.copyBuzzBee()` 讓 BuzzBee.ipa 變成可選
  （它要用 Apple 的 ld 建，Linux CI 建不出來；沒有它 iOS 6 主畫面照常，
  只是少一支內建遊戲）。其餘與上游逐檔一致，方便日後同步。
- 建置：CI 的 `portquarry/build-android.sh` 用 Rust `aarch64-linux-android`
  建 `libportquarry_mobile.so`，OpenAL Soft 由上游腳本建 `libopenal.so`
  （原始碼 tar 與 notices 進 APK assets，LGPL 要求）。
- 韌體不包進 APK：匯入自備 iPhone 4 iOS 6.0 IPSW（約 930 MB，
  解包需約 3.2 GB），存在 RetroBox 的
  filesDir 下（`firmware-<uuid>`、`Documents/`、`ios6-data/`），與 Android
  客體的 `g`、`g2`… 不撞名。一次一台 iOS 客體。
- 授權：Apache-2.0，見 `LICENSE` 與 APK assets 內的
  `PORTQUARRY-LICENSE.txt`／`PORTQUARRY-THIRD-PARTY-NOTICES.txt`。
