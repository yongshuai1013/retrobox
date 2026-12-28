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

[init]
# 狀態列訊號／Wi-Fi 圖標灰色是這代的連通性色：註冊與資料都通
# （diag 1856 SIGNAL_STRENGTH ASU 20、data call CONNECTED），
# 灰只因 inet condition 沒人報滿——原廠靠 GTalk 心跳呼叫
# reportInetCondition，Talk 已停運、客體也沒登 Google 帳號。
# AOSP 2.3.3 源碼判讀：INET_CONDITION_ACTION 是
# ConnectivityService 的輸出（sendInetConditionBroadcast 帶
# EXTRA_NETWORK_INFO＋EXTRA_INET_CONDITION），不是輸入；
# StatusBarPolicy 只聽 CONNECTIVITY_ACTION、讀
# EXTRA_INET_CONDITION、>50 用綠圖標組。輸入只有
# IConnectivityManager.reportInetCondition binder
# （STATUS_BAR 權限，system uid 可），GTalk 心跳就是走它。
# 第一版用 am 廣播 INET_CONDITION_ACTION 方向反了、且 am
# 送完掛住不退出把 loop 卡死在第一次（diag 1920）。
# rb-inet 改以 system uid 定期 service call connectivity 24
# （2.3.3 AIDL 第 24 個方法 reportInetCondition，交易碼
# 由 1 起算）報 100；condition 會隨網路開關被框架重設
# （reportNetworkCondition(0,0)），故常駐重報、不做一次性。
# networkType 0=行動、1=Wi-Fi 兩種都報，非 active 的會被
# handleInetConditionChange 忽略。service call 背景跑＋
# 逾時 kill 防掛住 loop，echo tick 與 Result 進 init.out
# 供 diag 判 loop 與交易碼是否對（logcat 應出現
# reportNetworkCondition(0/1, 100)）。腳本避開 trap＋子殼
# 形狀（S II sh 跑那形狀 SIGSEGV，diag 1849）。
init += <<END

service rb-inet /system/bin/sh /system/etc/rb-inet.sh
    user system
    disabled

on property:sys.boot_completed=1
    start rb-inet

on property:dev.bootcomplete=1
    start rb-inet
END

[files]
system/etc/rb-inet.sh <<END
#!/system/bin/sh
while true; do
    /system/bin/service call connectivity 24 i32 0 i32 100 2>/dev/null &
    p=$!
    /system/bin/toolbox sleep 5 || /system/bin/sleep 5
    kill $p
    /system/bin/service call connectivity 24 i32 1 i32 100 2>/dev/null &
    p=$!
    /system/bin/toolbox sleep 5 || /system/bin/sleep 5
    kill $p
    echo rb-inet tick
    /system/bin/toolbox sleep 10 || /system/bin/sleep 10
done
END
