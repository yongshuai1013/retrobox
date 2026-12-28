# Google × Android 1.1（Dev Phone 1 / G1 世代）廠商版本檔。
# 基礎形狀照 android-1.0-1.5，本檔只寫 Google 1.1 差異。
# 觸控幀形狀在 InputEvents 單指模式（BTN_TOUCH 先行、放開帶座標、
# pressure/tool width 給滿），引擎宣告 GUEST_INPUT_ST 同步。
include android-1.0-1.5
# Dev Phone 1 / trout 是 TI Wi-Fi，介面名 tiwlan0（原廠 init.trout.rc
# 的 wpa_supplicant 也是 -Dtiwlan0 -itiwlan0），不是基礎檔的 eth0。
include wifi-wpa-tiwlan0

[profile]
vendor = google
name = Google 1.1（Cupcake 世代）
sdk = 2

[wifi]
# 1.1 framework 載 Wi-Fi 驅動走 wlan_loader 服務 +
# wlan.driver.status 屬性握手（diag 20261228-0950：ctl.start=
# wlan_loader 回 no such service、逾時後 Failed to load Wi-Fi
# driver）。原廠定義在 init.trout.rc，ro.hardware=retrobox 只
# import init.retrobox.rc，那份不被讀；照 HTC 1.6 形狀補假服務，
# 被 start 就回 status=ok，之後才輪到 wpa_supplicant 掃 RetroBox。
# unload 同名服務回 status=unloaded。
init += <<END

service wlan_loader /system/bin/sh /system/etc/rb-wlan-loader.sh
    disabled
    oneshot

service wlan_unloader /system/bin/sh /system/etc/rb-wlan-unloader.sh
    disabled
    oneshot
END

[bluetooth]
# 1.1 藍牙服務名是 hcid（不是後版 bluetoothd）：framework 開藍牙
# ctl.start hcid + hciattach（diag 20261228-0950 關閉路徑送的是
# ctl.stop=hcid/hciattach）。原廠 hcid 是真 BlueZ 3 守護、會跟
# radiod 搶 org.bluez；照 bluetoothd 佔位形狀換假 hcid，running
# 時寫 /dev/rb/bt 1 讓 radiod 註冊 org.bluez，stopped 寫 0 放掉。
# 電源路徑另見 [engine] cpuinfo 與 [files] trout 電源節點。
init += <<END

service hcid /system/bin/sh /system/etc/rb-bt-stub.sh
    disabled
    oneshot

on property:init.svc.hcid=running
    write /dev/rb/bt 1

on property:init.svc.hcid=stopped
    write /dev/rb/bt 0
END

[engine]
# 1.1 BluetoothDeviceService 解析 /proc/cpuinfo 的 Hardware 欄組
# /sys/module/board_<hardware>/parameters/bluetooth_power_on；
# 宿主 cpuinfo 沒有舊 ARM 形狀的 Hardware 行，解析失敗路徑留空、
# 開藍牙永遠 Can't open（diag 20261228-0950）。引擎在這開關下
# 代答 trout 的舊 ARM cpuinfo（guest_fs.c），電源節點種在 [files]。
GUEST_CPUINFO_TROUT = 1

# 1.1 輸入分發（diag 20261227-1515：觸控與 BACK/MENU 全死，
# EventHub 有讀、KeyInputQueue 不分發）：guest-touch 無專屬 .kl
# 時靠韌體 qwerty.kl fallback，BACK/MENU 若 WAKE_DROPPED 或
# 映射缺失，客體 PMS 認為螢幕關時 preprocessEvent 整批丟。
# 種 WAKE（非 DROPPED）專屬 keylayout，鍵能喚醒、觸控跟著活。
# Build54 WAKE 已載入仍全死、brand=google 自癒落盤：死因轉螢幕
# 狀態同步——宿主 ScreenPower legacy 初始未寫 wait_for_fb_wake，
# 客體認螢幕關著整批丟事件（見 ScreenPower.delivered）。
[files]
system/etc/rb-wlan-loader.sh <<END
#!/system/bin/sh
# RetroBox Google 1.1：假 wlan_loader。驅動不存在，介面 tiwlan0
# 由 radiod 扮演；回 status=ok 讓 framework 繼續啟 supplicant。
setprop wlan.driver.status ok
exec /system/bin/sleep 2
END
system/etc/rb-wlan-unloader.sh <<END
#!/system/bin/sh
setprop wlan.driver.status unloaded
exec /system/bin/sleep 2
END
# 藍牙電源節點：framework 由 cpuinfo Hardware=trout 組出此路徑，
# 寫 1 開、寫 0 關（原廠 init.rc 也 chown/chmod 這顆）。每場開機
# 前重種回 0，假形狀跟著 framework 開關走，radiod 才是真藍牙。
sys/module/board_trout/parameters/bluetooth_power_on <<END
0
END
system/usr/keylayout/guest-touch.kl <<END
key 158 BACK WAKE_DROPPED
key 139 MENU WAKE_DROPPED
key 172 HOME WAKE
key 102 HOME WAKE
key 217 SEARCH WAKE_DROPPED
key 114 VOLUME_DOWN WAKE
key 115 VOLUME_UP WAKE
key 116 POWER WAKE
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
# 觸控裝置在 KeyInputQueue 裡 name=null、guest-touch.kl 拆分後
# 不再被載（diag 20261227-1831：EventHub name=guest-touch 有登記，
# KeyInputQueue 只給鍵盤裝置載 .kl，觸控那支 name=null）。
# fallback 的 qwerty.kl 一併種 WAKE 映射：哪條路載到哪份，
# BACK/MENU/HOME/SEARCH/POWER 都是 WAKE 不是 WAKE_DROPPED。
system/usr/keylayout/qwerty.kl <<END
key 158 BACK WAKE_DROPPED
key 139 MENU WAKE_DROPPED
key 172 HOME WAKE
key 102 HOME WAKE
key 217 SEARCH WAKE_DROPPED
key 114 VOLUME_DOWN WAKE
key 115 VOLUME_UP WAKE
key 116 POWER WAKE
END
