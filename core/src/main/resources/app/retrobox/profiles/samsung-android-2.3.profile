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
# 開機前由 [files] 種目錄樹，init 再照 system 形狀 mkdir/chown。
on boot
    mkdir /dbdata 0771 system system
    mkdir /dbdata/databases 0771 system system
    mkdir /dbdata/databases/com.android.providers.settings 0770 system system
    mkdir /dbdata/system 0775 system system
END

[files]
dbdata/databases/com.android.providers.settings/.keep <<END
seeded by RetroBox: Samsung dbdata settings directory
END
dbdata/system/.keep <<END
seeded by RetroBox: Samsung dbdata system directory
END
