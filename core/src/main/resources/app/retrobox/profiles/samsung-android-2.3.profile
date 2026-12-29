# Samsung × Android 2.3（Galaxy S 世代）廠商版本檔。
# 基礎形狀照 android-2.3，本檔只寫 Samsung 2.3 差異；
# Knox/TIMA 等 Samsung 專屬修補往後進本檔，不進共用版本檔。
include android-2.3

[profile]
vendor = samsung
name = Samsung 2.3（Gingerbread）
sdk = 9-10

[init]
# Galaxy S 的 tvout 服務定義在 init.herring.rc，ro.hardware=retrobox
# 時 init 不 import 它，SurfaceFlinger readyToRun 無限等 tvout 服務
# （diag 20261227-1700：Waiting for service tvout 反覆刷、卡開機中）。
# 照原廠形狀補定義（service tvout /system/bin/tvoutserver、user system、
# group graphics）；同名原廠定義會被 definedServices 自動移除，不重複。
init += <<END

service tvout /system/bin/tvoutserver
    user system
    group graphics

# Galaxy S 把 settings.db 與 packages.xml 放在 dbdata 分區
# （/dbdata/databases/com.android.providers.settings/settings.db、
# /dbdata/system/packages.xml）。Odin 匯入沒有 dbdata 映像，目錄
# 不存在時 ConnectivityService 讀 Settings 直接 FATAL、zygote
# 重拉、動畫循環（diag 20261227-1728，與 AE-Plus #309 同一面牆）。
# 開機前由 [files] 種目錄樹，init 再 mkdir/chmod。權限開滿 0777：
# 宿主種子 chmod 0777 後 init 的 mkdir 0770/0771 會把權限收回去
# （diag 20261227-1804 目錄在、settings.db 生不出來）；真正的
# 根因另在引擎寫入根清單缺 /dbdata（rb patch 0008），兩格同修。
on boot
    mkdir /dbdata 0777 system system
    mkdir /dbdata/databases 0777 system system
    mkdir /dbdata/databases/com.android.providers.settings 0777 system system
    mkdir /dbdata/system 0777 system system
    chmod 0777 /dbdata
    chmod 0777 /dbdata/databases
    chmod 0777 /dbdata/databases/com.android.providers.settings
    chmod 0777 /dbdata/system
END

[files]
dbdata/databases/com.android.providers.settings/.keep <<END
seeded by RetroBox: Samsung dbdata settings directory
END
dbdata/system/.keep <<END
seeded by RetroBox: Samsung dbdata system directory
END

[engine]
# Galaxy S Wi-Fi 模組名是 dhd（bcm4329/dhd.ko），Samsung
# libhardware_legacy 載驅動後在 /proc/modules 找 dhd；宿主掃描
# 只看 system/lib/modules，Samsung 模組在 ramdisk /lib/modules
# 掃不到退回 bcm4329，framework 找 dhd 不到判 Failed to load
# Wi-Fi driver（永帥 2026-12-27 目視 Wi-Fi 無法打開）。
GUEST_WIFI_MODULE = dhd
# Samsung 2.3 的 wifi_stop_supplicant 等不到 supplicant 真停就
# exit abnormally、WifiStateTracker 卡 ERROR（diag2145：使用者
# 在設定裡碰 Wi-Fi 後觸發 releaseWifiDirect→stop，引擎把
# ctl.stop 改寫成不存在的服務名、stub 永遠 running，最後
# 「Wi-Fi 已開啟但錯誤」）。放行真 stop：佔位 stub 本就不 trap
# TERM，ctl.stop 能真停（init.svc=stopped），ctl.start 再起
# （同 HTC 1.6 的 GUEST_SUPPLICANT_STOP_REAL）。
GUEST_SUPPLICANT_STOP_REAL = 1

[wifi]
# macloader 是 Samsung 原廠 oneshot（定義可能在 herring rc，
# ro.hardware=retrobox 不 import 就不存在）；dhcpcd 通用名同理，
# 共用檔只重定義 dhcpcd_eth0。兩支都補，disabled 佔位惰性，
# 同名原廠定義自動移除不重複。
init += <<END

service macloader /system/bin/sh /system/etc/rb-macloader.sh
    disabled
    oneshot

service dhcpcd /system/bin/sh /system/etc/rb-dhcp.sh eth0
    disabled
    oneshot
END

[bluetooth]
# radiod 連客體真 dbus-daemon 的 /dev/socket/dbus 註冊 org.bluez；
# dbus 服務若定義在 herring rc 就整格斷。照 AOSP 形狀補定義。
# btld 同理：原廠定義在 init.herring.rc（ro.hardware=retrobox 不
# import），Samsung bluedroid 先 setprop soft_onoff=1 起 btld、
# 等它 running 才往下走；定義不存在就 btld timeout 20/20、
# bluetoothd 永遠沒起、org.bluez 無人註冊刷屏（diag
# 20261227-2046）。補 sleep stub＋原廠 soft_onoff 觸發器，
# btld running 同步寫 /dev/rb/bt 1 讓 radiod 註冊 org.bluez
# （真 bluetoothd 配假 HCI 不盲做，假 bluez 形狀照舊）。
init += <<END

on boot
    start dbus

service dbus /system/bin/dbus-daemon --system --nofork
    socket dbus stream 660 bluetooth bluetooth
    user bluetooth
    group bluetooth net_bt_admin

service btld /system/bin/sh /system/etc/rb-bt-stub.sh
    user root
    group bluetooth net_bt_admin
    disabled
    oneshot

on property:service.brcm.bt.soft_onoff=1
    start btld

on property:service.brcm.bt.soft_onoff=0
    stop btld

on property:init.svc.btld=running
    write /dev/rb/bt 1

on property:init.svc.btld=stopped
    write /dev/rb/bt 0
END

[telephony]
# Samsung 資料介面原廠 pdp0，radiod 回 rmnet0；net.pdp0.* 一併種，
# framework 硬認 pdp0 時路由/DNS 也對得上。
init += <<END

on boot
    setprop net.pdp0.gw 10.0.2.2
    setprop net.pdp0.dns1 10.0.2.3
    setprop net.pdp0.dns2 10.0.2.4

# 行動數據 watchdog（見 rb-mdwatch.sh）：Wi-Fi 成為預設網路後
# Samsung 路徑會把 default APN disable 掉（diag2145）。
service rbmdwatch /system/bin/sh /system/etc/rb-mdwatch.sh
    disabled

on boot
    start rbmdwatch
END

[prop]
mobiledata.interfaces = pdp0,rmnet0,eth0,gprs,ppp0

[files]
system/etc/rb-macloader.sh <<END
#!/system/bin/sh
mkdir -p /data/wifi /efs/wifi
# 同 rb-dhcp.sh：setprop 二進位缺失時裸呼叫會被跳過（diag1205）。
if [ -x /system/bin/setprop ]; then
    setprop() { /system/bin/setprop "$@"; }
else
    setprop() { /system/bin/toolbox setprop "$@"; }
fi
setprop wlan.driver.status ok
exec /system/bin/sleep 2
END
system/etc/rb-supplicant.sh <<END
#!/system/bin/sh
# S II（GT-I9100）sh 跑共用版 trap+while+子殼形狀 34ms SIGSEGV
# （diag 1849，wpa_supplicant 秒死→Wi-Fi Error）；trap 已多餘：
# 引擎把 ctl.stop=wpa_supplicant 改寫成不存在的服務名，stop 送
# 不到 stub。改一行 exec toolbox sleep 保 running 形狀。
exec /system/bin/toolbox sleep 3600
END
system/etc/rb-bt-stub.sh <<END
#!/system/bin/sh
# 同 rb-supplicant.sh：共用版 trap+子殼形狀在 S II sh 秒崩
# （diag 1849 btld signal 11）。exec sleep 後 soft_onoff=0 的
# stop 以 TERM 殺掉 sleep→stopped→寫 /dev/rb/bt 0，正是原廠形狀。
exec /system/bin/toolbox sleep 3600
END
system/etc/rb-mdwatch.sh <<END
#!/system/bin/sh
# Samsung 2.3 行動數據 watchdog（diag2145/2220/2239/2347/0134/1025）：Wi-Fi
# 成為預設網路後，Samsung 的 MDST 路徑把 default APN disable
# 掉（[GsmMultiDCT] EVENT_APN_ENABLE_REQUEST 0, 0 → dataDisabled
# teardown），之後 trySetupData 永遠 isDataAllowed=false。
# Settings.Secure.MOBILE_DATA 仍是 1，ConnectivityService 見設定
# 值沒變就返回——直接 setMobileDataEnabled(1) 無效，必須 0→1
# 強制 MDST .reconnect() → enableApnType("default")。
# 交易碼：connectivity 14=setMobileDataEnabled（AOSP 順序，
# diag2145 shim 以 code 13/24 雙錨點驗證 Samsung 同序）。
# v6 教訓（diag1025）：v5 的 while-read+case 解析在裝置上
# 證實正確（mdw-<s>-<f> 與 SUCCESS/disable 週期對齊），但
# [ "$s" = 0 ] 判斷從未觸發 toggle（s=0 事件當輪即寫出、
# 下一行 if 卻不進）——Samsung sh 的 [ = ] 字串比較同樣
# 不可信。v6 判斷全改 case（裝置已證實可用），不再使用 [ ]。
# v5 教訓（diag0134）：v4 的純 shell 在 host dash/busybox 都
# 正常，裝置上 loop 有跑（dumpsys 36 次）但 poll<=3 的事件與
# toggle 從未觸發——Samsung sh 對 $()/$(( ))/${}/整數測試
# 的行為與標準 ash 不同（且裝置上沒有其他腳本用得到這些）。
# v5 全面避開：不使用 $()、$(( ))、參數展開 trimming、整數
# 比較與函式解析；dumpsys/netcfg 輸出寫暫存檔，main shell
# 以 while-read + case 逐行解析（rb-inet/rb-dhcp 已驗證的
# 形狀），service call 背景跑加 kill 逾時（同 rb-inet）。
# 事件：每輪無條件 echo 到 /dev/rb/mdw-<s>-<f>（同檔覆寫仍
# 觸發 radiod inotify，檔名進 run/radiod.log），toggle 時另
# 寫 mdw-tgl-<s>-<f>。registry mDataConnectionState 為權威，
# netcfg 只在 registry 讀不到（9）時當 fallback。
SVC=/system/bin/service
DUMPSYS=/system/bin/dumpsys
TOOLBOX=/system/bin/toolbox
LOGF=/data/local/rbmdwatch.log
REGF=/data/local/.rbreg
NETF=/data/local/.rbnet
sl() { $TOOLBOX sleep "$1" 2>/dev/null || /system/bin/sleep "$1"; }
setmobile() {
    $SVC call connectivity 14 i32 "$1" >/dev/null 2>&1 &
    p=$!
    sl 3
    kill $p 2>/dev/null
}
mkdir -p /data/local 2>/dev/null
echo "rbmdwatch: start v5" >> "$LOGF" 2>/dev/null
echo 1 > /dev/rb/mdw-start 2>/dev/null
sl 15
while true; do
    sl 5
    $DUMPSYS telephony.registry > "$REGF" 2>/dev/null
    s=9
    while read line; do
        case "$line" in
            *DataConnectionState*)
                case "$line" in
                    *0*) s=0 ;;
                    *1*) s=1 ;;
                    *2*) s=2 ;;
                    *3*) s=3 ;;
                esac
                ;;
        esac
    done < "$REGF"
    $TOOLBOX netcfg > "$NETF" 2>/dev/null
    f=9
    rmseen=0
    while read line; do
        case "$line" in
            rmnet0*)
                rmseen=1
                case "$line" in
                    *" UP "*"0.0.0.0"*) f=0 ;;
                    *" UP "*) f=2 ;;
                    *) f=0 ;;
                esac
                ;;
            pdp0*)
                case "$rmseen" in
                    0)
                        case "$line" in
                            *" UP "*"0.0.0.0"*) f=0 ;;
                            *" UP "*) f=2 ;;
                            *) f=0 ;;
                        esac
                        ;;
                esac
                ;;
            *)
                case "$f" in
                    9) f=0 ;;
                esac
                ;;
        esac
    done < "$NETF"
    echo 1 > "/dev/rb/mdw-$s-$f" 2>/dev/null
    echo "rbmdwatch: poll s=$s f=$f" >> "$LOGF" 2>/dev/null
    case "$s" in
        0)
            echo 1 > "/dev/rb/mdw-tgl-$s-$f" 2>/dev/null
            echo "rbmdwatch: toggle s=$s f=$f" >> "$LOGF" 2>/dev/null
            setmobile 0
            sl 2
            setmobile 1
            sl 10
            ;;
    esac
    case "$s" in
        9)
            case "$f" in
                0)
                    echo 1 > "/dev/rb/mdw-tgl-$s-$f" 2>/dev/null
                    echo "rbmdwatch: toggle s=$s f=$f" >> "$LOGF" 2>/dev/null
                    setmobile 0
                    sl 2
                    setmobile 1
                    sl 10
                    ;;
            esac
            ;;
    esac
done
END
