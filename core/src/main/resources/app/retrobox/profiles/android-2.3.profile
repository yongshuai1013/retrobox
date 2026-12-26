# Android 2.3（Gingerbread，API 9–10）
include common
include wifi-wpa-eth0
include telephony
include bluetooth-bluez
include dalvik-heap

[profile]
tested = true
name = Gingerbread
sdk = 9-10

[display]
width = 480
height = 800
density = 240
gpu = true

[telephony]
ril = 3

[system]
launcher-2d = true
# 動態桌布持續用軟體算圖很耗電，預設改成靜態桌布（仍可自行更換）。
static-wallpaper = true
