# 藍牙啟動方式：Bluedroid（Android 4.2 起），客體 bluetooth.default HAL
# ＋原廠 libbt-vendor，HCI 傳輸由引擎代答（GUEST_HCI，rb_net.c 的假
# HCI 控制器：/dev/smd2＋/dev/smd3 的 MCT 形狀、/dev/ttyHS0 的 H4
# 形狀），不走 BlueZ／D-Bus。形狀照 2.3 的 bluetooth-bluez 對照移
# 過來：模式標記＋init 種目錄，讓設定頁藍牙開關有 adapter 可綁、
# 不閃退；VPN 目錄一併種好。

[bluetooth]
mode = bluedroid
init <<END
on boot
    mkdir /data/misc/bluedroid 0770 bluetooth bluetooth
    mkdir /data/misc/bluetooth 0770 bluetooth bluetooth
    mkdir /data/misc/vpn 0770 system system
    mkdir /data/misc/keystore 0770 keystore keystore

# vendor lib（Qualcomm／Broadcom 世代皆然）開藍牙時 setprop
# bluetooth.hciattach=true，原廠 init.<hardware>.rc 的觸發器會起
# hciattach 服務下載韌體、完事 setprop bluetooth.status on，vendor
# lib 輪詢這個屬性才肯回 fwcfg 成功。客體 ro.hardware=retrobox，
# 原廠 rc 不會被 import，觸發器不存在：屬性設了沒人接，preload
# 等滿 3 秒逾時，adapter 11->10 回到 OFF。假控制器不需要韌體
# 下載，這裡直接代答 status；關閉時 vendor 設 hciattach=false，
# 同步把 status 打回 off，下次開啟才不會讀到上一輪的 on。
on property:bluetooth.hciattach=true
    setprop bluetooth.status on

on property:bluetooth.hciattach=false
    setprop bluetooth.status off
END

[system]
# 藍牙 binder 為 null 的根因不是 HAL 被刪：引擎以模擬器模式開機
# （ro.kernel.qemu=1），4.2–4.4 的 SystemServer 因此不註冊
# bluetooth_manager（logcat-system 印「No Bluetooh Service
# (emulator)」），BluetoothAdapter 拿到的 binder 永遠是 null，
# HAL 留得再齊也沒人去載。跟 BlueZ 世代一樣改 services 的 dex
# 把那個判斷拿掉（DexPatch 認得 4.x 的訊息字串），
# BluetoothManagerService 才會起來、去綁 com.android.bluetooth。
patch += bluetooth-service
# common 只留 gralloc 與 keystore 系模組，會把 bluetooth HAL 刪掉：
# 服務起來後 AdapterService 載不到 HAL 一樣開不了藍牙，保留下來
# （HCI 走引擎代答）。前綴只寫到「bluetooth.」：HAL 檔名不一定是
# .default，寫死 .default 會讓平台變體檔在重新匯入時照樣被
# keep-hal 清掉，看起來像設定沒生效。keystore.／keymaster. 前綴
# 在 common 統一保留，不分藍牙世代（理由見 common.profile）。
# HAL 也可能住在 system/vendor/lib/hw（/vendor 的實體位置）：Tweaks 的
# delete 與 keep-hal 都要認得那裡，見 Tweaks.kt。
# 注意：已被舊版刪掉的客體樹要重新匯入韌體才拿得回來；
# dex patch 則是每次開機前套用，舊樹不用重新匯入。
keep-hal += bluetooth.
expose-hal += bluetooth.

[files]
# SystemServer 註冊 bluetooth_manager 的第二道門是
# PackageManager.FEATURE_BLUETOOTH：韌體沒宣告就印
# 「Bluetooth Hardware Not Present」同樣不註冊。原廠映像通常
# 自帶這兩份，種一份標準內容保證宣告在（內容與 AOSP 相同，
# 覆寫無副作用）；LE 那份給 BluetoothManagerService 判 BLE 用。
system/etc/permissions/android.hardware.bluetooth.xml <<END
<?xml version="1.0" encoding="utf-8"?>
<permissions>
    <feature name="android.hardware.bluetooth" />
</permissions>
END
system/etc/permissions/android.hardware.bluetooth_le.xml <<END
<?xml version="1.0" encoding="utf-8"?>
<permissions>
    <feature name="android.hardware.bluetooth_le" />
</permissions>
END
