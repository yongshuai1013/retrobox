package app.retrobox.core

import java.io.File
import java.io.IOException
import java.io.RandomAccessFile

/**
 * GPT 磁碟映像的分割區表。
 *
 * 較新的 Google SDK 映像（如 API 26 google_apis arm64，r03）裡的 system.img /
 * vendor.img 不再是裸的 ext4 分割區映像，而是帶保護 MBR 的 GPT 磁碟映像：
 * 第一個分割區從 LBA 2048（1 MiB）開始，名稱就是 "system" / "vendor"。
 * 不是 GPT 時 [partitions] 回傳空表，呼叫方照原流程把整個檔當分割區。
 */
object Gpt {
    /** 分割區名 → 在映像檔裡的起始位元組偏移。 */
    fun partitions(image: File): Map<String, Long> {
        RandomAccessFile(image, "r").use { raf ->
            if (raf.length() < 512 + 92) return emptyMap()
            val head = ByteArray(512 + 92)
            raf.seek(0)
            raf.readFully(head)
            if (String(head, 512, 8, Charsets.US_ASCII) != "EFI PART") return emptyMap()
            val entryLba = head.u64(512 + 72)
            val count = head.u32(512 + 80)
            val entrySize = head.u32(512 + 84)
            if (entryLba <= 0 || entrySize < 128L || count > 1024) {
                throw IOException("GPT 分割區表損毀（entries=$count size=$entrySize）")
            }
            val out = LinkedHashMap<String, Long>()
            val entry = ByteArray(entrySize.toInt())
            for (i in 0 until count) {
                raf.seek(entryLba * 512 + i * entrySize)
                raf.readFully(entry)
                if (entry.isZero(16)) continue
                val firstLba = entry.u64(32)
                val name = String(entry, 56, 72, Charsets.UTF_16LE).trimEnd('\u0000')
                if (firstLba > 0) out[name] = firstLba * 512
            }
            return out
        }
    }

    /** 映像檔裡某個分割區（優先依名字，找不到用第一個）的起始偏移；不是 GPT 時為 0。 */
    fun partitionOffset(image: File, name: String): Long {
        val parts = partitions(image)
        return parts[name] ?: parts.values.firstOrNull() ?: 0L
    }
}

private fun ByteArray.u64(o: Int): Long {
    var v = 0L
    for (i in 7 downTo 0) v = (v shl 8) or (this[o + i].toLong() and 0xff)
    return v
}
