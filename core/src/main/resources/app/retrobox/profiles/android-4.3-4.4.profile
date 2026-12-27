# Android 4.3–4.4（Jelly Bean、KitKat，API 18–20）
# 4.2 起藍牙換成 Bluedroid（不走 BlueZ／D-Bus），HCI 傳輸由引擎假控制器代答。
include common
include wifi-wpa-eth0
include wifi-wpa-wlan0
include telephony
include bluetooth-bluedroid
include dalvik-heap
include external-storage
include external-storage-vold

[display]
screen-wait = false
gpu = true

[system]
# keystore 守護行程的 keymaster 介面是 0.x 世代：裝自家軟體
# keymaster（keystore.retrobox.so）並停用原廠 TEE 變體
# （如 Nexus 4 的 keystore.msm8960.so 開 /dev/qseecom 失敗、
# 守護行程 exit 1 被 init 每 5 秒重拉）。見 KeystoreHal.kt。
keystore-software = true

[profile]
tested = true
name = Jelly Bean／KitKat
sdk = 18-20

[telephony]
ril = 7

# Wi-Fi 介面形狀（wpa_wlan0／dhcpcd_wlan0）見 wifi-wpa-wlan0 片段。

[files]
# netd ip 輪詢存根：4.4 diag 149 秒內 netd 拉起 477 次 /system/bin/ip
# （加 255 次 sh），真 ip 的 netlink 路由操作對宿主核心無權限、回失敗，
# netd 反覆重試拖住客體 CPU（返回鍵卡、輸入掉幀）。路由／介面引擎
# guest_net 已代答，ip 命令只需回答成功讓 netd 停止重試。形狀同
# common.profile 的 iptables 存根、AE-Plus API19 起 ip 替身。
system/bin/ip <<END
#!/system/bin/sh
# RetroBox ip stub（見 android-4.3-4.4.profile 說明）。不讀任何參數。
exit 0
END
