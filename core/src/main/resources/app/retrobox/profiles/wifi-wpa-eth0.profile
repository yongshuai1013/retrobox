# Wi-Fi 啟動方式：wpa_supplicant ＋ dhcpcd，介面名稱 eth0（Nexus S 型）。
# radiod 扮演 wpa_supplicant；DHCP 用指令稿直接填好虛擬網路的位址。

[init]
remove += wpa_supplicant dhcpcd

[wifi]
mode = wpa_supplicant
# 客體的 wpa_ctrl 連到 /dev/socket/wpa_eth0。
socket = wpa_eth0
init <<END
on boot
    mkdir /data/misc/wifi 0770 wifi wifi
    mkdir /data/misc/wifi/sockets 0770 wifi wifi
    mkdir /data/misc/dhcp 0770 dhcp dhcp

service wpa_supplicant /system/bin/sleep 2000000000
    disabled
    oneshot

service dhcpcd_eth0 /system/bin/sh /system/etc/rb-dhcp.sh
    disabled
    oneshot

service iprenew_eth0 /system/bin/sh /system/etc/rb-dhcp.sh
    disabled
    oneshot

on property:init.svc.wpa_supplicant=running
    write /dev/rb/wpa 1

on property:init.svc.wpa_supplicant=stopped
    write /dev/rb/wpa 0
END

[files]
system/etc/rb-dhcp.sh <<END
#!/system/bin/sh
# RetroBox：虛擬網卡的位址固定，不需要真的跑 DHCP。
# 參數是「[-h 主機名] 介面」，介面固定是最後一個。
IF=eth0
for a in "$@"; do IF=$a; done
setprop dhcp.$IF.ipaddress 10.0.2.15
setprop dhcp.$IF.gateway 10.0.2.2
setprop dhcp.$IF.mask 255.255.255.0
setprop dhcp.$IF.dns1 10.0.2.3
setprop dhcp.$IF.dns2 10.0.2.4
setprop dhcp.$IF.server 10.0.2.2
setprop dhcp.$IF.leasetime 86400
setprop dhcp.$IF.result ok
# 框架要先看到服務在執行中；幾秒後結束，下次 ctl.start 才會重寫結果
# （框架啟動前會先清掉 result，服務還在跑的話 init 不會重新啟動它）。
exec /system/bin/sleep 5
END
