# Wi-Fi 介面 wlan0（Android 4.2 起）：radiod 扮演的 wpa_supplicant
# 監聽 /dev/socket/wpa_wlan0，DHCP 與 P2P 走 wlan0 形狀的服務。
#
# 4.2 起框架以 wifi.interface=wlan0 連 /dev/socket/wpa_wlan0，並啟動
# dhcpcd_wlan0／iprenew_wlan0／p2p_supplicant；wifi-wpa-eth0 的 eth0
# 形狀（2.3 Nexus S 世代）對不上，startSupplicant 等不到 socket 就失敗。
# 4.2–4.4 先在版本檔裡複製這一段形狀，5.x–8.0 沿用同一套介面名，
# 卻一直 include eth0 片段，Wi-Fi 在那些版本上從未真正連上：
# radiod 監聽 wpa_eth0，框架連 wpa_wlan0，兩邊永遠碰不到面。
# 版本檔在 include wifi-wpa-eth0 之後再 include 本片段，
# [wifi] 的 socket 與 init 會在此蓋掉／接續 eth0 片段的值。

[wifi]
socket = wpa_wlan0
init += <<END

service dhcpcd_wlan0 /system/bin/sh /system/etc/rb-dhcp.sh wlan0
    disabled
    oneshot

service iprenew_wlan0 /system/bin/sh /system/etc/rb-dhcp.sh wlan0
    disabled
    oneshot

service p2p_supplicant /system/bin/sh /system/etc/rb-supplicant.sh
    disabled
    oneshot

# 4.2 起框架 p2pSupported 時只啟 p2p_supplicant、從不啟
# wpa_supplicant，閘門觸發要跟著這個服務名走。
on property:init.svc.p2p_supplicant=running
    write /dev/rb/wpa 1

on property:init.svc.p2p_supplicant=stopped
    write /dev/rb/wpa 0
END
