# vold 的 fstab（4.3 起）
#
# 磁碟區清單只有一個來源：`/fstab.<ro.hardware>`。SDK 映像帶的是 `fstab.goldfish`
# （裡面那一行 `voldmanaged=sdcard:auto`），而客體的硬體名是 retrobox，vold 找的是
# `/fstab.retrobox`——找不到就當成「沒有任何磁碟區」：`MountService.getVolumeState()`
# 對任何路徑都拋 IllegalArgumentException，第一個撞上的 SystemUI（StorageNotification）
# 直接崩掉，畫面就停在「很抱歉，系統 UI 已停止」。
#
# 這裡補上同一行。掛載點用 goldfish 映像的 `/storage/sdcard`：framework 對外存的路徑
# 就是它（引擎的 util/path.c 會把它接到客體的共同資料夾）。裝置節點我們沒有，vold 會
# 停在「未掛載」，但磁碟區存在——不會再拋例外。
[files]
fstab.retrobox <<END
# Android fstab file.
#<src>                   <mnt_point>       <type>  <mnt_flags and options>  <fs_mgr_flags>
/devices/platform/goldfish_mmc.0  /storage/sdcard  vfat  defaults  voldmanaged=sdcard:auto
END
