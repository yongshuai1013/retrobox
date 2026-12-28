package app.retrobox.core

import app.retrobox.core.boot.BootProfile
import app.retrobox.core.boot.ProfileException
import java.io.File

/**
 * 讓原廠韌體能在沒有 GPU、沒有硬體的環境執行的調整。每次開機前重新套用（冪等）。
 * 要改什麼全部由 [BootProfile] 決定，這裡只負責照做。
 */
object Tweaks {
    private const val LAUNCHER_3D = "res/layout/all_apps_3d.xml"
    private const val LAUNCHER_2D = "res/layout-port/all_apps_2d.xml"

    fun apply(tree: File, sys: Sys, info: FirmwareInfo, profile: BootProfile) {
        if (profile.softwareEgl) {
            // 64 位元映像的 lib 是連到 lib64 的符號連結,經連結改寫會被
            // safeChild 擋下,所以兩個路徑都試:哪個是真實目錄就寫哪個。
            for (p in listOf("system/lib/egl/egl.cfg", "system/lib64/egl/egl.cfg")) {
                val cfg = safeChild(tree, p, sys)
                // cfg 本身是連結時不穿過去寫（可能指到宿主 /vendor，
                // 唯讀回 EROFS）；寫失敗只記錄、不擋開機。
                if (cfg != null && !sys.isSymlink(cfg) && cfg.parentFile?.isDirectory == true) {
                    runCatching { cfg.writeText("0 0 android\n") }
                        .onFailure { System.err.println("RetroBox Tweaks: 寫入 $p 失敗，略過：${it.message}") }
                }
            }
        }
        // keep-hal 先跑、delete 後跑：保留清單是 delete 的例外，不是
        // delete 清完再看還剩什麼。delete 清單裡有整個 hw 目錄
        // （common 的 system/vendor/lib/hw，那是 /vendor/lib/hw 的實體
        // 位置，bluetooth／keystore HAL 可能住在那裡），整目錄刪掉會
        // 繞過 keep-hal，重新匯入後 HAL 照樣不見。
        keepHal(tree, sys, profile.keepHal)
        for (path in profile.deletePaths) {
            val f = safeChild(tree, path, sys) ?: continue
            if (!f.exists() && !sys.isSymlink(f)) continue
            // delete 目標是目錄、或指向目錄的連結時，裡面有要保留的
            // HAL 就不能整包刪：真目錄只清其餘檔案，連結則連連結一起
            // 留著（刪掉連結等於把 HAL 的客體路徑拿掉，檔案還在也
            // 等於缺件）。
            val dir = when {
                f.isDirectory && !sys.isSymlink(f) -> f
                sys.isSymlink(f) -> resolveGuestLink(tree, f, sys)
                    ?.takeIf { it.isDirectory && !sys.isSymlink(it) }
                else -> null
            }
            val kept = dir?.listFiles()
                ?.filter { c -> profile.keepHal.any { c.name.startsWith(it) } }
                ?.map { it.name }?.toSet() ?: emptySet()
            when {
                kept.isEmpty() -> sys.deleteTree(f)
                dir != null && dir == f -> dir.listFiles()?.filter { it.name !in kept }
                    ?.forEach { sys.deleteTree(it) }
                else -> Unit // 連結指向含保留 HAL 的目錄：連結與目標都不動
            }
        }
        exposeHal(tree, sys, profile.exposeHal)
        if (profile.launcher2d) {
            val launcher = safeChild(tree, "system/app/Launcher2.apk", sys)
            if (launcher?.isFile == true) ZipSwap.swap(launcher, LAUNCHER_3D, LAUNCHER_2D)
        }
        if (profile.staticWallpaper) staticWallpaper(tree, sys, info)
        for (rc in rcFiles(tree, sys)) rewriteRc(tree, rc, profile)
        File(tree, "init.retrobox.rc").writeText(profile.initRc)
        for ((path, content) in profile.files) {
            // 種子檔的父路徑若是 ramdisk 留下的 symlink（Samsung
            // /dbdata 形狀，diag 20261227-1743：[files] 種了卻
            // settings.db 仍開不了），safeChild 會整格跳過、客體
            // 看到的還是連結指向的不存在目錄。種子就是要把這個
            // 位置實體化：中間連結刪掉換真目錄，每次開機前重種，
            // 不靠匯入那一次。目錄權限開滿，客體 system uid 與
            // 宿主 app uid 映射不一致時也寫得進去。
            var f = tree
            val parts = path.split('/').filter { it.isNotEmpty() }
            for ((i, part) in parts.withIndex()) {
                f = File(f, part)
                if (i < parts.size - 1) {
                    if (sys.isSymlink(f) || (f.exists() && !f.isDirectory)) sys.deleteTree(f)
                    f.mkdirs()
                    runCatching { sys.chmod(f, 0b111111111) }
                }
            }
            if (sys.isSymlink(f)) sys.deleteTree(f)
            f.writeText(content)
            runCatching { sys.chmod(f, 0b110110110) }
            // system/bin 是給客體直接執行的（例如 sdcard 的替身），要可執行
            if (path.startsWith("system/bin/")) f.setExecutable(true, false)
        }
        profile.apn?.let { addApn(tree, sys, it) }
        for (patch in profile.patches) {
            when (patch) {
                "bluetooth-service" -> DexPatch.enableBluetoothService(File(tree, "system/framework"))
                "apk-native-libs" -> ApkNativeLibs.install(tree, sys, info.abi)
                else -> throw ProfileException("${profile.id}：未知的 patch $patch")
            }
        }
        Magisk.clearMountState(tree)
        // /data/local/tmp 裡的 Magisk 模組 zip：安裝到 data/adb/modules/<id>/
        // （見 Magisk.kt）。沒有模組時不做事。
        Magisk.installPending(tree)
    }

    /**
     * [tree] 底下的相對路徑。路徑中間有符號連結時回傳 null：客體樹裡有指向
     * /system、/vendor 的絕對連結，穿過去會動到主機的檔案。
     */
    private fun safeChild(tree: File, path: String, sys: Sys): File? {
        val parts = path.split('/').filter { it.isNotEmpty() }
        if (parts.isEmpty() || parts.any { it == ".." || it == "." }) throw ProfileException("路徑不合法：$path")
        var f = tree
        for ((i, part) in parts.withIndex()) {
            f = File(f, part)
            if (i < parts.size - 1 && sys.isSymlink(f)) return null
        }
        return f
    }

    private fun keepHal(tree: File, sys: Sys, keep: List<String>) {
        if (keep.isEmpty()) return
        // 32 位元在 system/lib/hw、64 位元在 system/lib64/hw；Treble 映像的
        // gralloc 在 vendor/lib64/hw（SDK 的 ranchu/goldfish 就在那裡），也要掃。
        // Treble 以前 HAL 的實體位置常在 system/vendor/lib/hw；那裡也要
        // 掃，否則 keep-hal 保護不到、delete 又整目錄清掉。留在原地還
        // 不保證 libhardware 找得到，補進 system 路徑是 exposeHal 的事。
        for (p in listOf(
            "system/lib/hw", "system/lib64/hw",
            "system/vendor/lib/hw", "system/vendor/lib64/hw",
            "vendor/lib/hw", "vendor/lib64/hw",
        )) {
            val hw = safeChild(tree, p, sys) ?: continue
            if (sys.isSymlink(hw)) continue
            hw.listFiles()?.filter { f -> keep.none { f.name.startsWith(it) } }?.forEach { sys.deleteTree(it) }
        }
    }

    /**
     * 把只住在 vendor hw 目錄的保留 HAL 補一份進 `system/lib/hw`。
     * keep-hal 只保證檔案不被刪，不保證框架找得到：libhardware 的
     * 搜尋路徑是 `/system/lib/hw` 與 `/vendor/lib/hw`，而客體的
     * `/vendor` 不保證指到 `system/vendor`（ramdisk 已有 vendor
     * 目錄／連結時，init 的 `symlink /system/vendor /vendor` 失敗）。
     * HAL 留在 `system/vendor/lib/hw` 原地，binder 照樣是 null。
     * system 那邊已有同前綴檔案時不覆蓋、不補（原廠變體優先）。
     */
    private fun exposeHal(tree: File, sys: Sys, expose: List<String>) {
        if (expose.isEmpty()) return
        for (lib in listOf("lib", "lib64")) {
            val dest = safeChild(tree, "system/$lib/hw", sys) ?: continue
            if (sys.isSymlink(dest)) continue // 連結已把 system 路徑接到別處
            for (srcPath in listOf("system/vendor/$lib/hw", "vendor/$lib/hw")) {
                val src = safeChild(tree, srcPath, sys) ?: continue
                if (sys.isSymlink(src) || !src.isDirectory) continue
                for (f in src.listFiles() ?: continue) {
                    val prefix = expose.firstOrNull { f.name.startsWith(it) } ?: continue
                    if (dest.listFiles()?.any { it.name.startsWith(prefix) } == true) continue
                    val real = if (sys.isSymlink(f)) resolveGuestLink(tree, f, sys) else f
                    if (real == null || sys.isSymlink(real) || !real.isFile) continue
                    dest.mkdirs()
                    val out = File(dest, f.name)
                    real.inputStream().use { input ->
                        out.outputStream().use { input.copyTo(it) }
                    }
                    out.setReadable(true, false)
                }
            }
        }
    }

    /**
     * 符號連結在客體樹裡的目標（絕對路徑以客體根目錄為準，不跟到
     * 主機的同名路徑）。目標逃出客體樹或讀不到連結時回傳 null。
     */
    private fun resolveGuestLink(tree: File, link: File, sys: Sys): File? {
        val target = sys.readlink(link.path) ?: return null
        val parts = ArrayList<String>()
        if (!target.startsWith("/")) {
            val parent = link.parentFile ?: return null
            val rel = parent.path.removePrefix(tree.path).trim('/')
            if (rel.isNotEmpty()) parts.addAll(rel.split('/'))
        }
        for (part in target.split('/')) {
            when (part) {
                "", "." -> Unit
                ".." -> {
                    if (parts.isEmpty()) return null
                    parts.removeAt(parts.lastIndex)
                }
                else -> parts.add(part)
            }
        }
        var f = tree
        for (part in parts) f = File(f, part)
        return f
    }

    private fun staticWallpaper(tree: File, sys: Sys, info: FirmwareInfo) {
        val f = safeChild(tree, "data/system/wallpaper_info.xml", sys) ?: return
        if (f.exists()) return
        f.parentFile?.mkdirs()
        f.writeText(
            "<?xml version='1.0' encoding='utf-8' standalone='yes' ?>\n" +
                "<wp width=\"${info.width * 2}\" height=\"${info.height}\" name=\"\" " +
                "component=\"android/com.android.internal.service.wallpaper.ImageWallpaper\" />\n"
        )
    }

    /** ramdisk 根目錄的 rc，以及 7.0 起分散在 etc/init 的服務定義。 */
    private fun rcFiles(tree: File, sys: Sys): List<File> {
        val root = tree.listFiles()?.toList() ?: emptyList()
        val etc = listOf("system/etc/init", "system/vendor/etc/init", "vendor/etc/init").flatMap { dir ->
            val d = safeChild(tree, dir, sys)
            if (d == null || sys.isSymlink(d)) emptyList() else d.listFiles()?.toList() ?: emptyList()
        }
        return (root + etc).filter { it.name.endsWith(".rc") && it.name != "init.retrobox.rc" && !sys.isSymlink(it) && it.isFile }
    }

    /** 套用 `[init]` 的 disable／remove／rewrite。改過的檔案再套一次不會有變化。 */
    private fun rewriteRc(tree: File, rc: File, profile: BootProfile) {
        val remove = profile.removeServices.toSet()
        val disable = profile.disableServices.toSet()
        val rewrites = profile.rewrites
        val lines = rc.readText().split('\n')
        val out = ArrayList<String>(lines.size)
        var removing = false
        for ((i, line) in lines.withIndex()) {
            val t = line.trim()
            val words = t.split(' ', '\t').filter { it.isNotEmpty() }
            val first = words.firstOrNull()
            if (first == "on" || first == "service" || first == "import") removing = false
            if (first == "service" && words.getOrNull(1) in remove) removing = true
            if (removing) {
                out.add(if (t.isEmpty() || t.startsWith("#")) line else "# RetroBox: $line")
                continue
            }
            val replacement = rewrites[t]
            out.add(if (replacement != null) "    $replacement" else line)
            if (first == "service" && words.getOrNull(1) in disable && !hasOption(lines, i, "disabled")) {
                out.add("    disabled")
            }
        }
        val text = out.joinToString("\n").trimEnd('\n') + "\n"
        if (text != lines.joinToString("\n")) {
            // 首次改寫前留原廠備份給診斷包 guest-rc/original/
            // （評估匯入原廠 rc 要看真全文）。已有 # RetroBox:
            // 標記代表舊版已改過、原稿已失，不冒充備份。
            val original = lines.joinToString("\n")
            if (!original.contains("# RetroBox:")) {
                runCatching {
                    val rel = rc.relativeTo(tree).path
                    val backup = File(tree, "data/rb-rc-original/$rel")
                    if (!backup.exists()) {
                        backup.parentFile?.mkdirs()
                        backup.writeText(original)
                    }
                }
            }
            rc.writeText(text)
        }
    }

    /** 從第 [start] 行開始的 service 區塊裡有沒有 [option]。 */
    private fun hasOption(lines: List<String>, start: Int, option: String): Boolean {
        for (i in start + 1 until lines.size) {
            val t = lines[i].trim()
            val first = t.split(' ', '\t').first()
            if (first == "on" || first == "service" || first == "import") break
            if (t == option) return true
        }
        return false
    }

    private fun addApn(tree: File, sys: Sys, apn: String) {
        val apns = safeChild(tree, "system/etc/apns-conf.xml", sys) ?: return
        if (!apns.isFile) return
        val text = apns.readText()
        if (text.contains("RetroBox") || !text.contains("</apns>")) return
        apns.writeText(text.replace("</apns>", "  $apn\n</apns>"))
        // 電話資料庫只在第一次建立時讀 apns-conf.xml。
        val db = safeChild(tree, "data/data/com.android.providers.telephony/databases/telephony.db", sys)
        if (db?.exists() == true) sys.deleteTree(db)
    }

    /** 引擎把客體的 /sys 導向這個樹，需要的節點由我們建立。 */
    fun writeSysNodes(tree: File, cpus: Int) {
        val ps = "class/power_supply"
        val cpu = "devices/system/cpu"
        val nodes = linkedMapOf(
            "$ps/ac/type" to "Mains\n",
            "$ps/ac/online" to "1\n",
            // Android 1.1 BatteryService 讀 usb/online（不是 ac/online），
            // 缺了就 Could not open、狀態列電池變問號（diag 20261227-1128）。
            "$ps/usb/type" to "USB\n",
            "$ps/usb/online" to "0\n",
            "$ps/battery/type" to "Battery\n",
            "$ps/battery/status" to "Charging\n",
            "$ps/battery/health" to "Good\n",
            "$ps/battery/present" to "1\n",
            "$ps/battery/capacity" to "100\n",
            "$ps/battery/batt_vol" to "4200\n",
            "$ps/battery/batt_temp" to "250\n",
            "$ps/battery/voltage_now" to "4200000\n",
            "$ps/battery/temp" to "250\n",
            "$ps/battery/technology" to "Li-ion\n",
            "power/wake_lock" to "",
            "power/wake_unlock" to "",
            "power/state" to "",
            // Android 1.1 的 libhardware power_init() 以 O_RDWR 開
            // /sys/android_power/ 下四個節點（acquire_partial/full_wake_lock、
            // release_wake_lock、request_state），任一開失敗就把 errno 存進
            // g_error，set_screen_state 直接回傳它；PMS.setPowerState 只有在
            // Power.setScreenState(true)==0 時才設 mPowerState 的 SCREEN_ON
            // 位（EventLog 的 power_screen_state 在檢查前就寫，diag
            // 20261228-0757 客體有 on=true 卻整場觸控死）。SCREEN_ON 不起來，
            // screenIsOn() 永遠 false，WMS preprocessEvent 把觸控事件
            // （isWakeAbsMovement flags&3==0）與非喚醒鍵全丟。1.6 起改名
            // /sys/power/*（上面三個），故舊名四個一併種好（auto_off_timeout
            // 是 set_last_user_activity_timeout 的目標，同種免失敗紀錄）。
            "android_power/acquire_partial_wake_lock" to "",
            "android_power/acquire_full_wake_lock" to "",
            "android_power/release_wake_lock" to "",
            "android_power/request_state" to "",
            "android_power/auto_off_timeout" to "",
            "class/rfkill/rfkill0/type" to "bluetooth\n",
            "class/rfkill/rfkill0/name" to "bcm4329\n",
            "class/rfkill/rfkill0/state" to "0\n",
            // Android 1.1 藍牙 enableNative 解析 /proc/cpuinfo 的
            // Hardware 行拼出 /sys/module/board_<hw>/parameters/
            // bluetooth_power_on，寫 1 上電、寫 0 下電；節點不存在
            // 就 "Can't open  for write" 整段失敗（diag0950：
            // Unable to turn on Bluetooth）。trout = ADP1/G1；
            // cpuinfo 的 Hardware 行在 GuestRunner 種（sdk<=3）。
            "module/board_trout/parameters/bluetooth_power_on" to "",
            "class/leds/lcd-backlight/brightness" to "255\n",
            "class/leds/button-backlight/brightness" to "0\n",
            "class/leds/keyboard-backlight/brightness" to "0\n",
            "class/timed_output/vibrator/enable" to "0\n",
            "$cpu/present" to "0-${cpus - 1}\n",
            "$cpu/cpu0/cpufreq/scaling_max_freq" to "1000000\n",
            "$cpu/cpu0/cpufreq/cpuinfo_max_freq" to "1000000\n",
            "$cpu/cpu0/cpufreq/stats/time_in_state" to "1000000 1\n",
        )
        // 虛擬網路介面（索引與 MAC 和引擎的 ioctl 一致）。Android 4.x 的
        // NetworkInterface 與 netd 靠這個目錄列舉介面，少了會 NullPointerException。
        fun iface(name: String, index: Int, type: Int, flags: String, mtu: Int, mac: String) {
            val n = "class/net/$name"
            nodes["$n/ifindex"] = "$index\n"
            nodes["$n/type"] = "$type\n"
            nodes["$n/flags"] = "$flags\n"
            nodes["$n/mtu"] = "$mtu\n"
            nodes["$n/address"] = "$mac\n"
            nodes["$n/operstate"] = "up\n"
        }
        iface("lo", 1, 772, "0x9", 65536, "00:00:00:00:00:00")
        iface("eth0", 10, 1, "0x1043", 1500, "02:00:5e:10:00:00")
        // 4.2 起框架的 Wi-Fi 介面叫 wlan0（wifi.interface=wlan0），netd 與
        // NetworkInterface 靠 /sys/class/net 列舉、靠 ioctl 讀位址；少了
        // wlan0，DHCP 後的 setInterfaceConfig／getcfg 就找不到介面。
        // 與 eth0 是同一張虛擬網卡，所以索引與 MAC 相同。
        iface("wlan0", 10, 1, "0x1043", 1500, "02:00:5e:10:00:00")
        iface("rmnet0", 11, 1, "0x1043", 1500, "02:00:5e:10:00:01")
        File(tree, "sys/class/net").listFiles()?.filter { it.name.startsWith("tun") }
            ?.forEach { dir -> dir.listFiles()?.forEach { it.delete() }; dir.delete() }
        for ((path, value) in nodes) {
            val f = File(tree, "sys/$path")
            f.parentFile?.mkdirs()
            f.writeText(value)
        }
    }
}
