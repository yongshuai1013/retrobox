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
# rb-inet 以 system uid 定期廣播 INET_CONDITION_ACTION 報 100
# （protected broadcast 只准 system 發，所以 service user system、
# 不用 root）；condition 會隨網路開關被框架重設，故常駐重報、
# 不做一次性。networkType 0=行動、1=Wi-Fi 兩種都報，覆蓋
# Samsung 狀態列可能多看的那格。腳本避開 trap＋子殼形狀
# （S II sh 跑那形狀 SIGSEGV，diag 1849）。
# am 必須背景跑＋逾時 kill：diag 1920 證明 am 送完廣播後
# 掛住不退出（binder 結果回呼已送達、程序無 exit 紀錄），
# 前景呼叫會把 while loop 卡死在第一次、之後永不重報，
# condition 被框架 reportNetworkCondition(0,0) 洗掉後圖標
# 回灰。背景＋kill 後每 20 秒重報一輪，echo tick 進
# init.out 供 diag 判 loop 是否活著。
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
    /system/bin/am broadcast -a android.net.conn.INET_CONDITION_ACTION --ei inetCondition 100 --ei networkType 0 >/dev/null 2>/dev/null &
    p=$!
    /system/bin/toolbox sleep 5 || /system/bin/sleep 5
    kill $p
    /system/bin/am broadcast -a android.net.conn.INET_CONDITION_ACTION --ei inetCondition 100 --ei networkType 1 >/dev/null 2>/dev/null &
    p=$!
    /system/bin/toolbox sleep 5 || /system/bin/sleep 5
    kill $p
    echo rb-inet tick
    /system/bin/toolbox sleep 10 || /system/bin/sleep 10
done
END
