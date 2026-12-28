package app.retrobox.core

import org.apache.commons.compress.compressors.bzip2.BZip2CompressorInputStream
import org.apache.commons.compress.compressors.xz.XZCompressorInputStream
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.io.RandomAccessFile

/**
 * A/B OTA 的 payload.bin（update_engine 格式）：解開就是 boot／system／
 * vendor／recovery 分區映像。只支援 full OTA 的 pre-super 形狀
 * （Android 7.1–9 的 Pixel 世代）：delta（minor_version≠0 或帶
 * SOURCE_* operation）與 dynamic partitions 的 super 分區明確報錯，
 * 不假裝能匯。manifest 是 protobuf，只手寫 wire format 解析需要的欄位，
 * 不引入 protobuf 依賴；REPLACE_BZ／REPLACE_XZ 的解壓用 commons-compress。
 */
object PayloadBin {
    fun isPayload(head: ByteArray, n: Int): Boolean =
        n >= 4 && String(head, 0, 4, Charsets.US_ASCII) == "CrAU"

    class Result(
        val boot: ByteArray?,
        val recovery: ByteArray?,
        val system: File?,
        val vendor: File?,
    )

    private class Extent(val startBlock: Long, val numBlocks: Long)
    private class Op(
        val type: Int, val dataOffset: Long, val dataLength: Long,
        val dstExtents: List<Extent>, val hasSrc: Boolean,
    )
    private class Partition(
        val name: String, val size: Long, val ops: List<Op>,
    )

    // InstallOperation.Type（update_metadata.proto）
    private const val OP_REPLACE = 0
    private const val OP_REPLACE_BZ = 1
    private const val OP_ZERO = 6
    private const val OP_DISCARD = 7
    private const val OP_REPLACE_XZ = 8

    fun unpack(payload: File, tmp: File, progress: (Long) -> Unit = {}): Result {
        RandomAccessFile(payload, "r").use { raf ->
            val header = ByteArray(24)
            raf.readFully(header)
            if (!isPayload(header, 4)) throw IOException("payload.bin 檔頭不對（不是 CrAU）")
            val version = header.u64be(4)
            if (version != 2L) throw IOException("不支援 payload 版本 $version")
            val manifestSize = header.u64be(12)
            val sigSize = header.u32be(20)
            if (manifestSize <= 0 || manifestSize > (64 shl 20)) {
                throw IOException("payload manifest 大小異常：$manifestSize")
            }
            val manifest = ByteArray(manifestSize.toInt())
            raf.readFully(manifest)
            val dataBase = 24 + manifestSize + sigSize
            val (blockSize, partitions) = parseManifest(manifest)
            var boot: ByteArray? = null
            var recovery: ByteArray? = null
            var system: File? = null
            var vendor: File? = null
            var written = 0L
            for (part in partitions) {
                when (part.name) {
                    "super" -> throw IOException(
                        "payload 是 dynamic partitions（super 分區）形狀，暫不支援匯入")
                    "boot", "recovery", "system", "vendor" -> {
                        val out = File(tmp, "payload-${part.name}.raw")
                        written += applyPartition(raf, dataBase, blockSize, part, out) {
                            progress(written + it)
                        }
                        when (part.name) {
                            "boot" -> { boot = readBounded(out); out.delete() }
                            "recovery" -> { recovery = readBounded(out); out.delete() }
                            "system" -> system = out
                            "vendor" -> vendor = out
                        }
                    }
                    // dtbo／vbmeta／modem 等其餘分區我們不跑，跳過。
                }
            }
            if (system == null) throw IOException("payload 裡沒有 system 分區")
            return Result(boot, recovery, system, vendor)
        }
    }

    private fun applyPartition(
        raf: RandomAccessFile, dataBase: Long, blockSize: Long,
        part: Partition, out: File, progress: (Long) -> Unit,
    ): Long {
        var total = 0L
        RandomAccessFile(out, "rw").use { dst ->
            dst.setLength(part.size)
            for (op in part.ops) {
                if (op.hasSrc) throw IOException(
                    "payload 是增量（delta）OTA：${part.name} 帶 source operation，需要舊分區當底，不支援匯入")
                when (op.type) {
                    OP_ZERO, OP_DISCARD -> Unit // setLength 已補零（空洞）
                    OP_REPLACE, OP_REPLACE_BZ, OP_REPLACE_XZ -> {
                        raf.seek(dataBase + op.dataOffset)
                        val raw = BoundedInput(raf, op.dataLength)
                        val data: InputStream = when (op.type) {
                            OP_REPLACE_BZ -> BZip2CompressorInputStream(raw)
                            OP_REPLACE_XZ -> XZCompressorInputStream(raw)
                            else -> raw
                        }
                        ExtentOutput(dst, blockSize, op.dstExtents).use { sink ->
                            val buf = ByteArray(65536)
                            while (true) {
                                val n = data.read(buf)
                                if (n < 0) break
                                sink.write(buf, 0, n)
                                total += n
                                if (total % (8L shl 20) < 65536) progress(total)
                            }
                        }
                    }
                    else -> throw IOException(
                        "payload ${part.name} 有不支援的 operation type ${op.type}" +
                            "（delta／差分形狀），不支援匯入")
                }
            }
        }
        progress(total)
        return total
    }

    private fun readBounded(file: File): ByteArray {
        if (file.length() > (64 shl 20)) throw IOException("payload 分區過大：${file.name}")
        return file.readBytes()
    }

    /** 從 payload 檔案隨機存取讀一段 operation 資料。 */
    private class BoundedInput(
        private val raf: RandomAccessFile, private var remaining: Long,
    ) : InputStream() {
        override fun read(): Int {
            if (remaining <= 0) return -1
            val b = raf.read()
            if (b >= 0) remaining--
            return b
        }
        override fun read(b: ByteArray, off: Int, len: Int): Int {
            if (remaining <= 0) return -1
            val n = raf.read(b, off, minOf(len.toLong(), remaining).toInt())
            if (n > 0) remaining -= n
            return n
        }
    }

    /** 解壓輸出依序寫進 dst extents（區塊單位），跨 extent 自動跳位。 */
    private class ExtentOutput(
        private val dst: RandomAccessFile, private val blockSize: Long,
        private val extents: List<Extent>,
    ) : OutputStream() {
        private var idx = 0
        private var posInExtent = 0L
        init { seekExtent() }
        private fun seekExtent() {
            if (idx < extents.size) dst.seek(extents[idx].startBlock * blockSize)
            posInExtent = 0
        }
        override fun write(b: Int) = write(byteArrayOf(b.toByte()), 0, 1)
        override fun write(b: ByteArray, off: Int, len: Int) {
            var done = 0
            while (done < len) {
                if (idx >= extents.size) throw IOException("payload operation 資料超出 dst extents")
                val room = extents[idx].numBlocks * blockSize - posInExtent
                val n = minOf(room, (len - done).toLong()).toInt()
                dst.write(b, off + done, n)
                done += n
                posInExtent += n
                if (posInExtent >= extents[idx].numBlocks * blockSize) {
                    idx++
                    seekExtent()
                }
            }
        }
    }

    // ---- protobuf wire format（只解析 update_metadata 需要的欄位）----
    private class Field(val num: Int, val varint: Long, val bytes: ByteArray?)

    private fun parseFields(buf: ByteArray): List<Field> {
        val out = ArrayList<Field>()
        var pos = 0
        fun varint(): Long {
            var result = 0L
            var shift = 0
            while (true) {
                if (pos >= buf.size) throw IOException("payload manifest 截斷")
                val b = buf[pos++].toInt() and 0xff
                result = result or ((b and 0x7f).toLong() shl shift)
                if (b and 0x80 == 0) return result
                shift += 7
                if (shift > 63) throw IOException("payload manifest varint 異常")
            }
        }
        while (pos < buf.size) {
            val tag = varint()
            val num = (tag ushr 3).toInt()
            when ((tag and 7).toInt()) {
                0 -> out.add(Field(num, varint(), null))
                1 -> { pos += 8; out.add(Field(num, 0, null)) }
                2 -> {
                    val len = varint()
                    if (len < 0 || pos + len > buf.size) throw IOException("payload manifest 截斷")
                    out.add(Field(num, 0, buf.copyOfRange(pos, pos + len.toInt())))
                    pos += len.toInt()
                }
                5 -> { pos += 4; out.add(Field(num, 0, null)) }
                else -> throw IOException("payload manifest wire type 異常")
            }
        }
        return out
    }

    private fun parseManifest(manifest: ByteArray): Pair<Long, List<Partition>> {
        var blockSize = 4096L
        val partitions = ArrayList<Partition>()
        for (f in parseFields(manifest)) {
            when (f.num) {
                3 -> blockSize = f.varint // block_size
                12 -> if (f.varint != 0L) throw IOException(
                    "payload 是增量（delta）OTA（minor_version=${f.varint}），需要舊分區當底，不支援匯入")
                13 -> partitions.add(parsePartition(f.bytes!!)) // partitions
            }
        }
        if (partitions.isEmpty()) throw IOException("payload manifest 裡沒有分區")
        return blockSize to partitions
    }

    private fun parsePartition(buf: ByteArray): Partition {
        var name = ""
        var size = 0L
        val ops = ArrayList<Op>()
        for (f in parseFields(buf)) {
            when (f.num) {
                1 -> name = String(f.bytes!!, Charsets.UTF_8) // partition_name
                7 -> for (g in parseFields(f.bytes!!)) { // new_partition_info
                    if (g.num == 1) size = g.varint // size
                }
                8 -> ops.add(parseOp(f.bytes!!)) // operations
            }
        }
        return Partition(name, size, ops)
    }

    private fun parseOp(buf: ByteArray): Op {
        var type = -1
        var dataOffset = 0L
        var dataLength = 0L
        var hasSrc = false
        val dst = ArrayList<Extent>()
        for (f in parseFields(buf)) {
            when (f.num) {
                1 -> type = f.varint.toInt() // type
                2 -> dataOffset = f.varint // data_offset
                3 -> dataLength = f.varint // data_length
                4 -> hasSrc = true // src_extents
                6 -> { // dst_extents
                    var start = 0L
                    var blocks = 0L
                    for (g in parseFields(f.bytes!!)) {
                        if (g.num == 1) start = g.varint
                        if (g.num == 2) blocks = g.varint
                    }
                    dst.add(Extent(start, blocks))
                }
            }
        }
        return Op(type, dataOffset, dataLength, dst, hasSrc)
    }
}

private fun ByteArray.u64be(off: Int): Long {
    var v = 0L
    for (i in 0 until 8) v = (v shl 8) or (this[off + i].toLong() and 0xff)
    return v
}

private fun ByteArray.u32be(off: Int): Long {
    var v = 0L
    for (i in 0 until 4) v = (v shl 8) or (this[off + i].toLong() and 0xff)
    return v
}
