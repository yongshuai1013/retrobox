# 藍牙啟動方式：BlueZ（Android 2.x–4.1），radiod 扮演 bluetoothd。
# 引擎以模擬器模式開機時 SystemServer 不啟動藍牙服務，2.x 的 Wi-Fi 程式卻假設它
# 存在，所以要同時修改 services 的 dex（bluetooth-service）。

[init]
remove += bluetoothd hciattach

[system]
patch += bluetooth-service

[bluetooth]
mode = bluez
init <<END
service bluetoothd /system/bin/sh /system/etc/rb-bt-stub.sh
    disabled
    oneshot

service hciattach /system/bin/sh /system/etc/rb-bt-stub.sh
    disabled
    oneshot

on property:init.svc.bluetoothd=running
    write /dev/rb/bt 1

on property:init.svc.bluetoothd=stopped
    write /dev/rb/bt 0
END

[files]
system/etc/rb-bt-stub.sh <<END
#!/system/bin/sh
# 假 bluez/btld 佔位：Samsung /system/bin/sleep 是腳本形狀，
# init 直接 exec 會 Exec format error（#80 diag btld 死因）。
# sh 迴圈保持 running，radiod 註冊 org.bluez。
trap '' TERM
while true; do
    sleep 3600
done
END
