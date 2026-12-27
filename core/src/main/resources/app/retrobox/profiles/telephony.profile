# 行動網路啟動方式：radiod 扮演 rild，插著一張測試 SIM（預設 001/01）。
# RIL 協定版本依 Android 版本不同，寫在各版本檔的 [telephony] ril。

[telephony]
# 測試 SIM 的 APN（電話資料庫只在第一次建立時讀 apns-conf.xml）。
# type 只寫 default：Donut Settings 印 not for DEFAULT_APN_TYPE、
# 狀態列圖標不刷新的嫌疑之一（diag 20261227-1836）。
apn <<END
<apn carrier="RetroBox" mcc="@MCC@" mnc="@MNC@" apn="retrobox" type="default" />
END
init <<END
# 資料連線成功後，框架從 net.rmnet0.* 取得路由與 DNS。
on boot
    setprop ro.telephony.call_ring.multiple 0
    setprop net.rmnet0.gw 10.0.2.2
    setprop net.rmnet0.dns1 10.0.2.3
    setprop net.rmnet0.dns2 10.0.2.4
END
