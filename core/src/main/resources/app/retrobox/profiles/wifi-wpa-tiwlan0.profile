# Wi-Fi 介面 tiwlan0（HTC TI 晶片世代，Tattoo 1.6）：framework
# libhardware_legacy 連 /dev/socket/wpa_tiwlan0（diag 20261227-1541：
# Unable to open connection to supplicant on "tiwlan0"），DHCP 走
# dhcpcd（Donut 通用名，diag 20261227-1600 framework 送
# ctl.start=dhcpcd）／dhcpcd_tiwlan0／iprenew_tiwlan0。照 wifi-wpa-wlan0 形狀，
# 版本檔在 include wifi-wpa-eth0 之後再 include 本片段蓋掉 socket。
[wifi]
socket = wpa_tiwlan0
init += <<END

service dhcpcd /system/bin/sh /system/etc/rb-dhcp.sh tiwlan0
    disabled
    oneshot

service dhcpcd_tiwlan0 /system/bin/sh /system/etc/rb-dhcp.sh tiwlan0
    disabled
    oneshot

service iprenew_tiwlan0 /system/bin/sh /system/etc/rb-dhcp.sh tiwlan0
    disabled
    oneshot
END
