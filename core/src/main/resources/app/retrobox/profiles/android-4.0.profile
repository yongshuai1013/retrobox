# Android 4.0（Ice Cream Sandwich，API 14–15）
include common
include wifi-wpa-eth0
include telephony
include bluetooth-bluez
include dalvik-heap

[profile]
tested = true
name = Ice Cream Sandwich
sdk = 14-15

[display]
gpu = true

[telephony]
ril = 6

[system]
# SDK 映像把拼音輸入法的 libjni_pinyinime.so 只放在 APK 裡。
patch += apk-native-libs
