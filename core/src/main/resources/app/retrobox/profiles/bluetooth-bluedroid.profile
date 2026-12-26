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
# common 只留 gralloc 與 keystore 系模組，會把 bluetooth HAL 刪掉：
# 藍牙 binder 因此為 null（設定頁印不支援）。保留下來（HCI 走引擎代答）。
# 前綴只寫到「bluetooth.」：HAL 檔名不一定是 .default，
# 寫死 .default 會讓平台變體檔在重新匯入時照樣被 keep-hal 清掉，
# 看起來像設定沒生效。keystore.／keymaster. 前綴在 common 統一保留，
# 不分藍牙世代（理由見 common.profile）。
# HAL 也可能住在 system/vendor/lib/hw（/vendor 的實體位置）：Tweaks 的
# delete 與 keep-hal 都要認得那裡，見 Tweaks.kt。
# 注意：已被舊版刪掉的客體樹要重新匯入韌體才拿得回來。
keep-hal += bluetooth.
expose-hal += bluetooth.
