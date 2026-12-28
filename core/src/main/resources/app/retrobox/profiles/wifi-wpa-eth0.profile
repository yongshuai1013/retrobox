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

service wpa_supplicant /system/bin/sh /system/etc/rb-supplicant.sh
    disabled
    oneshot

service dhcpcd_eth0 /system/bin/sh /system/etc/rb-dhcp.sh eth0
    disabled
    oneshot

service iprenew_eth0 /system/bin/sh /system/etc/rb-dhcp.sh eth0
    disabled
    oneshot

on property:init.svc.wpa_supplicant=running
    write /dev/rb/wpa 1

on property:init.svc.wpa_supplicant=stopped
    write /dev/rb/wpa 0
END

[files]
system/etc/rb-supplicant.sh <<END
#!/system/bin/sh
# RetroBox：假 supplicant 本體是 radiod 的 wpa socket，這支服務只是
# 讓 init.svc.<name> 形狀成立的佔位。必須忽略 SIGTERM：4.4 框架
# startSupplicant 先 ctl.stop、10ms 後 ctl.start，再輪詢 init.svc；
# 若佔位 sleep 被 stop 殺掉，輪詢會在 stopped 中間態看到 serial
# 變化就判「supplicant 啟動失敗」（Build 29 開機即啟用 Wi-Fi 時
# 中招，上一場手動開啟時序不同才通）。忽略 TERM 後服務恆 running，
# stopSupplicant 等不到 stopped 會逾時記錄，但下次 start 直接見
# running 成功，radiod socket 本來就常駐，形狀一致。
trap '' TERM
while true; do
    # 子殼隔離：Samsung 的 /system/bin/sleep 是腳本形狀，exec 會失敗；
    # 非互動 sh 遇 simple command exec 失敗會直接退出（diag1005：
    # stub 一被判死 init.svc 就 stopped，radiod 跟著收攤）。父殼留在
    # 迴圈裡重試，服務形狀恆 running。
    # 一律完整路徑：服務 PATH 可能沒有 /system/bin，裸 sleep 會
    # not found 讓迴圈空轉燒 CPU，stub 隨後被判死（diag1205）。
    ( /system/bin/toolbox sleep 3600 ) || ( /system/bin/sleep 3600 ) || ( sleep 3600 )
done
END
system/etc/rb-dhcp.sh <<END
#!/system/bin/sh
# RetroBox：虛擬網卡的位址固定，不需要真的跑 DHCP。
# 服務定義先給介面名（eth0／wlan0），框架 ctl.start 再附加動態參數：
# dhcpcd 是「-f /system/etc/dhcpcd/dhcpcd.conf [-h 主機名] 介面」，
# iprenew 只有「介面」。跳過 -f／-h 與其值，最後一個裸參數就是介面；
# 沒有任何參數時退回 eth0（舊版形狀）。介面名錯了，框架等的
# dhcp.<介面>.result 永遠不會出現，DHCP 就逾時。
# setprop 二進位不一定在（Samsung 2.3 只有 toolbox applet，服務的
# PATH 也可能找不到）——裸呼叫會 not found 被跳過、script 卻繼續
# 跑完，框架等不到 dhcp.<iface>.result 逾時（diag1205：八行
# setprop 全滅、toolbox sleep 照樣跑，Obtaining IP 卡死）。
# 統一走完整路徑備援。
if [ -x /system/bin/setprop ]; then
    setprop() { /system/bin/setprop "$@"; }
else
    setprop() { /system/bin/toolbox setprop "$@"; }
fi
IF=eth0
skip=0
for a in "$@"; do
    if [ "$skip" = 1 ]; then
        skip=0
    elif [ "$a" = "-f" ] || [ "$a" = "-h" ]; then
        skip=1
    else
        case "$a" in
            -*) ;;
            *) IF=$a ;;
        esac
    fi
done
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
# ADP1 1.1 沒有獨立的 /system/bin/sleep（只有 toolbox applet），
# 直接 exec 會失敗讓服務秒死、框架等不到 running 逾時（diag0950）。
# 子殼隔離：sleep 形狀壞掉（Samsung 腳本形狀）時只有子殼死，
# 再退 toolbox sleep 保住 running 視窗。
if [ -x /system/bin/sleep ]; then
    ( /system/bin/sleep 5 ) || /system/bin/toolbox sleep 5
else
    /system/bin/toolbox sleep 5
fi
exit 0
END
