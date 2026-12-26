package app.retrobox.core

import java.io.File
import java.io.IOException
import java.io.InputStream
import java.io.RandomAccessFile

/**
 * 舊版 Android 模擬器的 system.img（Android 1.x–3.x、4.0）：mkyaffs2image 產生的
 * YAFFS2，每筆是 2048 位元組資料加 64 位元組 spare，物件標頭與檔案內容依序排列，
 * 走一次就能解完。
 */
object Yaffs2 {
    private const val CHUNK = 2048
    private const val SPARE = 64
    private const val ROOT_ID = 1L
    private const val SEQUENCE = 0x1000L

    private const val FILE = 1L
    private const val SYMLINK = 2L
    private const val DIRECTORY = 3L
    private const val HARDLINK = 4L

    /** [head] 至少要有第一筆（2112 位元組）：根目錄的標頭與它的 tags。 */
    fun matches(head: ByteArray): Boolean = head.size >= CHUNK + SPARE &&
        head.u32(0) == DIRECTORY && head.u32(CHUNK) == SEQUENCE &&
        head.u32(CHUNK + 4) == ROOT_ID && head.u32(CHUNK + 8) == 0L

    private class Entry(val file: File, val mode: Int, val size: Long, val type: Long)

    /** 解到 [dest]，回傳檔案數。 */
    fun extract(input: InputStream, dest: File, sys: Sys, progress: (Int) -> Unit = {}): Int {
        if (!dest.isDirectory && !dest.mkdirs()) throw IOException("無法建立 $dest")
        val objects = HashMap<Long, Entry>()
        objects[ROOT_ID] = Entry(dest, 493 /* 0755 */, 0, DIRECTORY)
        val hardlinks = ArrayList<Pair<File, Long>>()
        val record = ByteArray(CHUNK + SPARE)
        var open: RandomAccessFile? = null
        var openId = 0L
        var count = 0
        try {
            while (input.readUpTo(record) == record.size) {
                val objectId = record.u32(CHUNK + 4) and 0x0fffffffL
                val chunkId = record.u32(CHUNK + 8)
                if (record.u32(CHUNK) == 0xffffffffL) continue
                if (chunkId != 0L && chunkId and 0x80000000L == 0L) {
                    // 檔案內容。
                    val entry = objects[objectId] ?: throw IOException("YAFFS2：資料區塊沒有對應的檔案")
                    if (entry.type != FILE) continue
                    if (openId != objectId) {
                        open?.close()
                        open = RandomAccessFile(entry.file, "rw")
                        openId = objectId
                    }
                    val offset = (chunkId - 1) * CHUNK
                    val length = minOf(record.u32(CHUNK + 12), CHUNK.toLong(), entry.size - offset).toInt()
                    if (length > 0) {
                        open!!.seek(offset)
                        open.write(record, 0, length)
                    }
                    continue
                }
                // 物件標頭。
                if (objectId == ROOT_ID) continue
                val type = record.u32(0)
                val parent = objects[record.u32(4)]?.takeIf { it.type == DIRECTORY }
                    ?: throw IOException("YAFFS2：找不到上層目錄")
                val name = cString(record, 10, 256)
                if (name.isEmpty() || name == "." || name == ".." || name.contains('/')) {
                    throw IOException("YAFFS2：檔名異常")
                }
                val mode = record.u32(268).toInt()
                val size = if (type == FILE) record.u32(292) else 0
                if (size > 512L shl 20) throw IOException("YAFFS2：檔案過大")
                val target = File(parent.file, name)
                if (sys.isSymlink(target)) sys.deleteTree(target)
                when (type) {
                    DIRECTORY -> if (!target.isDirectory && !target.mkdirs()) throw IOException("無法建立 $target")
                    FILE -> {
                        RandomAccessFile(target, "rw").use { it.setLength(size) }
                        progress(++count)
                    }
                    SYMLINK -> {
                        if (target.exists()) sys.deleteTree(target)
                        sys.symlink(cString(record, 300, 160), target)
                    }
                    HARDLINK -> hardlinks.add(target to record.u32(296))
                }
                if (openId == objectId) {
                    open?.close()
                    open = null
                    openId = 0
                }
                objects[objectId] = Entry(target, mode, size, type)
            }
        } finally {
            open?.close()
        }
        for ((target, id) in hardlinks) {
            val source = objects[id] ?: continue
            if (source.type == FILE) {
                source.file.copyTo(target, overwrite = true)
                sys.chmod(target, (source.mode and 511) or 128)
            }
        }
        // 權限最後再設：唯讀目錄要等內容寫完。
        for ((id, e) in objects) {
            if (id == ROOT_ID) continue
            when (e.type) {
                DIRECTORY -> sys.chmod(e.file, (e.mode and 511) or 448)
                FILE -> sys.chmod(e.file, (e.mode and 511) or 128)
            }
        }
        if (count == 0) throw IOException("YAFFS2：映像裡沒有檔案")
        return count
    }

    private fun cString(data: ByteArray, offset: Int, max: Int): String {
        var end = offset
        while (end < offset + max && data[end] != 0.toByte()) end++
        return String(data, offset, end - offset, Charsets.UTF_8)
    }
}
