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
# Samsung 2.3 行動數據 watchdog（diag2145/2220/2239）：Wi-Fi 成為
# 預設網路後，Samsung 的 MDST 廣播路徑把 default APN disable 掉
# （[GsmMultiDCT] EVENT_APN_ENABLE_REQUEST 0, 0 → dataDisabled
# teardown），之後 trySetupData 永遠 isDataAllowed=false。
# 但 Settings.Secure.MOBILE_DATA 仍是 1，ConnectivityService
# handleSetMobileData 見「設定已是該值」就返回——直接
# setMobileDataEnabled(1) 無效，必須先 0 再 1 強制 MDST
# .reconnect() → enableApnType("default")。
# 交易碼（AOSP 順序，diag2145 shim.log 以 code 13/24 雙錨點
# 驗證過 Samsung 同序）：connectivity 14=setMobileDataEnabled。
# 偵測（v3）：registry 的 mDataConnectionState 是權威——DCT 斷線
# 就 toggle，不管 netcfg 介面還留著舊 IP（v2 用 f==2 否決就是死
# 在這裡，diag2239 兩次 disable 都沒等到 toggle）。netcfg 只在
# registry 讀不到（9）時當 fallback。解析走基本 regex + sed
# （toolbox grep 不一定支援 -o，v1 死在這裡）。前三次輪詢把原始
# dumpsys/netcfg 行寫進 log 驗格式；logmsg 同步打 logcat
# （diag 收得到；stdout/kmsg 在這裡收不到，v2 的 log 全消失）。
SVC=/system/bin/service
DUMPSYS=/system/bin/dumpsys
NETCFG=/system/bin/toolbox
LOGCMD=/system/bin/log
LOGF=/data/local/rbmdwatch.log
sl() { ( /system/bin/toolbox sleep "$1" ) || ( /system/bin/sleep "$1" ); }
logmsg() {
    echo "rbmdwatch: $*"
    echo "rbmdwatch: $*" >> "$LOGF" 2>/dev/null
    if [ -x "$LOGCMD" ]; then $LOGCMD -t rbmdwatch "$*" >/dev/null 2>&1; fi
}
rawstate() {
    $DUMPSYS telephony.registry 2>/dev/null | grep 'DataConnectionState' | head -n 1
}
state() {
    v=$(rawstate | sed 's/.*DataConnectionState//' | sed 's/^[^0-9]*//' | sed 's/[^0-9].*//')
    case "$v" in 0|1|2|3) echo "$v" ;; *) echo 9 ;; esac
}
ifstate() {
    all=$($NETCFG netcfg 2>/dev/null)
    if [ -z "$all" ]; then echo 9; return; fi
    line=$(echo "$all" | grep '^rmnet0 ')
    if [ -z "$line" ]; then line=$(echo "$all" | grep '^pdp0 '); fi
    if [ -z "$line" ]; then echo 0; return; fi
    case "$line" in
        *" UP "*"0.0.0.0"*) echo 0 ;;
        *" UP "*) echo 2 ;;
        *) echo 0 ;;
    esac
}
rawif() {
    line=$($NETCFG netcfg 2>/dev/null | grep '^rmnet0 ' | head -n 1)
    if [ -z "$line" ]; then line=$($NETCFG netcfg 2>/dev/null | grep '^pdp0 ' | head -n 1); fi
    echo "$line"
}
setmobile() {
    $SVC call connectivity 14 i32 "$1" >/dev/null 2>&1
}
mkdir -p /data/local 2>/dev/null
logmsg "start v3"
sl 25
backoff=10
polls=0
while true; do
    sl 5
    s=$(state)
    f=$(ifstate)
    polls=$((polls + 1))
    if [ "$polls" -le 3 ]; then
        logmsg "poll$polls registry=$s if=$f raw_reg=$(rawstate) raw_if=$(rawif)"
    fi
    if [ "$s" = 1 ] || [ "$s" = 2 ]; then
        backoff=10
        continue
    fi
    if [ "$s" = 0 ] || { [ "$s" = 9 ] && [ "$f" = 0 ]; }; then
        logmsg "data down (registry=$s if=$f), toggle off->on backoff=$backoff"
        setmobile 0
        sl 2
        setmobile 1
        sl $backoff
        if [ "$backoff" -lt 30 ]; then
            backoff=$((backoff * 2))
        fi
    fi
done
END
