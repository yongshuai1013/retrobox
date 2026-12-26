# Android 5.0–5.1（Lollipop，API 21–22）
include common
include wifi-wpa-eth0
include telephony
include dalvik-heap
include external-storage
include external-storage-vold

[display]
screen-wait = false

[profile]
tested = true
name = Lollipop
sdk = 21-22

[engine]
# init 一定要有 SELinux：由引擎模擬「全部允許」的 selinuxfs。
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
    export EXTERNAL_STORAGE /storage/sdcard
END

[telephony]
ril = 7
