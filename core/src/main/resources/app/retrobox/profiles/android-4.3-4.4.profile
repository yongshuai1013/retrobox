# Android 4.3–4.4（Jelly Bean、KitKat，API 18–20）
# 4.2 起藍牙換成 Bluedroid（不走 BlueZ／D-Bus），走 HCI socket 代答。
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

[profile]
tested = true
name = Jelly Bean／KitKat
sdk = 18-20

[telephony]
ril = 7

# Wi-Fi 介面形狀（wpa_wlan0／dhcpcd_wlan0）見 wifi-wpa-wlan0 片段。
