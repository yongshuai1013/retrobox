package app.retrobox.core

import app.retrobox.core.boot.BootProfiles
import java.io.File
import java.io.IOException
import java.nio.file.Files

/** GPU 加速需要的檔案。 */
data class GpuConfig(
    /** 主機渲染器（librbgl.so），用手機的 EGL／GLES 執行客體的 GL 指令。 */
    val renderer: File,
    /** 放進客體的 emugl 函式庫所在資料夾。 */
    val guestLibs: File,
)

/**
 * GPU 加速：客體改用 emugl 的 EGL／GLES／gralloc（Android 模擬器的 GPU 模擬），
 * 指令經 /dev/socket/rbgl 送給主機渲染器，合成畫面寫回客體的 framebuffer 檔。
 */
object Gpu {
    /** 由啟動設定決定（客體函式庫以 4.1 的介面編譯，2.3–4.1 適用）。 */
    fun supported(info: FirmwareInfo): Boolean = info.profile?.gpu == true

    /** 渲染器監聽的 socket（客體看到的是 /dev/socket/rbgl）。 */
    fun socket(paths: GuestPaths) = File(paths.tree, "dev/socket/rbgl")

    /** 放進 system/ 下的位置。 */
    val GUEST_FILES = linkedMapOf(
        "libEGL_emulation.so" to "lib/egl",
        "libGLESv1_CM_emulation.so" to "lib/egl",
        "libGLESv2_emulation.so" to "lib/egl",
        "librbglcommon.so" to "lib",
        "librbgl_rc.so" to "lib",
        "librbgl_enc1.so" to "lib",
        "librbgl_enc2.so" to "lib",
        "gralloc.retrobox.so" to "lib/hw",
    )

    /**
     * 安裝 GPU 函式庫；[libs] 為 null 時移除（回到軟體繪圖）。每次開機前呼叫，冪等。
     * [abi64] 為 true 時裝到 lib64（64 位元映像的慣例路徑）。
     *
     * 不支援 GPU 的客體（profile 沒開 gpu，如 8.0）完全不碰：它們的
     * egl.cfg／vendor EGL 是映像自己的（SwiftShader 等），改寫或清掉
     * 都會弄壞圖形；而且 8.0 樹的 system/vendor 是指向 /vendor 的
     * 絕對符號連結，宿主跟過去寫就是寫手機真的 /vendor，唯讀回
     * EROFS，未攔截時開機在 init 前就死。
     *
     * 所有寫入／刪除都先逐段檢查符號連結並確認 canonical 路徑還在
     * 客體樹內（見 [safeTarget]／[safeDir]），任一檔案失敗只記錄
     * 並降級（egl.cfg 退回軟體實作），不往外丟例外擋開機。
     */
    fun install(system: File, libs: File?, abi64: Boolean = false, sdk: Int = 0) {
        val profile = if (sdk > 0) runCatching { BootProfiles.forSdk(sdk) }.getOrNull() else null
        if (profile != null && !profile.gpu) return
        // sdk 不明／無 profile 時，沒給函式庫就當不支援、不碰；
        // 明確給了函式庫才照呼叫端意圖安裝。
        if (profile == null && libs == null) return

        val tree = system.absoluteFile.parentFile
        if (tree == null) {
            log("找不到客體樹（system=$system），跳過 GPU 安裝")
            return
        }
        val libDir = if (abi64) "lib64" else "lib"
        val otherLibDir = if (abi64) "lib" else "lib64"
        purgeVendorEgl(tree, keepEmulation = libs != null)

        var failed = false
        for ((name, dir) in GUEST_FILES) {
            if (libs == null) {
                // 兩種佈局都清（換韌體時殘留的另一份也要拿掉）。
                for (layout in listOf(libDir, otherLibDir)) {
                    deleteSafe(tree, "system/${dir.replaceFirst("lib", layout)}/$name")
                }
                continue
            }
            val rel = "system/${dir.replaceFirst("lib", libDir)}/$name"
            val target = safeTarget(tree, rel)
            if (target == null) {
                log("跳過 $rel：路徑含符號連結或逃出客體樹")
                failed = true
                continue
            }
            try {
                val parent = target.parentFile
                parent?.mkdirs()
                if (parent?.isDirectory != true) throw IOException("無法建立目錄 $parent")
                // 目標本身是連結時先解除連結再寫，絕不穿過去寫連結的目標。
                if (Files.isSymbolicLink(target.toPath())) target.delete()
                File(libs, name).copyTo(target, overwrite = true)
                target.setReadable(true, false)
            } catch (e: IOException) {
                log("安裝 $rel 失敗，降級軟體繪圖：${e.message}")
                failed = true
            } catch (e: SecurityException) {
                log("安裝 $rel 失敗，降級軟體繪圖：${e.message}")
                failed = true
            }
        }

        // egl.cfg 每次開機重寫所有 loader 可能讀的位置：4.4 的 loader
        // 先看 /vendor/lib/egl/egl.cfg，舊樹那裡留著原廠 adreno 條目時
        // SF 就載原廠驅動開 kgsl 失敗 abort，system 那份寫對也沒用。
        // 不用重新匯入：開機期把每份 cfg 都對齊目前模式。
        // 任一函式庫沒裝好時 cfg 退回軟體實作，寧可沒加速也要能開機。
        val text = when {
            libs == null || failed -> "0 0 android\n"
            sdk in 1..15 -> "0 0 emulation\n"
            else -> "0 0 android\n0 1 emulation\n"
        }
        val cfgPaths = listOf(
            "system/$libDir/egl/egl.cfg",
            "system/vendor/$libDir/egl/egl.cfg",
            "vendor/$libDir/egl/egl.cfg",
            "vendor/lib/egl/egl.cfg",
            "vendor/lib64/egl/egl.cfg",
        ).distinct()
        for (rel in cfgPaths) {
            val cfg = safeTarget(tree, rel)
            if (cfg == null) {
                // 例如 system/vendor -> /vendor：宿主跟過去是手機的
                // /vendor，跳過；同一份檔案若在樹內有實體路徑，
                // 上面 vendor/... 那條會寫到。
                log("跳過 $rel：路徑含符號連結或逃出客體樹")
                continue
            }
            if (cfg.parentFile?.isDirectory != true) continue
            try {
                if (Files.isSymbolicLink(cfg.toPath())) cfg.delete()
                cfg.writeText(text)
            } catch (e: IOException) {
                log("寫入 $rel 失敗，略過：${e.message}")
            } catch (e: SecurityException) {
                log("寫入 $rel 失敗，略過：${e.message}")
            }
        }
    }

    /**
     * 4.4 的 EGL Loader 不讀 egl.cfg，改掃 /vendor/lib/egl 與
     * /system/lib/egl 目錄取第一個 lib{EGL,GLES*}_*.so（只跳過
     * libGLES_android）。舊樹留著原廠 adreno 時 SF 就載它開 kgsl
     * 失敗 abort。每次開機清掉非 android／emulation 的 EGL 驅動，
     * 舊樹不用重新匯入；GPU 關時 emulation 也清，走軟體路。
     */
    private fun purgeVendorEgl(tree: File, keepEmulation: Boolean) {
        val pattern = Regex("^lib(EGL|GLES|GLESv1_CM|GLESv2)(_.*)?\\.so$")
        val dirs = listOf(
            "system/lib/egl", "system/lib64/egl",
            "system/vendor/lib/egl", "system/vendor/lib64/egl",
            "vendor/lib/egl", "vendor/lib64/egl",
        )
        for (rel in dirs) {
            // 任一段（含目錄本身）是符號連結就跳過，避免穿到宿主同名
            // 路徑；目錄本身是連結時其目標會以另一條實體路徑被掃到。
            val dir = safeDir(tree, rel) ?: continue
            if (!dir.isDirectory) continue
            for (f in dir.listFiles() ?: continue) {
                if (!pattern.matches(f.name)) continue
                if (f.name == "libGLES_android.so") continue
                if (keepEmulation && f.name.endsWith("_emulation.so")) continue
                // delete 只解除連結本身、不跟隨，連結指向宿主也安全。
                f.delete()
            }
        }
    }

    private fun deleteSafe(tree: File, rel: String) {
        val target = safeTarget(tree, rel) ?: return
        try {
            target.delete()
        } catch (e: SecurityException) {
            log("刪除 $rel 失敗，略過：${e.message}")
        }
    }

    /**
     * [tree] 底下相對路徑 [rel] 的檔案，前提是父目錄鏈逐段都不是
     * 符號連結、且父目錄的 canonical 路徑還在樹內；不合回傳 null。
     * 最後一段（檔案本身）可以是連結：呼叫端寫入前先解除連結，
     * 刪除也只解除連結，都不會穿到連結目標。
     */
    private fun safeTarget(tree: File, rel: String): File? {
        val parts = rel.split('/').filter { it.isNotEmpty() }
        if (parts.isEmpty() || parts.any { it == ".." || it == "." }) return null
        var f = tree
        for ((i, part) in parts.withIndex()) {
            f = File(f, part)
            if (i < parts.size - 1 && Files.isSymbolicLink(f.toPath())) return null
        }
        val parent = f.parentFile ?: return null
        return if (withinTree(tree, parent)) f else null
    }

    /** 同 [safeTarget]，但目錄本身是符號連結也跳過。 */
    private fun safeDir(tree: File, rel: String): File? {
        val dir = safeTarget(tree, rel) ?: return null
        if (Files.isSymbolicLink(dir.toPath())) return null
        return if (withinTree(tree, dir)) dir else null
    }

    /** [f] 的 canonical 路徑是否還在 [tree] 底下（樹本身也算）。 */
    private fun withinTree(tree: File, f: File): Boolean {
        val treePath = runCatching { tree.canonicalFile.path }.getOrNull() ?: return false
        val path = runCatching { f.canonicalFile.path }.getOrNull() ?: return false
        return path == treePath || path.startsWith(treePath + File.separator)
    }

    private fun log(message: String) {
        System.err.println("RetroBox Gpu: $message")
    }
}
