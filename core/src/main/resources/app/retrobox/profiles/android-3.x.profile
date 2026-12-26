# Android 3.0–3.2（Honeycomb，API 11–13）：平板專用，要用大螢幕開機。
include common
include wifi-wpa-eth0
include telephony
include bluetooth-bluez
include dalvik-heap

[profile]
tested = true
name = Honeycomb
sdk = 11-13

[display]
width = 1280
height = 800
density = 160
# 平板版面：不照韌體的密度推算尺寸。
fixed-size = true
gpu = true

[telephony]
ril = 5
# 測試 SIM 用 000/00。框架只在 MCC、MNC 不為 0 時更改系統組態（MccTable），
# 用 001/01 時首次開機會在 SIM 載入後重建正在啟動的 Launcher，使它當掉一次。
plmn = 00000
