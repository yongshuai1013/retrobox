# Android 4.3–4.4（Jelly Bean、KitKat，API 18–20）
# 4.2 起藍牙換成 Bluedroid（不走 BlueZ／D-Bus），HCI 傳輸由引擎假控制器代答。
include common
include wifi-wpa-eth0
include wifi-wpa-wlan0
include telephony
include bluetooth-bluedroid
include dalvik-heap
include external-storage
include external-storage-vold

[display]
screen-wait = false
gpu = true

[system]
# keystore 守護行程的 keymaster 介面是 0.x 世代：裝自家軟體
# keymaster（keystore.retrobox.so）並停用原廠 TEE 變體
# （如 Nexus 4 的 keystore.msm8960.so 開 /dev/qseecom 失敗、
# 守護行程 exit 1 被 init 每 5 秒重拉）。見 KeystoreHal.kt。
keystore-software = true

[profile]
tested = true
name = Jelly Bean／KitKat
sdk = 18-20

[telephony]
ril = 7

# Wi-Fi 介面形狀（wpa_wlan0／dhcpcd_wlan0）見 wifi-wpa-wlan0 片段。

