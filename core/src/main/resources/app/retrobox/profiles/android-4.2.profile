# Android 4.2（Jelly Bean，API 17）
# 4.2 起藍牙換成 Bluedroid（不走 BlueZ／D-Bus），走 HCI socket 代答。
# 4.2 的 vold 仍讀 /etc/vold.fstab（映像自帶），所以不需要 external-storage-vold。
include common
include wifi-wpa-eth0
include wifi-wpa-wlan0
include telephony
include bluetooth-bluedroid
include dalvik-heap
include external-storage

[display]
screen-wait = false

[system]
# 同 4.3–4.4：keymaster 0.x 世代，裝自家軟體 keymaster 並
# 停用原廠 TEE 變體，避免 keystore 守護行程 exit 1 迴圈。
keystore-software = true

[profile]
tested = true
name = Jelly Bean
sdk = 17

[telephony]
ril = 7

# Wi-Fi 介面形狀（wpa_wlan0／dhcpcd_wlan0）見 wifi-wpa-wlan0 片段。
