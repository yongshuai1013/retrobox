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
END
