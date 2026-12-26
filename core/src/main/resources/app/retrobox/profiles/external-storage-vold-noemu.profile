# vold 的 fstab（6.0 起）：外接卡當「實體磁碟區」，不包成模擬儲存
#
# 6.0 的 vold 看到普通的 `voldmanaged=` 會建立 EmulatedVolume：先掛好底層磁碟區，再叫
# /system/bin/sdcard 起 FUSE，然後**等**它回應。我們的引擎沒有 FUSE，vold 就停在
# 「Waiting for FUSE to spin up…」，MountService 永遠不就緒、開機永遠在動畫。
#
# `noemulatedsd` 讓 vold 走直接掛載那條路（引擎的掛載是模擬的，會成功），磁碟區路徑是
# /storage/<id>，跟 EXTERNAL_STORAGE 對得上；資料本身由引擎的 util/path.c 接到客體的
# 共同資料夾，不靠真的掛載。
[files]
fstab.retrobox <<END
# Android fstab file.
#<src>                   <mnt_point>  <type>  <mnt_flags and options>  <fs_mgr_flags>
/devices/platform/goldfish_mmc.0*  auto  auto  defaults  voldmanaged=sdcard:auto,noemulatedsd
END
