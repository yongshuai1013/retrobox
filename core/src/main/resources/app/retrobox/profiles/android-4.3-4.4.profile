# Android 4.3–4.4（Jelly Bean、KitKat，API 18–20）
# 4.2 起藍牙換成 Bluedroid（不走 BlueZ／D-Bus），走 HCI socket 代答。
include common
include wifi-wpa-eth0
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

[wifi]
# 4.2 起框架以 wifi.interface=wlan0 連 /dev/socket/wpa_wlan0，並啟動
# dhcpcd_wlan0／iprenew_wlan0／p2p_supplicant；wifi-wpa-eth0 的 eth0
# 形狀（2.3 Nexus S）對不上，startSupplicant 等不到 socket 就失敗。
socket = wpa_wlan0
init += <<END

service dhcpcd_wlan0 /system/bin/sh /system/etc/rb-dhcp.sh wlan0
    disabled
    oneshot

service iprenew_wlan0 /system/bin/sh /system/etc/rb-dhcp.sh wlan0
    disabled
    oneshot

service p2p_supplicant /system/bin/sleep 2000000000
    disabled
    oneshot
END
