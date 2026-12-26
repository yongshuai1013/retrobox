# Android 6.0（Marshmallow，API 23）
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
name = Marshmallow
sdk = 23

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
