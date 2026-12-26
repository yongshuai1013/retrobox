# Android 4.2（Jelly Bean，API 17）
# 4.2 起藍牙換成 Bluedroid（不走 BlueZ／D-Bus），走 HCI socket 代答。
# 4.2 的 vold 仍讀 /etc/vold.fstab（映像自帶），所以不需要 external-storage-vold。
include common
include wifi-wpa-eth0
include telephony
include bluetooth-bluedroid
include dalvik-heap
include external-storage

[display]
screen-wait = false

[profile]
tested = true
name = Jelly Bean
sdk = 17

[telephony]
ril = 7
