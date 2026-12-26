package app.retrobox.core

import java.io.File
import java.io.IOException
import java.io.InputStream
import java.io.PushbackInputStream
import java.io.RandomAccessFile

/** Android sparse image（fastboot 格式）與原始映像 → 原始映像檔，全零區塊留成空洞。 */
object SparseImage {
    private const val MAGIC = 0xed26ff3aL

    fun writeRaw(input: InputStream, out: File, progress: (Long) -> Unit = {}) {
        val src = PushbackInputStream(input, 4)
        val head = ByteArray(4)
        src.readFully(head)
        RandomAccessFile(out, "rw").use { raf ->
            raf.setLength(0)
            if (head.u32(0) == MAGIC) {
                unsparse(src, raf, progress)
            } else {
                src.unread(head)
                copyRaw(src, raf, progress)
            }
        }
    }

    private fun unsparse(src: InputStream, out: RandomAccessFile, progress: (Long) -> Unit) {
        val h = ByteArray(24)
        src.readFully(h)
        val major = h.u16(0)
        val fileHdr = h.u16(4)
        val chunkHdr = h.u16(6)
        val blkSize = h.u32(8)
        val totalBlocks = h.u32(12)
        val totalChunks = h.u32(16)
        if (major != 1 || fileHdr < 28 || chunkHdr < 12 || blkSize % 4 != 0L) {
            throw IOException("不支援的 sparse 映像格式")
        }
        src.skipFully((fileHdr - 28).toLong())
        var pos = 0L
        val ch = ByteArray(12)
        val buf = ByteArray(1 shl 16)
        for (i in 0 until totalChunks) {
            src.readFully(ch)
            src.skipFully((chunkHdr - 12).toLong())
            val type = ch.u16(0)
            val blocks = ch.u32(4)
            val dataLen = ch.u32(8) - chunkHdr
            val outLen = blocks * blkSize
            when (type) {
                0xCAC1 -> { // raw
                    if (dataLen != outLen) throw IOException("sparse 區塊長度錯誤")
                    out.seek(pos)
                    var left = dataLen
                    while (left > 0) {
                        val n = minOf(left, buf.size.toLong()).toInt()
                        src.readFully(buf, 0, n)
                        out.write(buf, 0, n)
                        left -= n
                    }
                }
                0xCAC2 -> { // fill
                    val v = ByteArray(4)
                    src.readFully(v)
                    src.skipFully(dataLen - 4)
                    if (!v.isZero(4)) {
                        for (k in buf.indices) buf[k] = v[k % 4]
                        out.seek(pos)
                        var left = outLen
                        while (left > 0) {
                            val n = minOf(left, buf.size.toLong()).toInt()
                            out.write(buf, 0, n)
                            left -= n
                        }
                    }
                }
                0xCAC3 -> src.skipFully(dataLen) // don't care
                0xCAC4 -> src.skipFully(dataLen) // crc32
                else -> throw IOException("未知的 sparse 區塊類型 $type")
            }
            if (type != 0xCAC4) pos += outLen
            progress(pos)
        }
        out.setLength(totalBlocks * blkSize)
    }

    private fun copyRaw(src: InputStream, out: RandomAccessFile, progress: (Long) -> Unit) {
        val buf = ByteArray(65536)
        var pos = 0L
        while (true) {
            val n = src.readUpTo(buf)
            if (n == 0) break
            if (!buf.isZero(n)) {
                out.seek(pos)
                out.write(buf, 0, n)
            }
            pos += n
            progress(pos)
        }
        out.setLength(pos)
    }

    /**
     * 原始映像檔 → Android sparse（fastboot）映像，寫到 [out]。
     * 全零區塊合併成 don't-care 區塊。供分區備份輸出原廠風格的 .img。
     * 先掃描分段（runs）再寫出，所以表頭的 totalChunks 是準確的。
     */
    fun writeSparse(raw: File, out: File, progress: (Long) -> Unit = {}) {
        val blkSize = 4096
        val totalBlocks = ((raw.length() + blkSize - 1) / blkSize).toInt()
        val buf = ByteArray(blkSize)
        // runs: 每段 (起始區塊, 區塊數, 是否為零)
        val runs = ArrayList<Triple<Int, Int, Boolean>>()
        raw.inputStream().use { input ->
            var block = 0
            while (block < totalBlocks) {
                val n = input.readUpTo(buf)
                if (n == 0) break
                val zero = buf.isZero(n)
                val last = runs.lastOrNull()
                if (last != null && last.third == zero) {
                    runs[runs.size - 1] = Triple(last.first, last.second + 1, zero)
                } else {
                    runs.add(Triple(block, 1, zero))
                }
                block++
            }
        }
        val header = ByteArray(28)
        header.putU32(0, MAGIC)
        header.putU16(4, 1) // major
        header.putU16(6, 0) // minor
        header.putU16(8, 28) // file header size
        header.putU16(10, 12) // chunk header size
        header.putU32(12, blkSize.toLong())
        header.putU32(16, totalBlocks.toLong())
        header.putU32(20, runs.size.toLong())
        // image_crc32 = 0（不計算，與多數工具的輸出相同）
        out.outputStream().use { dest ->
            dest.write(header)
            fun chunkHeader(type: Int, blocks: Int) {
                val ch = ByteArray(12)
                ch.putU16(0, type)
                ch.putU32(4, blocks.toLong())
                ch.putU32(8, if (type == 0xCAC1) 12L + blocks.toLong() * blkSize else 12L)
                dest.write(ch)
            }
            RandomAccessFile(raw, "r").use { raf ->
                for ((startBlock, count, zero) in runs) {
                    if (zero) {
                        chunkHeader(0xCAC3, count)
                    } else {
                        chunkHeader(0xCAC1, count)
                        raf.seek(startBlock.toLong() * blkSize)
                        var left = count.toLong() * blkSize
                        while (left > 0) {
                            val n = raf.read(buf, 0, minOf(left, buf.size.toLong()).toInt())
                            if (n < 0) break
                            dest.write(buf, 0, n)
                            left -= n
                        }
                        // 檔案長度不是整區塊時，最後一塊補零（totalBlocks 已向上取整）
                        val rest = left
                        if (rest > 0) dest.write(ByteArray(rest.toInt()))
                    }
                    progress((startBlock + count).toLong() * blkSize)
                }
            }
        }
    }
}
