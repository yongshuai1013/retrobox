# Google × Android 1.1（Dev Phone 1 / G1 世代）廠商版本檔。
# 基礎形狀照 android-1.0-1.5，本檔只寫 Google 1.1 差異。
# 觸控幀形狀在 InputEvents 單指模式（BTN_TOUCH 先行、放開帶座標、
# pressure/tool width 給滿），引擎宣告 GUEST_INPUT_ST 同步。
include android-1.0-1.5

[profile]
vendor = google
name = Google 1.1（Cupcake 世代）
sdk = 2

# 1.1 輸入分發（diag 20261227-1515：觸控與 BACK/MENU 全死，
# EventHub 有讀、KeyInputQueue 不分發）：guest-touch 無專屬 .kl
# 時靠韌體 qwerty.kl fallback，BACK/MENU 若 WAKE_DROPPED 或
# 映射缺失，客體 PMS 認為螢幕關時 preprocessEvent 整批丟。
# 種 WAKE（非 DROPPED）專屬 keylayout，鍵能喚醒、觸控跟著活。
# Build54 WAKE 已載入仍全死、brand=google 自癒落盤：死因轉螢幕
# 狀態同步——宿主 ScreenPower legacy 初始未寫 wait_for_fb_wake，
# 客體認螢幕關著整批丟事件（見 ScreenPower.delivered）。
[files]
system/usr/keylayout/guest-touch.kl <<END
key 158 BACK WAKE
key 139 MENU WAKE
key 172 HOME WAKE
key 102 HOME WAKE
key 217 SEARCH WAKE
key 114 VOLUME_DOWN WAKE
key 115 VOLUME_UP WAKE
key 116 POWER WAKE
key 143 UNKNOWN WAKE_DROPPED
END
system/usr/keylayout/guest-keys.kl <<END
key 158 BACK WAKE
key 139 MENU WAKE
key 172 HOME WAKE
key 102 HOME WAKE
key 217 SEARCH WAKE
key 114 VOLUME_DOWN WAKE
key 115 VOLUME_UP WAKE
key 116 POWER WAKE
key 143 UNKNOWN WAKE_DROPPED
END
# 觸控裝置在 KeyInputQueue 裡 name=null、guest-touch.kl 拆分後
# 不再被載（diag 20261227-1831：EventHub name=guest-touch 有登記，
# KeyInputQueue 只給鍵盤裝置載 .kl，觸控那支 name=null）。
# fallback 的 qwerty.kl 一併種 WAKE 映射：哪條路載到哪份，
# BACK/MENU/HOME/SEARCH/POWER 都是 WAKE 不是 WAKE_DROPPED。
system/usr/keylayout/qwerty.kl <<END
key 158 BACK WAKE
key 139 MENU WAKE
key 172 HOME WAKE
key 102 HOME WAKE
key 217 SEARCH WAKE
key 114 VOLUME_DOWN WAKE
key 115 VOLUME_UP WAKE
key 116 POWER WAKE
key 143 UNKNOWN WAKE_DROPPED
END
