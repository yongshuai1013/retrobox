# Google × Android 1.1（Dev Phone 1 / G1 世代）廠商版本檔。
# 基礎形狀照 android-1.0-1.5，本檔只寫 Google 1.1 差異。
# 觸控幀形狀在 InputEvents 單指模式（BTN_TOUCH 先行、放開帶座標、
# pressure/tool width 給滿），引擎宣告 GUEST_INPUT_ST 同步。
include android-1.0-1.5

[profile]
vendor = google
name = Google 1.1（Cupcake 世代）
sdk = 2
