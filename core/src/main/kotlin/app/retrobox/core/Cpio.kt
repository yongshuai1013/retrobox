package app.retrobox.core

import java.io.File
import java.io.IOException
import java.io.OutputStream

/** Linux dev_t 的主/次編號拆解（與核心 macros MAJOR/MINOR 相同）。 */
internal fun devMajor(dev: Long): Int =
    (((dev shr 8) and 0xfff) or ((dev shr 32) and 0xfffff000.toLong())).toInt()

internal fun devMinor(dev: Long): Int =
    (((dev and 0xff) or ((dev shr 12) and 0xffffff00.toLong()))).toInt()

/** 反向：主/次編號 → dev_t。 */
internal fun makedev(major: Int, minor: Int): Long =
    ((major and 0xfff).toLong() shl 8) or
        ((minor and 0xff).toLong()) or
        ((minor.toLong() and 0xffffff00L) shl 12) or
        ((major.toLong() and 0xfffff000L) shl 32)

/**
 * cpio newc（070701）寫入器：[Ramdisk.extract] 的反向操作，供分區備份用。
 * 條目順序由呼叫端決定；目錄的內容要自己在它之後列出（與一般 cpio 相同）。
 * 檔案內容直接串流讀入，不經過記憶體。
 */
object Cpio {
    class Entry(
        /** 相對路徑，如 "init.rc"、"etc/hosts"。 */
        val name: String,
        val file: File,
        val stat: Stat,
        /** 客體視角的 uid/gid（見 FileOwners）。 */
        val uid: Int,
        val gid: Int,
        /** 符號連結目標；非連結時 null。 */
        val linkTarget: String?,
    )

    fun write(entries: List<Entry>, out: OutputStream) {
        var ino = 1
        var written = 0L
        val buf = ByteArray(65536)

        fun emit(bytes: ByteArray) {
            out.write(bytes)
            written += bytes.size
        }

        fun pad4() {
            val pad = (4 - written % 4) % 4
            if (pad > 0) emit(ByteArray(pad.toInt()))
        }

        fun header(name: String, e: Entry?, size: Long, inoValue: Int) {
            val nameBytes = name.toByteArray(Charsets.UTF_8)
            val sb = StringBuilder(110)
            sb.append("070701")
            fun field(v: Long) {
                val s = v.toString(16)
                for (i in s.length until 8) sb.append('0')
                sb.append(s)
            }
            field(inoValue.toLong())
            field((e?.stat?.mode ?: 0x4000).toLong() and 0xffffffffL)
            field((e?.uid ?: 0).toLong() and 0xffffffffL)
            field((e?.gid ?: 0).toLong() and 0xffffffffL)
            field((e?.stat?.nlink ?: 1).toLong())
            field((e?.stat?.mtime ?: 0).toLong())
            field(size)
            field(0) // devMajor
            field(0) // devMinor
            field(if (e == null) 0L else devMajor(e.stat.rdev).toLong())
            field(if (e == null) 0L else devMinor(e.stat.rdev).toLong())
            field((nameBytes.size + 1).toLong())
            field(0) // check
            emit(sb.toString().toByteArray(Charsets.US_ASCII))
            emit(nameBytes)
            emit(byteArrayOf(0))
            pad4()
        }

        for (entry in entries) {
            val type = entry.stat.mode and 0xF000
            when (type) {
                0x4000 -> header(entry.name, entry, 0, ino++)
                0xA000 -> {
                    val target = entry.linkTarget?.toByteArray(Charsets.UTF_8)
                        ?: throw IOException("符號連結讀不到目標：${entry.file}")
                    header(entry.name, entry, target.size.toLong(), ino++)
                    emit(target)
                    pad4()
                }
                0x8000 -> {
                    header(entry.name, entry, entry.stat.size, ino++)
                    entry.file.inputStream().use { input ->
                        var left = entry.stat.size
                        while (left > 0) {
                            val n = input.read(buf, 0, minOf(left, buf.size.toLong()).toInt())
                            if (n < 0) throw IOException("檔案截短：${entry.file}")
                            emit(buf.copyOf(n))
                            left -= n
                        }
                    }
                    pad4()
                }
                // 裝置節點、fifo 等：只寫表頭（內容長度 0），還原端會略過或以 rdev 重建。
                else -> header(entry.name, entry, 0, ino++)
            }
        }
        // 結尾條目
        val trailer = "TRAILER!!!"
        val sb = StringBuilder(110)
        sb.append("070701")
        repeat(11) { sb.append("00000000") }
        sb.append("0000000b") // namesize = 11（含結尾 NUL）
        repeat(1) { sb.append("00000000") }
        emit(sb.toString().toByteArray(Charsets.US_ASCII))
        emit(trailer.toByteArray(Charsets.US_ASCII))
        emit(byteArrayOf(0))
        pad4()
        // 補齊到 512 位元組區塊（cpio 慣例；Ramdisk.extract 不要求，但保持標準）
        val tail = (512 - written % 512) % 512
        if (tail > 0) emit(ByteArray(tail.toInt()))
    }
}
