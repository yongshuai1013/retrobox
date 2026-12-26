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
service bluetoothd /system/bin/sleep 2000000000
    disabled
    oneshot

service hciattach /system/bin/sleep 2000000000
    disabled
    oneshot

on property:init.svc.bluetoothd=running
    write /dev/rb/bt 1

on property:init.svc.bluetoothd=stopped
    write /dev/rb/bt 0
END
