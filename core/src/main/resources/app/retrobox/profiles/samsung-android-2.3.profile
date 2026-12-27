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
# 開機前由 [files] 種目錄樹，init 再 mkdir/chmod。權限開滿 0777：
# 宿主種子 chmod 0777 後 init 的 mkdir 0770/0771 會把權限收回去
# （diag 20261227-1804 目錄在、settings.db 生不出來）；真正的
# 根因另在引擎寫入根清單缺 /dbdata（rb patch 0008），兩格同修。
on boot
    mkdir /dbdata 0777 system system
    mkdir /dbdata/databases 0777 system system
    mkdir /dbdata/databases/com.android.providers.settings 0777 system system
    mkdir /dbdata/system 0777 system system
    chmod 0777 /dbdata
    chmod 0777 /dbdata/databases
    chmod 0777 /dbdata/databases/com.android.providers.settings
    chmod 0777 /dbdata/system
END

[files]
dbdata/databases/com.android.providers.settings/.keep <<END
seeded by RetroBox: Samsung dbdata settings directory
END
dbdata/system/.keep <<END
seeded by RetroBox: Samsung dbdata system directory
END
