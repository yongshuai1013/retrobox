# 啟動設定檔格式（`*.profile`）

每個 Android 版本怎麼開機，都寫在這個資料夾裡；程式碼不寫任何版本判斷。

## 檔案分工

| 檔案 | 內容 |
|---|---|
| `common.profile` | 所有版本共用 |
| `wifi-wpa-eth0.profile` | Wi-Fi：wpa_supplicant ＋ dhcpcd（eth0） |
| `wifi-wpa-wlan0.profile` | Wi-Fi 介面 wlan0（4.2 起）：在 eth0 片段之後 include，蓋掉 socket 名稱並補 dhcpcd_wlan0 等服務 |
| `telephony.profile` | 行動網路：radiod 扮演 rild、測試 SIM 與 APN |
| `bluetooth-bluez.profile` | 藍牙：BlueZ（4.1 以前） |
| `bluetooth-bluedroid.profile` | 藍牙：Bluedroid（4.2 起，引擎假 HCI 控制器代答） |
| `dalvik-heap.profile` | Dalvik／ART 堆大小預設值（2.0 起） |
| `external-storage.profile` | `EXTERNAL_STORAGE` 環境變數（4.2 起 framework 直接讀它） |
| `external-storage-vold.profile` | `/fstab.<ro.hardware>`：vold 的磁碟區清單（4.3–5.x） |
| `external-storage-vold-noemu.profile` | 同上，但外接卡不包成模擬儲存（`noemulatedsd`，6.0 起） |
| `android-*.profile` | 各版本：`include` 上面的片段，只寫不同的地方 |
| `<vendor>-android-*.profile` | 廠商×版本分檔：先 `include` 對應版本檔，再寫該廠該版差異；`[profile] vendor`＋`sdk` 挑檔，挑不到退回版本檔，不硬套別家修補 |

新增版本：寫一個 `android-X.profile`，再把檔名加進 `BootProfiles.VERSIONS`。新增廠商版本：寫 `<vendor>-android-X.profile`，檔名加進 `BootProfiles.VENDOR_VERSIONS`。

## 語法

```
# 註解（整行）
include 另一個檔名（不含 .profile）

[區段]
鍵 = 值
鍵 += 再加一個值

鍵 <<END
多行內容（原樣保留，例如 init.rc 或指令稿）
END
```

後面的設定蓋掉前面的；`+=` 則接在後面。所以版本檔先 `include`，再寫自己的值。
打錯區段名稱、缺結束標記、看不懂的行都會直接報錯。

## 區段與鍵

| 區段 | 鍵 | 說明 |
|---|---|---|
| `[profile]` | `name` | 顯示名稱 |
| | `sdk` | API 範圍，例如 `9-10` 或 `16` |
| | `tested` | 實際開機到桌面驗證過（`true`） |
| `[display]` | `width`、`height`、`density` | 韌體沒有宣告 `ro.sf.lcd_density` 時使用 |
| | `fixed-size` | 一律用本設定的尺寸（平板版本），不依韌體密度推算 |
| | `gpu` | 可以開 GPU 加速 |
| | `screen-wait = false` | 不建 `/sys/power/wait_for_fb_{sleep,wake}` 具名管道（4.2 起的 libsuspend 會同步讀 wake，管道會讓開機卡死）；螢幕開關狀態追蹤不受影響，照常讀 events 日誌 |
| `[engine]` | `GUEST_*` | 傳給引擎的環境變數 |
| `[prop]` | 屬性名稱 | 加到 `default.prop` |
| `[system]` | `egl = software` | `egl.cfg` 只用軟體實作 |
| | `keep-hal` | `system/lib/hw` 只留這些開頭的檔案 |
| | `expose-hal` | 只住在 vendor hw 目錄的 HAL 前綴，複製一份進 `system/lib/hw` 讓 libhardware 找得到 |
| | `keystore-software` | 裝自家軟體 keymaster（4.2–4.4）並停用原廠 TEE 變體，避免 keystore exit 1 迴圈 |
| | `delete` | 要刪掉的路徑（相對於客體根目錄） |
| | `launcher-2d` | Launcher2 的 3D 版面換成 2D |
| | `static-wallpaper` | 預設靜態桌布 |
| | `patch` | 韌體修改：`bluetooth-service`（啟用框架的藍牙服務）、`apk-native-libs`（補上系統 APK 漏裝的原生函式庫） |
| `[init]` | `disable` | 要加上 `disabled` 的服務 |
| | `remove` | 要從原廠 rc 拿掉的服務（本設定定義的同名服務會自動拿掉） |
| | `rewrite` | `原指令 => 新指令`，整行相符時替換 |
| | `init` | 寫進 `/init.retrobox.rc` 的內容 |
| `[wifi]` | `mode` | `wpa_supplicant` 或 `none` |
| | `socket` | radiod 監聽的 `/dev/socket/<名稱>` |
| | `init` | Wi-Fi 相關的 init 內容 |
| `[telephony]` | `ril` | RIL 協定版本（2＝Donut 以前、3、5、6、7） |
| | `plmn` | 測試 SIM 的 MCC+MNC（預設 `00101`） |
| | `apn` | 加進 `apns-conf.xml` 的 APN |
| | `init` | 行動網路相關的 init 內容 |
| `[bluetooth]` | `mode` | `bluez`、`bluedroid` 或 `none` |
| | `init` | 藍牙相關的 init 內容 |
| `[files]` | 路徑 | 開機前寫進客體樹的檔案（`system/bin/` 下的會加上執行權限） |

`/init.retrobox.rc` 由 `[init]`、`[wifi]`、`[telephony]`、`[bluetooth]` 的 `init` 依序組成。
原廠的 `init.rc`、`init.*.rc` 與 `system/etc/init/*.rc` 都會套用 `disable`、`remove`、`rewrite`。
