# Android 1.0–1.5（API 1–3，Donut 以前舊 RIL 格式）
include common
include wifi-wpa-eth0
include telephony
# 1.1 StatusBarPolicy 對 null 藍牙服務不做檢查、建構子 NPE，電池圖標
# 停在問號（diag 20261227-1128）：照 2.3 形狀啟藍牙服務。
include bluetooth-bluez

[profile]
tested = true
name = 1.0–1.5（Cupcake 世代）
sdk = 1-3

[display]
# 1.x 只支援 HVGA。
width = 320
height = 480
density = 160

[telephony]
ril = 2
