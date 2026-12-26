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
