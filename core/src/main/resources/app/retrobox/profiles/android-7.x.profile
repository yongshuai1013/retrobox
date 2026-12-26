# Android 7.0–7.1（Nougat，API 24–25）
# Wi-Fi 介面 wlan0 與藍牙 Bluedroid 同 5.x，理由見 android-5.x.profile。
include common
include wifi-wpa-eth0
include wifi-wpa-wlan0
include telephony
include bluetooth-bluedroid
include dalvik-heap
include external-storage
include external-storage-vold-noemu
include sdcard-stub

[display]
screen-wait = false

[profile]
name = Nougat
sdk = 24-25

[engine]
GUEST_SELINUX = 1

# 5.0 起 main class 由 vold 設定 vold.decrypt 才會啟動（實機是 vold 掛好 /data 之後做的事）。
# 我們的掛載是引擎模擬的、vold 沒有真的磁碟區，所以直接觸發 4.4 以前的那條路徑：
# 映像的 init.rc 仍留著 `on nonencrypted: class_start main`。
[init]
init += <<END
on late-init
    trigger nonencrypted
END

# 7.0 把服務定義從 /init.rc 搬到 /system/etc/init/*.rc（logd、vold、netd、servicemanager、
# surfaceflinger、debuggerd… 全都在那裡），但 /init.rc 本身沒有 import 那個目錄——只有
# ro.hardware 命中的 init.<hardware>.rc 會被讀到，而客體的 ro.hardware 是空的。結果 init
# 從頭到尾只認得 ueventd/healthd/console 三個服務，`start logd` 得到
# 「do_start: Service logd not found」，一路沒有 logd、沒有 vold、沒有 zygote，畫面永遠空白。
# Parser 支援匯入目錄（7.0 起），所以在我們自己的 rc 裡補這一行。
[init]
init += <<END
import /system/etc/init
END

# Google 版映像（sdk_google_phone_armv7，7.1.1）開機後會進設定精靈 SetupWizard：
# 全螢幕的「Welcome / LET'S GO」，桌面永遠不會被叫到前景。精靈自己認得這個屬性，
# 設成 DISABLED 就整套跳過（實機上由廠商的 persist 分區決定）。
[prop]
ro.setupwizard.mode = DISABLED

# 5.0 起 EXTERNAL_STORAGE 必須是 vold 磁碟區的路徑（/storage/<id>，這裡的 id 來自
# external-storage-vold 的 fstab）：Environment.isExternalStorageEmulated() 會拿它去
# 磁碟區清單裡找，找不到就拋例外——MountService 一連上 vold 就
# 「FATAL EXCEPTION IN SYSTEM PROCESS」，system_server 死、zygote 跟著退出，畫面永遠
# 停在開機動畫。這裡蓋掉 external-storage.profile 的 /mnt/sdcard。
[init]
init += <<END
on early-init
    export EXTERNAL_STORAGE /storage/emulated/legacy
END

[telephony]
ril = 7
