# Android 4.3–4.4（Jelly Bean、KitKat，API 18–20）
# 4.2 起藍牙換成 Bluedroid（不走 BlueZ／D-Bus），不扮演藍牙。
include common
include wifi-wpa-eth0
include telephony
include dalvik-heap
include external-storage
include external-storage-vold

[display]
screen-wait = false

[profile]
tested = true
name = Jelly Bean／KitKat
sdk = 18-20

[telephony]
ril = 7
