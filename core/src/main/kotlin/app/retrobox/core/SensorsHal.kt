package app.retrobox.core

import java.io.File

/**
 * 假 sensors HAL 安裝（profile `sensors-software = true`，HTC 1.6）。
 *
 * 原廠 `sensors.bahamas.so` 被 common 的 keep-hal 清掉（只留
 * gralloc/keystore），SensorService 載不到任何 sensors 模組、
 * SensorManager found sensor: null，system_server 隨後 signal 11
 * 整輪重拉、開機動畫重播（diag 20261227-1657）。已刪的原廠檔
 * keep-hal 留名單也救不回；每次開機前裝自家假 HAL
 * （`sensors.retrobox.so`，源碼 native/sensors/，ro.hardware=retrobox
 * 讓 libhardware 先命中它），一顆靜止加速度計。
 *
 * 沒有函式庫（桌面版／舊 APK）或非 ARM 客體時不動任何檔案。
 */
object SensorsHal {
    private const val MODULE = "sensors.retrobox.so"

    fun install(tree: File, sys: Sys, guestLibs: File?, abi: String) {
        if (!abi.startsWith("armeabi")) return
        val src = guestLibs?.let { File(it, MODULE) }
        if (src?.isFile != true) {
            System.err.println("RetroBox SensorsHal: 沒有 $MODULE，sensors 模組維持缺件")
            return
        }
        // 路徑中間或目錄本身是符號連結時不穿過去（客體樹的絕對連結
        // 會動到主機檔案，見 Tweaks.safeChild）。
        var destDir = tree
        for (part in listOf("system", "lib", "hw")) {
            destDir = File(destDir, part)
            if (sys.isSymlink(destDir)) return
        }
        destDir.mkdirs()
        if (!destDir.isDirectory) return
        val dest = File(destDir, MODULE)
        if (sys.isSymlink(dest)) sys.deleteTree(dest)
        runCatching {
            src.inputStream().use { input ->
                dest.outputStream().use { input.copyTo(it) }
            }
            dest.setReadable(true, false)
        }.onFailure {
            System.err.println("RetroBox SensorsHal: 安裝 $MODULE 失敗：${it.message}")
        }
    }
}
