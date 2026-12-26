package app.retrobox.core

import java.io.File

/**
 * 軟體 keymaster 安裝（profile `keystore-software = true`，4.2–4.4）。
 *
 * 原廠平台變體（如 Nexus 4 的 `keystore.msm8960.so`）是 TEE 模組，
 * open 時開 `/dev/qseecom` 失敗，keystore 守護行程 exit 1 被 init
 * 每 5 秒重拉，`android.security.keystore` 永遠不註冊。common 的
 * keep-hal／expose-hal 只保證檔案在，不保證能用；這裡照 AE-Plus
 * 「keystore 只留 default、其餘變體停用」的形狀：每次開機前把
 * 非 `default`／`retrobox` 的 keystore／keymaster 變體刪掉，
 * 再裝自家軟體 keymaster（`keystore.retrobox.so`，源碼
 * native/keystore/，ro.hardware=retrobox 讓 libhardware 先命中它）。
 *
 * 沒有函式庫（桌面版／舊 APK）或非 ARM 客體時不動任何檔案：
 * 停用原廠變體卻沒替代品，守護行程一樣 exit，只是換個理由。
 */
object KeystoreHal {
    private const val MODULE = "keystore.retrobox.so"
    private val HW_DIRS = listOf(
        "system/lib/hw", "system/vendor/lib/hw", "vendor/lib/hw",
    )

    fun install(tree: File, sys: Sys, guestLibs: File?, abi: String) {
        if (!abi.startsWith("armeabi")) return
        val src = guestLibs?.let { File(it, MODULE) }
        if (src?.isFile != true) {
            System.err.println("RetroBox KeystoreHal: 沒有 $MODULE，保留原廠 keystore 模組")
            return
        }
        for (rel in HW_DIRS) {
            val dir = safeDir(tree, rel, sys) ?: continue
            for (f in dir.listFiles() ?: continue) {
                if (isTeeVariant(f.name)) sys.deleteTree(f)
            }
        }
        val destDir = safeDir(tree, "system/lib/hw", sys, create = true) ?: return
        val dest = File(destDir, MODULE)
        if (sys.isSymlink(dest)) sys.deleteTree(dest)
        runCatching {
            src.inputStream().use { input ->
                dest.outputStream().use { input.copyTo(it) }
            }
            dest.setReadable(true, false)
        }.onFailure {
            System.err.println("RetroBox KeystoreHal: 安裝 $MODULE 失敗：${it.message}")
        }
    }

    /** keystore／keymaster 的平台變體（TEE 模組）；default 與自家模組留下。 */
    private fun isTeeVariant(name: String): Boolean {
        if (!name.endsWith(".so")) return false
        val cls = name.substringBefore('.')
        if (cls != "keystore" && cls != "keymaster") return false
        val variant = name.removeSuffix(".so").substringAfter('.', "")
        return variant != "default" && variant != "retrobox"
    }

    /**
     * [tree] 底下的目錄；路徑中間或目錄本身是符號連結時回傳 null
     * （客體樹的絕對連結穿過去會動到主機檔案，見 Tweaks.safeChild）。
     */
    private fun safeDir(tree: File, rel: String, sys: Sys, create: Boolean = false): File? {
        var f = tree
        for (part in rel.split('/')) {
            f = File(f, part)
            if (sys.isSymlink(f)) return null
        }
        if (create) f.mkdirs()
        return if (f.isDirectory) f else null
    }
}
