package app.retrobox.core

import java.io.BufferedInputStream
import java.io.FilterInputStream
import java.io.IOException
import java.io.InputStream
import java.util.zip.GZIPInputStream
import java.util.zip.ZipInputStream

/**
 * 串流走訪壓縮檔（zip、tar.gz、tar，可巢狀），不需要先把內層解到磁碟。
 * Google 原廠映像是 tgz／zip 裡再包一個 image-*.zip。
 */
object Archives {
    private const val MAX_DEPTH = 4

    /** [handler] 回傳 false 代表已經拿到需要的東西，停止走訪。 */
    fun walk(input: InputStream, handler: (name: String, data: InputStream) -> Boolean) {
        walk(input, "", 0, handler)
    }

    private fun isArchive(name: String): Boolean {
        val n = name.lowercase()
        return n.endsWith(".zip") || n.endsWith(".tgz") || n.endsWith(".tar.gz") || n.endsWith(".tar")
    }

    private fun walk(input: InputStream, name: String, depth: Int, handler: (String, InputStream) -> Boolean): Boolean {
        val src = BufferedInputStream(input, 65536)
        src.mark(512)
        val head = ByteArray(512)
        val n = src.readUpTo(head)
        src.reset()
        return when {
            n >= 4 && head[0] == 'P'.code.toByte() && head[1] == 'K'.code.toByte() &&
                head[2] == 3.toByte() && head[3] == 4.toByte() -> walkZip(src, depth, handler)
            n >= 2 && head[0] == 0x1f.toByte() && head[1] == 0x8b.toByte() ->
                walk(GZIPInputStream(src, 65536), name, depth, handler)
            n >= 265 && String(head, 257, 5, Charsets.ISO_8859_1) == "ustar" -> walkTar(src, depth, handler)
            else -> throw IOException("不認得的檔案格式${if (name.isEmpty()) "" else "：$name"}（需要 zip 或 tgz）")
        }
    }

    private fun entry(name: String, data: InputStream, depth: Int, handler: (String, InputStream) -> Boolean): Boolean {
        val keepOpen = object : FilterInputStream(data) {
            override fun close() {}
        }
        return if (isArchive(name) && depth < MAX_DEPTH) walk(keepOpen, name, depth + 1, handler)
        else handler(name, keepOpen)
    }

    private fun walkZip(src: InputStream, depth: Int, handler: (String, InputStream) -> Boolean): Boolean {
        val zip = ZipInputStream(src)
        while (true) {
            val e = zip.nextEntry ?: return true
            if (e.isDirectory) continue
            if (!entry(e.name, zip, depth, handler)) return false
        }
    }

    private fun walkTar(src: InputStream, depth: Int, handler: (String, InputStream) -> Boolean): Boolean {
        val h = ByteArray(512)
        var longName: String? = null
        while (true) {
            if (src.readUpTo(h) < 512 || h.isZero(512)) return true
            fun str(off: Int, len: Int): String {
                var end = off
                while (end < off + len && h[end] != 0.toByte()) end++
                return String(h, off, end - off, Charsets.UTF_8)
            }
            val size = str(124, 12).trim().ifEmpty { "0" }.toLong(8)
            val type = h[156].toInt().toChar()
            val pad = (512 - size % 512) % 512
            if (type == 'L' || type == 'x') {
                if (size > 65536) throw IOException("tar 標頭異常")
                val meta = ByteArray(size.toInt())
                src.readFully(meta)
                src.skipFully(pad)
                val text = String(meta, Charsets.UTF_8)
                longName = if (type == 'L') text.trimEnd('\u0000')
                else text.lines().firstOrNull { it.contains(" path=") }?.substringAfter(" path=")
                continue
            }
            val prefix = str(345, 155)
            val name = longName ?: if (prefix.isEmpty()) str(0, 100) else "$prefix/${str(0, 100)}"
            longName = null
            val body = BoundedInputStream(src, size)
            if (type == '0' || type == '\u0000') {
                if (!entry(name, body, depth, handler)) return false
            }
            src.skipFully(body.remaining + pad)
        }
    }

    private class BoundedInputStream(private val src: InputStream, var remaining: Long) : InputStream() {
        override fun read(): Int {
            if (remaining <= 0) return -1
            val b = src.read()
            if (b >= 0) remaining--
            return b
        }

        override fun read(b: ByteArray, off: Int, len: Int): Int {
            if (remaining <= 0) return -1
            val n = src.read(b, off, minOf(len.toLong(), remaining).toInt())
            if (n > 0) remaining -= n
            return n
        }
    }
}
