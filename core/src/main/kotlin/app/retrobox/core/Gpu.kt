package app.retrobox.core

import java.io.File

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
     */
    fun install(system: File, libs: File?, abi64: Boolean = false, sdk: Int = 0) {
        val libDir = if (abi64) "lib64" else "lib"
        purgeVendorEgl(system, keepEmulation = libs != null)
        for ((name, dir) in GUEST_FILES) {
            val target = File(File(system, dir.replaceFirst("lib", libDir)), name)
            if (libs == null) {
                target.delete()
                // 順手清掉另一種佈局殘留的檔案(換韌體時用)。
                target.siblingInOtherLayout(libDir)?.delete()
                continue
            }
            target.parentFile?.mkdirs()
            File(libs, name).copyTo(target, overwrite = true)
            target.setReadable(true, false)
        }
        // egl.cfg 每次開機重寫所有 loader 可能讀的位置：4.4 的 loader
        // 先看 /vendor/lib/egl/egl.cfg，舊樹那裡留著原廠 adreno 條目時
        // SF 就載原廠驅動開 kgsl 失敗 abort，system 那份寫對也沒用。
        // 不用重新匯入：開機期把每份 cfg 都對齊目前模式。
        val text = when {
            libs == null -> "0 0 android\n"
            sdk in 1..15 -> "0 0 emulation\n"
            else -> "0 0 android\n0 1 emulation\n"
        }
        val tree = system.parentFile
        for (rel in listOf(
            "$libDir/egl/egl.cfg",
            "vendor/$libDir/egl/egl.cfg",
        )) {
            val cfg = File(system, rel)
            if (cfg.parentFile?.isDirectory == true) cfg.writeText(text)
        }
        if (tree != null) {
            for (rel in listOf("vendor/$libDir/egl/egl.cfg", "vendor/lib/egl/egl.cfg", "vendor/lib64/egl/egl.cfg")) {
                val cfg = File(tree, rel)
                if (cfg.parentFile?.isDirectory == true && !java.nio.file.Files.isSymbolicLink(cfg.parentFile.toPath())) {
                    cfg.writeText(text)
                }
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
    private fun purgeVendorEgl(system: File, keepEmulation: Boolean) {
        val tree = system.parentFile ?: return
        val pattern = Regex("^lib(EGL|GLES|GLESv1_CM|GLESv2)(_.*)?\\.so$")
        val dirs = listOf(
            File(system, "lib/egl"), File(system, "lib64/egl"),
            File(system, "vendor/lib/egl"), File(system, "vendor/lib64/egl"),
            File(tree, "vendor/lib/egl"), File(tree, "vendor/lib64/egl"),
        )
        for (dir in dirs) {
            // 中間層是符號連結就跳過，避免穿到宿主同名路徑；
            // 目錄本身是連結時其目標會以另一條路徑被掃到。
            var cur = tree
            var linked = false
            for (part in dir.path.removePrefix(tree.path).trim('/').split('/')) {
                cur = File(cur, part)
                if (java.nio.file.Files.isSymbolicLink(cur.toPath())) { linked = true; break }
            }
            if (linked || !dir.isDirectory) continue
            for (f in dir.listFiles() ?: continue) {
                if (!pattern.matches(f.name)) continue
                if (f.name == "libGLES_android.so") continue
                if (keepEmulation && f.name.endsWith("_emulation.so")) continue
                f.delete()
            }
        }
    }

    private fun File.siblingInOtherLayout(currentLibDir: String): File? {
        val other = if (currentLibDir == "lib64") "lib" else "lib64"
        val path = absolutePath.replace("/$currentLibDir/", "/$other/")
        return if (path != absolutePath) File(path) else null
    }
}
