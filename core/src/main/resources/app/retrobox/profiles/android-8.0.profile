# Android 8.0（Oreo，API 26，arm64）
#
# 8.0 是第一個沒有 32 位元 ARM 映像的版本：Google 的 SDK 映像是
# arm64-v8a（sdk_phone_arm64），原廠映像（Pixel / Nexus 5X / 6P 等）也都是
# arm64，外加獨立的 vendor.img 分割區。客體跑在 libqemu64.so
# （aarch64-linux-user）上，32 位元的客體仍走 libqemu.so，兩者由韌體的
# ro.product.cpu.abi 決定（見 Importer 與 GuestRunner）。
#
# 與 7.x 的差別：
#   * 64 位元：程式庫在 lib64、HAL 在 vendor/lib64，binder 是 64 位元
#     結構（協定版本 8）。`system/lib` 在這種映像裡是連到 `lib64` 的
#     符號連結，Tweaks/Gpu 會依韌體 ABI 挑對的路徑，這裡只負責把
#     vendor 的圖形 HAL 刪掉（見下面 delete）。
#   * Treble：vendor 獨立分割區。匯入時會把 vendor.img 解到客體樹的
#     /vendor（見 Importer），服務定義的 rc 可能落在 vendor/etc/init，
#     Tweaks 掃 rc 時三個位置都會掃。
#   * Heap：8.0 的 system_server 在 arm64 上比 7.x 吃記憶體，dalvik-heap
#     片段的 64m/128m 不夠，蓋成 256m/512m（韌體 build.prop 有寫時仍以
#     韌體為準，因為 default.prop 最先載入）。
#   * wificond：8.0 起 WiFi 框架多了 wificond（nl80211），跟我們用
#     wpa_supplicant 扮演的方式衝突，也沒有真的驅動可跟它講話。停用它，
#     連線與掃描仍走 wpa_supplicant 的路（模擬器映像在沒有 vendor WiFi
#     HAL 時也是這樣運作）。
#   * GMS：Google 原廠映像帶 Play 商店與 Google 服務框架。系統 APK 裡的
#     原生函式庫有些不會被裝到 /system/lib64（裝在 APK 的 lib/arm64-v8a），
#     所以打開 apk-native-libs；登不登得進 Google 帳號還受韌體機型與
#     Play Integrity 影響，不保證。
#
# ⚠️ 這個版本還沒有開機驗證過（tested 未設）：binder 64 位元結構、
# vold 在 8.0 的行為、fs_mgr 對原廠 fstab/verity 的檢查，都需要實機
# 韌體才能確認。匯入成功不代表開得起來。
include common
include wifi-wpa-eth0
include wifi-wpa-wlan0
include telephony
include dalvik-heap
include external-storage
include external-storage-vold-noemu
include sdcard-stub

[display]
screen-wait = false

[profile]
name = Oreo
sdk = 26

[engine]
GUEST_SELINUX = 1

[system]
# hwcomposer.default.so 由 Tweaks 從 ranchu/goldfish 複製而來（見下 [init]），
# keep-hal 要放行，不然每次開機都會被當成不要的 HAL 刪掉。
keep-hal += hwcomposer.default android.hardware.graphics.composer@2.1-impl android.hardware.graphics.mapper@2.0-impl android.hardware.graphics.allocator@2.0-impl
# 走 vendor/lib64/egl 的 SwiftShader（egl.cfg 在那裡）；不要讓 Tweaks 改寫成 android 軟體實作。
egl = swiftshader
# 64 位元客體：系統 APK（特別是 Google 的 priv-app）漏裝的原生函式庫補上。
patch += apk-native-libs
# 原廠的顯示／圖形 HAL 需要真的硬體（名字還綁機型硬體名），只留通用的
# framebuffer gralloc（keep-hal 在 common）。8.0 的 HAL 在 lib64，
# Treble 映像則在 /vendor 下；兩處都刪（不存在的路徑會自動略過）。
delete += vendor/lib/egl system/vendor/lib64/egl system/vendor/lib/egl
# vendor/lib64/egl 不能刪：SwiftShader 函式庫與 egl.cfg 就放在那裡（見下面 egl）；
# egl.cfg 只列 swiftshader/android，原廠 ranchu EGL 函式庫留著也不會被載入。
# vendor/hw 不能整目錄刪：SDK 映像的 gralloc 在 vendor/lib64/hw 裡（gralloc.ranchu/
# gralloc.goldfish/gralloc.default)，刪掉 SurfaceFlinger 就找不到 framebuffer
# gralloc 而直接退出。跟舊版一樣只留 gralloc（見 common 的 keep-hal），其餘 HAL
# 逐個列出刪除：HIDL 的 graphics allocator/composer 2.x 實作、hwcomposer.*、以及
# 其它 vendor 硬體 HAL。
# vendor/lib64/hw 的清理交給 common 的 keep-hal:Tweaks 會掃
# system 與 vendor 兩處的 hw 目錄,只留 gralloc.*;其餘 vendor HAL
#（含 HIDL 的 graphics allocator/composer）都刪掉。

# 5.0 起 main class 由 vold 設定 vold.decrypt 才會啟動（實機是 vold 掛好 /data 之後做的事）。
# 我們的掛載是引擎模擬的、vold 沒有真的磁碟區，所以直接觸發 4.4 以前的那條路徑：
# 映像的 init.rc 仍留著 `on nonencrypted: class_start main`。
[init]
init += <<END
on late-init
    trigger nonencrypted
END

# 7.0 起服務定義在 /system/etc/init/*.rc（logd、vold、netd、servicemanager、
# surfaceflinger、debuggerd…），但 /init.rc 沒有 import 它。Parser 支援匯入
# 目錄（7.0 起），所以在我們自己的 rc 裡補這一行。Treble 映像的 vendor
# 服務 rc 在 /vendor/etc/init，由韌體的 init.rc 自行 import。
[init]
init += <<END
import /system/etc/init
END

# HIDL 圖形 HAL（allocator/composer 服務）是 ranchu 實作，要跟模擬器主機的
# goldfish pipe 講話——那個主機在我們這裡不存在，服務拿不到裝置，SF 連上
# 了也永遠沒有畫面（fb0 全黑）。所以把兩個服務拿掉，讓 SF 走 legacy
# fallback：allocator 改用 gralloc.default（framebuffer 檔案，我們的引擎
# 有假 framebuffer），composer 改用 hwcomposer 模組——原廠只有
# hwcomposer.ranchu/goldfish，Tweaks 開機前會把它複製成
# hwcomposer.default.so（keep-hal 要放行這個名字，不然會被刪掉）。
# configstore 服務同樣缺裝置會不斷重啟，SF 讀不到它就用預設值，一併拿掉。
remove += configstore-hal-1-0

# zygote_secondary（app_process32）：64/32 雙 zygote 映像（Nexus 6P 等）才有。
# 32 位元客體代碼在 libqemu64（aarch64-linux-user）下起不來，真機診斷
# （2026-12-26，Nexus 6P 8.0）每輪約 0.5 秒 status 255 退出，init 依
# onrestart 連帶殺 zygote64 與 main class 整組、約 5 秒一輪重啟迴圈，
# bootanimation 永遠排不上。直接拿掉服務定義只跑 zygote64；代價是
# 32 位元 App 在這套客體裡跑不了（64 位元 App 不受影響）。用 remove
# 不用 disable：disabled 服務仍可被 onrestart 的 restart 明確拉起。
# zygote 本體 rc 裡的 onrestart 連帶行一併改掉，免得 init 對不存在的
# 服務下 restart。
remove += zygote_secondary
rewrite += onrestart restart zygote_secondary => # RetroBox: zygote_secondary removed (see android-8.0.profile)

# wificond：8.0 新增，走 nl80211 跟驅動溝通；沒有真驅動時它會不斷失敗，
# 而框架連上它之後可能不再用 wpa_supplicant。停用後自動啟動它，連線照舊。
disable += wificond

# ueventd：冷開機掃 /sys 建裝置節點、完成後寫 /dev/.coldboot_done，
# init 在 early-init 等那個檔、逾時直接 panic reboot bootloader
# （2026-12-27 diag 1044，Build #37 原生路：property_service 已越過、
# ueventd 掃假 /sys 永不完成還一路漏 mmap arena，init 等到逾時 panic，
# 服務只拉起 ueventd 本身）。裝置節點全由宿主 prepareRuntime 種好
# （dev/socket、input、log、ashmem…），客體不需要 ueventd 再掃一遍；
# AE-Plus 同形狀直接不拉 ueventd。拿掉服務定義，.coldboot_done 由
# prepareRuntime 預種（sdk>=26），wait_for_coldboot_done 直接越過。
remove += ueventd

# Google 版映像（SDK 的 sdk_phone_arm64 或原廠映像）開機後會進設定精靈
# SetupWizard：桌面永遠不會被叫到前景。精靈自己認得這個屬性，設成
# DISABLED 就整套跳過（實機上由廠商的 persist 分區決定）。
# 注意 Google 的 SetupWizard（Pixel 映像）是否認得這個屬性還沒驗證過。
[prop]
ro.setupwizard.mode = DISABLED
# 圖形：映像的 vendor egl 被刪（ranchu 需要 goldfish pipe），改用系統映像內建的
# 軟體實作 libGLES_android（egl.cfg 的 android）。不設這支 prop、libEGL 會去找
# ro.hardware 對應的 ranchu 驅動而找不到，SurfaceFlinger 直接 abort。
ro.hardware.egl = android

# 8.0 的 system_server 在 arm64 上需要比 7.x 大的堆（蓋掉 dalvik-heap 的預設值）。
[prop]
dalvik.vm.heapgrowthlimit = 256m
dalvik.vm.heapsize = 512m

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
# RIL 協定版本；格式仍是 v6 那套（見 radiod 的 ril_format.h），
# 8.0 的框架依 UNSOL_RIL_CONNECTED 回報的版本解析，我們回報 8。
ril = 8

# 8.0 第一階段 init 的 fs_mgr 先讀 /fstab.<ro.hardware>（retrobox）掛
# /system（Treble 映像還有 /vendor），掛完才 exec 進第二階段。原本的
# fstab.retrobox 只有 voldmanaged 那一行（給 vold 用的），fs_mgr 找不到
# /system 條目，第一階段就以為掛載失敗。裝置節點是假的、掛載由引擎
# （QEMU 模式）或 rbself 的 mount 代答（原生模式）模擬，所以 src 不用
# 存在；千萬不要加 verify／avb／check 旗標——fs_mgr 會真的去對假裝置
# 做 verity 檢查或 fsck。vold 只挑 voldmanaged= 那一行，額外條目不影響它。
[files]
fstab.retrobox <<END
# Android fstab file.
#<src>                   <mnt_point>  <type>  <mnt_flags and options>  <fs_mgr_flags>
/dev/block/system        /system      ext4    ro,relatime            wait
/dev/block/vendor        /vendor      ext4    ro,relatime            wait
/devices/platform/goldfish_mmc.0*  auto  auto  defaults  voldmanaged=sdcard:auto,noemulatedsd
END
