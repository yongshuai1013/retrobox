# Android 1.6（Donut，API 4）
include common
# 1.6 原本沒 include wifi 片段：wifi.mode=none、沒有 wpa_supplicant
# 服務，開 Wi-Fi 直接 Failed to load Wi-Fi driver／Unable to start
# Wi-Fi（diag 20261227-1309）。照 2.3 的 eth0 形狀接 radiod。
include wifi-wpa-eth0
include telephony
# 1.1 StatusBarPolicy 對 null 藍牙服務不做檢查、建構子 NPE，電池圖標
# 停在問號（diag 20261227-1128）：照 2.3 形狀啟藍牙服務。
include bluetooth-bluez

[profile]
tested = true
name = 1.6（Donut）
sdk = 4

[display]
# 1.x 只支援 HVGA。
width = 320
height = 480
density = 160

[telephony]
ril = 3
