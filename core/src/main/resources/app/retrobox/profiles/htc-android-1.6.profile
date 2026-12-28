# HTC × Android 1.6（Tattoo 等 Sense 世代）廠商版本檔。
# 基礎形狀照 android-1.x，本檔只寫 HTC 1.6 差異，不污染其他廠/版。
include android-1.x
# HTC TI 晶片介面名 tiwlan0，不是 eth0（diag 20261227-1541）。
include wifi-wpa-tiwlan0

[profile]
vendor = htc
name = HTC 1.6（Donut）
sdk = 4

[wifi]
# HTC 1.6 framework 載 Wi-Fi 驅動走 wlan_loader 服務 +
# wlan.driver.status 屬性握手（diag 20261227-1435：ctl.start=
# wlan_loader 回 no such service、20 秒 timeout、Failed to load
# Wi-Fi driver）。補假服務：被 start 就回 status=ok，之後才輪到
# wpa_supplicant 掃 RetroBox。unload 同名服務回 status=unloaded。
init += <<END

service wlan_loader /system/bin/sh /system/etc/rb-wlan-loader.sh
    disabled
    oneshot

service wlan_unloader /system/bin/sh /system/etc/rb-wlan-unloader.sh
    disabled
    oneshot
END

[bluetooth]
# HTC 1.6 藍牙是 TI BTIPS（/system/bin/bts），不是 BlueZ 形狀；
# bts 開 UART 節點講 H4，引擎假 HCI 接住 ttyHS/ttyMSM/ttyS 系列
# （rb_net.c，近失入誌 [rb-hci] open MISS）。btips 服務保留原廠
# 定義，不 remove；bluetoothd/hciattach 佔位照 bluez 片段。
init += <<END

on boot
    mkdir /data/btips 0770 bluetooth bluetooth
END

[files]
system/etc/rb-wlan-loader.sh <<END
#!/system/bin/sh
# RetroBox HTC 1.6：假 wlan_loader。驅動不存在，介面 eth0 由
# radiod 扮演；回 status=ok 讓 framework 繼續啟 supplicant。
# setprop 二進位缺失時裸呼叫會被跳過（diag1205 同型），走備援。
if [ -x /system/bin/setprop ]; then
    setprop() { /system/bin/setprop "$@"; }
else
    setprop() { /system/bin/toolbox setprop "$@"; }
fi
setprop wlan.driver.status ok
exec /system/bin/sleep 2
END
system/usr/keylayout/guest-keys.kl <<END
key 158 BACK WAKE_DROPPED
key 139 MENU WAKE_DROPPED
key 172 HOME WAKE
key 102 HOME WAKE
key 217 SEARCH WAKE_DROPPED
key 114 VOLUME_DOWN WAKE
key 115 VOLUME_UP WAKE
key 116 POWER WAKE
END
system/etc/rb-wlan-unloader.sh <<END
#!/system/bin/sh
if [ -x /system/bin/setprop ]; then
    setprop() { /system/bin/setprop "$@"; }
else
    setprop() { /system/bin/toolbox setprop "$@"; }
fi
setprop wlan.driver.status unloaded
exec /system/bin/sleep 2
END

[engine]
# HTC Tattoo 藍牙晶片是 TI（BTIPS /system/bin/bts），假 HCI 的
# Read Local Version 必須回 TI 身份（manufacturer 13、HCI/LMP
# 2.1），回 Qualcomm HCI 4.0 形狀 bts 選不到初始化腳本就
# signal 11 abort、停 Turning on（diag 20261227-1627：Reset
# len4、0x1001 len12 後 abort）。引擎 rb_net.c 認此變數切形狀。
GUEST_HCI_TI = 1
# Donut framework 真的等 supplicant stopped 才判關閉成功；4.4 的
# ctl.stop 改寫（guest_fwinit）套到這裡會 Unable to stop Wi-Fi
# （diag 20261227-1600）。HTC 1.6 放行真 stop，下面的佔位腳本
# 也不 trap TERM，stop 能真的停、start 能真的再起。
GUEST_SUPPLICANT_STOP_REAL = 1

[files]
system/etc/rb-supplicant.sh <<END
#!/system/bin/sh
# RetroBox HTC 1.6：假 supplicant 佔位，不 trap TERM。
# radiod 的 wpa socket 常駐，服務形狀跟著 framework 開關走：
# ctl.stop 真停（init.svc=stopped）、ctl.start 再起。
exec /system/bin/sleep 3600
END

[system]
# 原廠 sensors.bahamas.so 被 keep-hal 清掉，SensorService 載不到模組、
# system_server signal 11 重拉、開機重播動畫（diag 20261227-1657）。
# 裝自家假 sensors HAL（sensors.retrobox.so，見 SensorsHal）。
sensors-software = true

[telephony]
# HTC RILJ 的 responseOperatorInfos 要求每 operator 五欄（多 RAT 欄），
# AOSP/Samsung 是四欄；兩者 ril 同為 3，只能在這裡分（diag 20261227-1435）。
available-networks-fields = 5
