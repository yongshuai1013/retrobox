package app.retrobox.core

import java.io.File
import java.util.zip.ZipEntry
import java.util.zip.ZipFile

/**
 * 系統 App 的原生函式庫要放在 /system/lib（64 位元映像是 /system/lib64），
 * Android 不會替它們解開 APK。有些 SDK 映像漏裝（4.0 的拼音輸入法，
 * 中文介面一開就當掉；8.0 的 Google priv-app 也有同樣情形）。
 * 這裡只補上 APK 裡有、目標目錄沒有的函式庫，原有檔案一律不動。
 */
object ApkNativeLibs {
    private val ENTRY = Regex("lib/(arm64-v8a|armeabi-v7a|armeabi)/(lib[A-Za-z0-9_+.-]+\\.so)")

    fun install(tree: File, sys: Sys, abi: String) {
        val lib = File(tree, if (abi == "arm64-v8a") "system/lib64" else "system/lib")
        if (sys.isSymlink(File(tree, "system")) || sys.isSymlink(lib) || !lib.isDirectory) return
        for (apk in systemApks(tree, sys)) {
            ZipFile(apk).use { zip ->
                val libs = HashMap<String, ZipEntry>()
                for (entry in zip.entries()) {
                    val (dir, name) = ENTRY.matchEntire(entry.name)?.destructured ?: continue
                    // 韌體自己的 ABI 優先；armeabi 版在 armeabi-v7a 上也能跑，
                    // 32 位元版在 arm64 客體上也能跑（arm64 相容層）。
                    if (dir == abi || ((dir == "armeabi-v7a" || dir == "armeabi") && name !in libs)) libs[name] = entry
                }
                for ((name, entry) in libs) {
                    val out = File(lib, name)
                    if (out.exists() || sys.isSymlink(out)) continue
                    zip.getInputStream(entry).use { input -> out.outputStream().use { input.copyTo(it) } }
                    sys.chmod(out, 420 /* 0644 */)
                }
            }
        }
    }

    private fun systemApks(tree: File, sys: Sys): List<File> = listOf("system/app", "system/priv-app")
        .map { File(tree, it) }
        .filterNot { sys.isSymlink(it) }
        .flatMap { it.listFiles()?.toList().orEmpty() }
        .filter { it.name.endsWith(".apk") && !sys.isSymlink(it) && it.isFile }
}
