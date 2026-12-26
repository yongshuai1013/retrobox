# RetroBox 啟動設定：所有版本共用。
# 版本檔用 include 引入本檔，再寫自己跟它不同的地方。格式見 FORMAT.md。

[system]
# egl.cfg 只列軟體實作；開啟 GPU 加速時開機前再由 Gpu 改寫。
egl = software
# 原廠 HAL（相機、音效、感測器…）需要真實硬體，只留通用的 framebuffer gralloc。
keep-hal = gralloc.default
# 沒有 adb，也刪掉原廠的 GPU 函式庫。
delete = system/vendor/lib/egl system/vendor/lib/hw sbin/adbd system/bin/adbd

[init]
# 沒有數據機：停用 rild，否則缺 RIL 函式庫會不斷崩潰重啟（radiod 扮演它）。
disable = ril-daemon
# 模擬器模式下 init 會自動啟動 adbd 並監聽 0.0.0.0:5555，在手機上等於對區域網路
# 開放 shell。不能只刪掉這行：2.3 的 init 遇到沒有指令的 on 區塊會段錯誤。
rewrite = start adbd => stop adbd
init <<END
# 客體服務狀態寫到這裡，主機端的 radiod 監看它。
on boot
    mkdir /dev/rb 0777
END
