# Android 4.2 起：framework 直接讀 EXTERNAL_STORAGE（沒有預設值，缺了 zygote 會在
# 初始化 android.os.Debug 時 NullPointerException）。原本由硬體的 rc 設定；
# 客體的 /mnt/sdcard 由引擎對應到共用資料夾。
[init]
init += <<END
on early-init
    export EXTERNAL_STORAGE /mnt/sdcard
    export EMULATED_STORAGE_SOURCE /mnt/shell/emulated
    export EMULATED_STORAGE_TARGET /storage/emulated
on init
    mkdir /mnt/shell/emulated 0700 shell shell
    mkdir /storage/emulated 0555 root root
END
