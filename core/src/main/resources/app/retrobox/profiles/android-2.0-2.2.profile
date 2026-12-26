# Android 2.0–2.2（Eclair、Froyo，API 5–8）
include common
include wifi-wpa-eth0
include telephony
include bluetooth-bluez
include dalvik-heap

[profile]
tested = true
name = Eclair／Froyo
sdk = 5-8

[display]
width = 480
height = 800
density = 240

[telephony]
ril = 3

[system]
# 軟體 GL 只有 1.x，「所有應用程式」改用 APK 內建的 2D 版面。
launcher-2d = true
