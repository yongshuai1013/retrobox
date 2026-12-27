# RetroBox 啟動設定：所有版本共用。
# 版本檔用 include 引入本檔，再寫自己跟它不同的地方。格式見 FORMAT.md。

[system]
# egl.cfg 只列軟體實作；開啟 GPU 加速時開機前再由 Gpu 改寫。
egl = software
# 原廠 HAL（相機、音效、感測器…）需要真實硬體，只留通用的 framebuffer gralloc。
keep-hal = gralloc.default
# keystore／keymaster／gatekeeper 的軟體模組例外保留：Android 4.0 起的
# keystore 守護行程找不到 keymaster 模組會反覆退出（4.1.2 診斷表裡
# 「keystore 服務會反覆重啟」就是這條），連帶 AndroidKeyStore 與 VPN
# App 的金鑰存取壞掉。模組檔名世代不同（keymaster.* 與 keystore.*、
# 平台變體如 keymaster.msm8974.so），兩個前綴都要留；gatekeeper 是
# 6.0 起的鎖屏憑證模組，同理。1.x–2.x 沒有這些 HAL，多留前綴無作用。
# 注意保留不等於能用：平台變體多半是 TEE 模組（Nexus 4 的
# keystore.msm8960.so 開 /dev/qseecom），客體沒有 TEE，留著照樣
# exit 1 迴圈。4.2–4.4 由 keystore-software 裝自家軟體 keymaster
# 並停用非 default／retrobox 變體（KeystoreHal.kt）；其他世代的
# keymaster 介面不同，暫時維持保留原廠模組。
keep-hal += keystore. keymaster. gatekeeper.
expose-hal += keystore. keymaster. gatekeeper.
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

[files]
# netd 的 iptables 權限形狀：客體無 netfilter，宿主核心不給
# CAP_NET_ADMIN，真 iptables 一律 Permission denied exit 3，
# netd bandwidth/fw 規則全失敗，VPN establish 死在 mangle/nat
# 規則（diag 20261227-2229 Virtual Hosts FAILED + ANR）。
# 替身直接回成功：規則不真的生效（客體流量本來就走宿主網路），
# netd/VpnService 流程走完 CONNECTED。形狀照 AE firewallStubs。
system/bin/iptables <<END
#!/system/bin/sh
exit 0
END
system/bin/ip6tables <<END
#!/system/bin/sh
exit 0
END
