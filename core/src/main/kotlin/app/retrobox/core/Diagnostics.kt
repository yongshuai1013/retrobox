package app.retrobox.core

import java.io.File
import java.io.OutputStream
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

/** 把開機紀錄打包成 zip，方便在實機上回報問題。 */
object Diagnostics {
    private const val PRIORITIES = "??VDIWEF"

    /** 客體 /dev/log 的格式：[優先權][標籤\0][訊息\0]。 */
    fun decodeLog(data: ByteArray, out: StringBuilder) {
        var i = 0
        while (i < data.size) {
            val p = data[i].toInt()
            if (p !in 2..7) {
                i++
                continue
            }
            val j = data.indexOf0(i + 1)
            if (j < 0) break
            val k = data.indexOf0(j + 1)
            if (k < 0) break
            val tag = String(data, i + 1, j - i - 1, Charsets.UTF_8)
            for (line in String(data, j + 1, k - j - 1, Charsets.UTF_8).trimEnd('\n').split('\n')) {
                out.append(PRIORITIES[p]).append('/').append(tag).append(": ").append(line).append('\n')
            }
            i = k + 1
        }
    }

    private fun ByteArray.indexOf0(from: Int): Int {
        for (i in from until size) if (this[i] == 0.toByte()) return i
        return -1
    }

    fun write(paths: GuestPaths, header: String, out: OutputStream) {
        ZipOutputStream(out).use { zip ->
            fun put(name: String, data: ByteArray) {
                zip.putNextEntry(ZipEntry(name))
                zip.write(data)
                zip.closeEntry()
            }
            val info = if (paths.info.isFile) paths.info.readText() else "（尚未匯入韌體）\n"
            put("info.txt", "$header\n$info".toByteArray())
            paths.run.listFiles()?.filter { it.isFile && it.name != "flip" }?.forEach {
                put("run/${it.name}", tail(it))
            }
            for (name in listOf("main", "system", "radio")) {
                val f = File(paths.tree, "dev/log/$name")
                if (!f.isFile) continue
                val text = StringBuilder()
                decodeLog(tail(f), text)
                put("logcat-$name.txt", text.toString().toByteArray())
            }
            // native 崩潰現場：哪個 .so、pc 與 backtrace 都在這裡（壁紙 engine 閃退就靠它定位）。
            File(paths.tree, "data/tombstones").listFiles()
                ?.filter { it.isFile }?.sortedBy { it.name }
                ?.forEach { put("tombstones/${it.name}", tail(it)) }
            // recovery（TWRP）現場：/tmp/recovery.log 是 TWRP 自己的紀錄，
            // /etc/twrp.fstab 在不在決定它認不認得各分區。存在性清單一律寫
            // （連同我們種的 fstab.retrobox、/sbin/sh、permissive.sh），
            // 缺件也明說，免得「檔案不存在」跟「舊版 diag 沒收」分不清；
            // 檔案在的話本體一併打包。
            val recoveryLog = File(paths.recovery, "tmp/recovery.log")
            val twrpFstab = File(paths.recovery, "etc/twrp.fstab")
            // 連結判讀不用 java.nio.file（minSdk 25 沒有）：父目錄先 canonical
            // 化，葉子路徑跟 canonical 路徑不同就是葉子本身是連結。
            fun describe(f: File): String {
                val target = runCatching {
                    val parent = f.absoluteFile.parentFile?.canonicalFile
                    val leaf = if (parent != null) File(parent, f.name) else f.absoluteFile
                    if (leaf.absolutePath != f.canonicalPath) f.canonicalPath else null
                }.getOrNull()
                return when {
                    target != null -> "symlink -> $target" +
                        if (f.isFile) " (${f.length()} bytes)" else " (dangling)"
                    f.isFile -> "present (${f.length()} bytes)"
                    f.exists() -> "present (not a regular file)"
                    else -> "missing"
                }
            }
            put("recovery-info.txt", buildString {
                append("tmp/recovery.log: ").append(describe(recoveryLog)).append('\n')
                append("etc/twrp.fstab: ").append(describe(twrpFstab)).append('\n')
                append("fstab.retrobox: ")
                    .append(describe(File(paths.recovery, "fstab.retrobox"))).append('\n')
                append("sbin/sh: ")
                    .append(describe(File(paths.recovery, "sbin/sh"))).append('\n')
                append("sbin/permissive.sh: ")
                    .append(describe(File(paths.recovery, "sbin/permissive.sh"))).append('\n')
            }.toByteArray())
            if (recoveryLog.isFile) put("recovery/tmp/recovery.log", tail(recoveryLog))
            if (twrpFstab.isFile) put("recovery/etc/twrp.fstab", tail(twrpFstab))
        }
    }

    private fun tail(f: File, limit: Int = 2 shl 20): ByteArray {
        val len = f.length()
        f.inputStream().use { s ->
            if (len > limit) s.skip(len - limit)
            return s.readBytes()
        }
    }
}
