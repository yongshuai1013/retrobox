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
