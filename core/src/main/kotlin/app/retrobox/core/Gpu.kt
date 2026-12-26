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
        val cfg = File(system, "$libDir/egl/egl.cfg")
        if (libs != null) {
            if (sdk in 1..15) {
                // 2.x 的 Loader 把 "0 0 tag" 當成它堅持的軟體實作，
                // 兩行共存會讓程式可能拿到 libagl(PixelFlinger) 的
                // config；到 4.0.4 為止只放一行（同原廠 dhd 寫法）。
                cfg.writeText("0 0 emulation\n")
            } else {
                // 4.1 取非 android 的那一個。
                cfg.writeText("0 0 android\n0 1 emulation\n")
            }
        }
    }

    private fun File.siblingInOtherLayout(currentLibDir: String): File? {
        val other = if (currentLibDir == "lib64") "lib" else "lib64"
        val path = absolutePath.replace("/$currentLibDir/", "/$other/")
        return if (path != absolutePath) File(path) else null
    }
}
