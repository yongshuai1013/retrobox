# 藍牙啟動方式：Bluedroid（Android 4.2 起），客體 bluetooth.default HAL
# 經 HCI socket 連引擎（GUEST_HCI，rb_net.c 已代答 hci0），不走 BlueZ／D-Bus。
# 形狀照 2.3 的 bluetooth-bluez 對照移過來：模式標記＋init 種目錄，
# 讓設定頁藍牙開關有 adapter 可綁、不閃退；VPN 目錄一併種好。

[bluetooth]
mode = bluedroid
init <<END
on boot
    mkdir /data/misc/bluedroid 0770 bluetooth bluetooth
    mkdir /data/misc/bluetooth 0770 bluetooth bluetooth
    mkdir /data/misc/vpn 0770 system system
    mkdir /data/misc/keystore 0770 keystore keystore
END

[system]
# common 只留 gralloc，會把 bluetooth 與 keystore HAL 一併刪掉：
# 藍牙 binder 因此為 null（設定頁印不支援），keystore 找不到 keymaster 模組
# 反覆退出，VPN 頁查 KeyStore.isUnlocked 直接空指標閃退。保留下來
# （HCI 走引擎代答、keymaster 軟體墊片或平台變體）。
# 前綴只寫到「bluetooth.」／「keystore.」：HAL 檔名不一定是 .default，
# 原廠映像常是平台變體（如 Nexus 4 的 keystore.msm8960.so，libhardware
# 依 ro.board.platform 先找它、找不到才找 .default）；寫死 .default
# 會讓變體檔在重新匯入時照樣被 keep-hal 清掉，看起來像設定沒生效。
# HAL 也可能住在 system/vendor/lib/hw（/vendor 的實體位置）：Tweaks 的
# delete 與 keep-hal 都要認得那裡，見 Tweaks.kt。但只留在原地不夠：
# libhardware 只搜尋 /system/lib/hw 與 /vendor/lib/hw，客體的 /vendor
# 連結不保證指到 system/vendor，框架眼裡 HAL 還是缺的（#16 重新匯入
# 後 binder 仍為 null）。expose-hal 把保留下來的這兩支補一份進
# system/lib/hw，搜尋路徑第一站就找得到。
# 注意：已被舊版刪掉的客體樹要重新匯入韌體才拿得回來。
keep-hal += bluetooth. keystore.
expose-hal += bluetooth. keystore.
