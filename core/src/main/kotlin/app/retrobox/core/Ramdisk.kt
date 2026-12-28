package app.retrobox.core

import app.retrobox.core.boot.BootImage
import org.apache.commons.compress.compressors.bzip2.BZip2CompressorInputStream
import org.apache.commons.compress.compressors.xz.XZCompressorInputStream
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.util.zip.GZIPInputStream
import java.util.zip.Inflater

/**
 * boot.img 裡的 ramdisk 解包（cpio newc，外層壓縮認 gzip／xz／
 * bzip2／lz4 frame／lz4 legacy／裸 cpio，依檔頭分流）。
 * header 解析一律走 [BootImage.parse]（v0–v4），不再自己算偏移：
 * Android 11+ 的 boot/recovery 是 header v3/v4、ramdisk 多半 lz4，
 * 舊公式在那裡必死（2026-12-28 參考 amg 後接線）。
 */
object Ramdisk {
    fun fromBootImage(boot: ByteArray): ByteArray =
        BootImage.parse(boot).ramdisk(boot)

    /**
     * 依檔頭開 ramdisk 的 cpio 串流。不認得的壓縮（zstd 等）明確
     * 報錯，不當裸 cpio 硬解出垃圾。
     */
    private fun open(ramdisk: ByteArray): InputStream {
        fun magic(vararg bytes: Int): Boolean =
            ramdisk.size >= bytes.size &&
                bytes.indices.all { ramdisk[it] == bytes[it].toByte() }
        val raw = ByteArrayInputStream(ramdisk)
        return when {
            magic(0x1f, 0x8b) -> GZIPInputStream(raw)
            magic(0xfd, 0x37, 0x7a, 0x58, 0x5a, 0x00) -> XZCompressorInputStream(raw)
            magic(0x42, 0x5a, 0x68) -> BZip2CompressorInputStream(raw) // "BZh"
            magic(0x04, 0x22, 0x4d, 0x18) -> Lz4InputStream(ramdisk, legacy = false)
            magic(0x02, 0x21, 0x4c, 0x18) -> Lz4InputStream(ramdisk, legacy = true)
            magic(0x30, 0x37, 0x30, 0x37, 0x30) -> raw // cpio "07070x"
            else -> throw IOException(
                "ramdisk 壓縮格式不支援（檔頭 " +
                    ramdisk.take(4).joinToString(" ") { "%02x".format(it) } +
                    "；認得 gzip/xz/bzip2/lz4/裸 cpio）"
            )
        }
    }

    /**
     * Samsung Odin 包沒有 boot.img，init/init.rc 在 zImage 內嵌的
     * initramfs 裡（2026-12-27 段 0 實證 GT-I9000：zImage magic
     * 0x016f2818、gzip piggy 在 offset 16541、解出的 vmlinux 裡
     * cpio newc 在 offset 143360，共 194 項含 /init 與 /init.rc）。
     * 掃 gzip piggy 解出 vmlinux，再找含 init 與 init.rc 且能完整
     * 走到 TRAILER 的 cpio，回傳裸 cpio 位元組給 [extract]。
     * piggy 不是 gzip（LZMA/XZ 世代）時直接報錯，不猜。
     */
    fun fromZImage(zImage: ByteArray): ByteArray {
        if (zImage.size < 64 || zImage.u32(36) != 0x016f2818L) {
            throw IOException("zImage 格式錯誤（magic 不符）")
        }
        var tried = 0
        var i = 0
        // piggy 緊跟在解壓 stub 後面（實證 16KB 處）；只掃前 1MiB，
        // 避免在壓縮資料裡逐一試假 gzip 標頭。
        while (i + 10 < minOf(zImage.size, 1 shl 20) && tried < 64) {
            if (zImage[i] == 0x1f.toByte() && zImage[i + 1] == 0x8b.toByte() &&
                zImage[i + 2] == 8.toByte()
            ) {
                tried++
                val vmlinux = runCatching {
                    gunzipBounded(zImage, i, 128 shl 20)
                }.getOrNull()
                if (vmlinux != null) findInitramfs(vmlinux)?.let { return it }
            }
            i++
        }
        throw IOException("zImage 裡找不到 gzip piggy 或 initramfs（init/init.rc）")
    }

    /**
     * 解 gzip piggy。不能直接用 GZIPInputStream 讀到底：piggy 後面
     * 跟著長度欄位與其他段落，尾巴不是第二個 gzip 成員，讀到尾巴
     * 可能整包報錯。手寫標頭解析＋Inflater nowrap，只解 deflate
     * 本體，trailer 與尾巴一律不看。
     */
    private fun gunzipBounded(data: ByteArray, start: Int, limit: Int): ByteArray {
        if (data.size - start < 18 || data[start] != 0x1f.toByte() ||
            data[start + 1] != 0x8b.toByte() || data[start + 2] != 8.toByte()
        ) {
            throw IOException("不是 gzip")
        }
        val flg = data[start + 3].toInt() and 0xff
        var o = start + 10
        if (flg and 0x04 != 0) { // FEXTRA
            if (o + 2 > data.size) throw IOException("gzip 標頭不完整")
            o += 2 + data.u16(o)
        }
        if (flg and 0x08 != 0) { // FNAME
            while (o < data.size && data[o] != 0.toByte()) o++
            o++
        }
        if (flg and 0x10 != 0) { // FCOMMENT
            while (o < data.size && data[o] != 0.toByte()) o++
            o++
        }
        if (flg and 0x02 != 0) o += 2 // FHCRC
        if (o >= data.size) throw IOException("gzip 標頭不完整")
        val inflater = Inflater(true)
        try {
            inflater.setInput(data, o, data.size - o)
            val out = ByteArrayOutputStream()
            val buf = ByteArray(65536)
            while (!inflater.finished()) {
                val n = inflater.inflate(buf)
                if (n > 0) {
                    out.write(buf, 0, n)
                    if (out.size() > limit) throw IOException("zImage 解壓後過大")
                } else {
                    throw IOException("gzip 資料不完整")
                }
            }
            return out.toByteArray()
        } finally {
            inflater.end()
        }
    }

    /** 在 vmlinux 裡找 cpio newc 起點：能走到 TRAILER 且含 init/init.rc 才算。 */
    private fun findInitramfs(vmlinux: ByteArray): ByteArray? {
        val magics = listOf("070701", "070702").map { it.toByteArray(Charsets.ISO_8859_1) }
        var from = 0
        while (true) {
            val at = magics.map { indexOf(vmlinux, it, from) }.filter { it >= 0 }.minOrNull()
                ?: return null
            if (cpioHasInit(vmlinux, at)) return vmlinux.copyOfRange(at, vmlinux.size)
            from = at + 1
        }
    }

    private fun indexOf(data: ByteArray, needle: ByteArray, from: Int): Int {
        outer@ for (i in from..data.size - needle.size) {
            for (j in needle.indices) if (data[i + j] != needle[j]) continue@outer
            return i
        }
        return -1
    }

    private fun cpioHasInit(data: ByteArray, start: Int): Boolean {
        var o = start
        var hasInit = false
        var hasRc = false
        var entries = 0
        while (o + 110 <= data.size && entries < 100000) {
            val head = String(data, o, 6, Charsets.ISO_8859_1)
            if (head != "070701" && head != "070702") return false
            fun field(i: Int): Long = try {
                String(data, o + 6 + i * 8, 8, Charsets.ISO_8859_1).toLong(16)
            } catch (e: NumberFormatException) {
                -1L
            }
            val size = field(6)
            val nameSize = field(11).toInt()
            if (nameSize !in 1..4096 || size < 0 || size > 64L shl 20) return false
            val nameStart = o + 110
            if (nameStart + nameSize > data.size) return false
            val name = String(data, nameStart, nameSize - 1, Charsets.UTF_8)
                .trimStart('/').removePrefix("./")
            if (name == "TRAILER!!!") return hasInit && hasRc
            if (name == "init") hasInit = true
            if (name == "init.rc") hasRc = true
            val dataStart = nameStart + nameSize + ((4 - (110 + nameSize) % 4) % 4)
            o = (dataStart + size + ((4 - size % 4) % 4)).toInt()
            entries++
        }
        return false
    }

    /**
     * ramdisk（壓縮 cpio 或裸 cpio）裡的條目名集合，不解資料本體。
     * 給「這份 ramdisk 能不能合成 recovery」這類先判用；格式不對
     * 回空集合，不丟例外（判不出就當沒有）。
     */
    fun entryNames(ramdisk: ByteArray): Set<String> {
        val names = HashSet<String>()
        runCatching {
            val input = open(ramdisk)
            val header = ByteArray(110)
            while (true) {
                input.readFully(header)
                val magic = String(header, 0, 6, Charsets.ISO_8859_1)
                if (magic != "070701" && magic != "070702") break
                fun field(i: Int) = String(header, 6 + i * 8, 8, Charsets.ISO_8859_1).toLong(16)
                val size = field(6)
                val nameSize = field(11).toInt()
                if (nameSize !in 1..4096 || size < 0 || size > 64L shl 20) break
                val nameBytes = ByteArray(nameSize)
                input.readFully(nameBytes)
                input.skipFully(((4 - (110 + nameSize) % 4) % 4).toLong())
                val name = String(nameBytes, 0, nameSize - 1, Charsets.UTF_8)
                if (name == "TRAILER!!!") break
                names += name.trimStart('/').removePrefix("./")
                input.skipFully(size + (4 - size % 4) % 4)
            }
        }
        return names
    }

    fun extract(ramdisk: ByteArray, dest: File, sys: Sys) {
        // boot.img 的 ramdisk 是壓縮 cpio；zImage 抽出的是裸 cpio。
        val input = open(ramdisk)
        val header = ByteArray(110)
        // cpio newc 的 hardlink：同 (dev, ino) 且 nlink > 1 的條目只有
        // 一份帶資料（GNU cpio 放最後一份），其餘 filesize 為 0。
        // 不處理的話先出現的連結全解成空檔（twres 字型／圖片若是
        // hardlink 就中招）。記住帶資料的那份與等資料的空檔，
        // 資料到齊後互相複製補齊。
        val hardlinkData = HashMap<String, File>()
        val hardlinkPending = HashMap<String, MutableList<File>>()

        /**
         * 解析條目的父目錄，逐段跟隨符號連結但以客體語意落回 dest 內：
         * 絕對連結指回樹根（etc -> /system/etc 落到 dest/system/etc），
         * 相對連結以所在目錄為準，.. 逃出 dest 就回 null 跳過該條目。
         * 直接穿過連結寫檔會指到主機路徑，舊版因此整批跳過連結下的
         * 條目（etc/twrp.fstab 之類就這樣不見）。
         */
        fun resolveParent(parts: List<String>): File? {
            var cur = dest
            var queue = parts
            var depth = 0
            while (queue.isNotEmpty()) {
                if (++depth > 80) return null
                val head = queue.first()
                queue = queue.drop(1)
                if (head == "..") {
                    if (cur == dest) return null
                    cur = cur.parentFile ?: return null
                    continue
                }
                val next = File(cur, head)
                val target = sys.readlink(next.path)
                if (target == null) {
                    if (!next.isDirectory) {
                        if (next.exists()) return null
                        next.mkdirs()
                    }
                    cur = next
                } else {
                    if (target.startsWith("/")) cur = dest
                    queue = target.split('/').filter { it.isNotEmpty() && it != "." } + queue
                }
            }
            return cur
        }
        while (true) {
            input.readFully(header)
            val magic = String(header, 0, 6, Charsets.ISO_8859_1)
            if (magic != "070701" && magic != "070702") throw IOException("ramdisk 不是 newc cpio")
            fun field(i: Int) = String(header, 6 + i * 8, 8, Charsets.ISO_8859_1).toLong(16)
            val mode = field(1).toInt()
            val size = field(6)
            val nameSize = field(11).toInt()
            if (nameSize !in 1..4096) throw IOException("ramdisk 檔名長度異常")
            val nameBytes = ByteArray(nameSize)
            input.readFully(nameBytes)
            input.skipFully(((4 - (110 + nameSize) % 4) % 4).toLong())
            val name = String(nameBytes, 0, nameSize - 1, Charsets.UTF_8)
            if (name == "TRAILER!!!") break
            if (size > 64L shl 20) throw IOException("ramdisk 項目過大")
            val data = ByteArray(size.toInt())
            input.readFully(data)
            input.skipFully((4 - size % 4) % 4)

            val parts = name.split('/').filter { it.isNotEmpty() && it != "." }
            if (parts.isEmpty() || parts.any { it == ".." }) continue
            val parent = resolveParent(parts.dropLast(1)) ?: continue
            val target = File(parent, parts.last())
            when (mode and 0xF000) {
                0x4000 -> if (!target.isDirectory && !sys.isSymlink(target)) {
                    target.mkdirs()
                    sys.chmod(target, (mode and 511) or 448)
                }
                0x8000 -> {
                    // 同路徑先有目錄（子條目先到）時保留目錄、跳過本檔，
                    // 不讓 writeBytes 丟例外拖垮整包解包。
                    if (!target.isDirectory || sys.isSymlink(target)) {
                        if (sys.isSymlink(target) || target.isFile) sys.deleteTree(target)
                        val ino = field(0)
                        val key = if (field(4) > 1 && ino != 0L) {
                            "${field(7)}:${field(8)}:$ino"
                        } else {
                            null
                        }
                        val donor = key?.let { hardlinkData[it] }
                        when {
                            data.isNotEmpty() -> {
                                target.writeBytes(data)
                                if (key != null) {
                                    hardlinkData[key] = target
                                    hardlinkPending.remove(key)?.forEach { pending ->
                                        if (pending != target) {
                                            runCatching { target.copyTo(pending, overwrite = true) }
                                        }
                                    }
                                }
                            }
                            donor != null && donor.isFile && donor.length() > 0 ->
                                donor.copyTo(target, overwrite = true)
                            else -> {
                                target.writeBytes(data)
                                if (key != null) {
                                    hardlinkPending.getOrPut(key) { mutableListOf() } += target
                                }
                            }
                        }
                        sys.chmod(target, (mode and 511) or 128)
                    }
                }
                0xA000 -> if (!target.exists() && !sys.isSymlink(target)) {
                    sys.symlink(String(data, Charsets.UTF_8), target)
                }
            }
        }
    }
}

/**
 * lz4 ramdisk 解碼（frame 與 legacy 兩種容器），純 Kotlin 不引 native
 * 依賴（lz4-java 帶 .so、APK 變大；block 格式本身簡單）。checksum
 * 只跳過不驗：後面的 cpio 結構本身會擋壞資料。
 * frame：magic 04224d18＋FLG/BD 表頭＋block 串（u32le 長度，
 * 高位＝未壓縮），block-linked 時 match 可回指前 64KiB，故保留
 * history 前綴。legacy：magic 02214c18（Android kernel initramfs
 * 形），每塊 u32le 壓縮長度＋資料，解出固定 8MiB（末塊除外）。
 */
private class Lz4InputStream(
    private val data: ByteArray,
    private val legacy: Boolean,
) : InputStream() {
    private var pos = 4
    private var blockChecksum = false
    private var contentChecksum = false
    private val maxBlock: Int
    private var out = ByteArray(0)
    private var outPos = 0
    private var outLen = 0
    private var history = ByteArray(0)
    private var done = false

    init {
        if (legacy) {
            maxBlock = 8 shl 20
        } else {
            if (data.size < 7) throw IOException("lz4 frame 表頭截短")
            val flg = data[4].toInt() and 0xff
            val bd = data[5].toInt() and 0xff
            if (flg shr 6 != 1) throw IOException("lz4 frame 版本不支援")
            blockChecksum = flg and 0x10 != 0
            contentChecksum = flg and 0x04 != 0
            pos = 6
            if (flg and 0x08 != 0) pos += 8 // content size
            if (flg and 0x01 != 0) pos += 4 // dict id
            pos += 1 // header checksum
            if (pos > data.size) throw IOException("lz4 frame 表頭截短")
            maxBlock = when ((bd shr 4) and 7) {
                4 -> 64 shl 10
                5 -> 256 shl 10
                6 -> 1 shl 20
                7 -> 4 shl 20
                else -> throw IOException("lz4 frame block 大小異常")
            }
        }
    }

    /** 解下一塊進 [out]（64KiB history 前綴＋本塊）；沒了回 false。 */
    private fun refill(): Boolean {
        while (!done) {
            val buf = ByteArray(65536 + maxBlock)
            history.copyInto(buf, 65536 - history.size)
            val len: Int
            if (legacy) {
                if (pos + 4 > data.size) { done = true; return false }
                val compSize = data.u32(pos).toInt(); pos += 4
                if (compSize == 0) { done = true; return false }
                if (compSize < 0 || pos + compSize > data.size) {
                    throw IOException("lz4 legacy block 超出範圍")
                }
                len = decodeBlock(pos, compSize, buf, 65536)
                pos += compSize
            } else {
                if (pos + 4 > data.size) throw IOException("lz4 frame 截短")
                val raw = data.u32(pos); pos += 4
                if (raw == 0L) {
                    if (contentChecksum) pos += 4
                    done = true; return false
                }
                val size = (raw and 0x7fffffffL).toInt()
                if (pos + size > data.size) throw IOException("lz4 frame block 超出範圍")
                len = if (raw and 0x80000000L != 0L) {
                    if (size > maxBlock) throw IOException("lz4 frame block 過大")
                    data.copyInto(buf, 65536, pos, pos + size); size
                } else {
                    decodeBlock(pos, size, buf, 65536)
                }
                pos += size
                if (blockChecksum) pos += 4
            }
            out = buf; outPos = 65536; outLen = 65536 + len
            val histFrom = maxOf(0, outLen - 65536)
            history = buf.copyOfRange(histFrom, outLen)
            if (len > 0) return true
        }
        return false
    }

    /** lz4 block 本體：literal／match 序列，寫入 dst[dstStart..]，回長度。 */
    private fun decodeBlock(srcOff: Int, srcLen: Int, dst: ByteArray, dstStart: Int): Int {
        var s = srcOff
        val sEnd = srcOff + srcLen
        var d = dstStart
        fun extLen(first: Int): Int {
            var n = first
            if (n == 15) {
                var b: Int
                do {
                    if (s >= sEnd) throw IOException("lz4 block 截短")
                    b = data[s++].toInt() and 0xff
                    n += b
                } while (b == 255)
            }
            return n
        }
        while (s < sEnd) {
            val token = data[s++].toInt() and 0xff
            val litLen = extLen(token shr 4)
            if (s + litLen > sEnd || d + litLen > dst.size) {
                throw IOException("lz4 literal 超出範圍")
            }
            data.copyInto(dst, d, s, s + litLen)
            s += litLen; d += litLen
            if (s >= sEnd) break // 末序列只有 literal
            if (s + 2 > sEnd) throw IOException("lz4 block 截短")
            val offset = data.u16(s); s += 2
            if (offset == 0 || offset > d) throw IOException("lz4 match offset 異常")
            val matchLen = extLen(token and 0xf) + 4
            if (d + matchLen > dst.size) throw IOException("lz4 match 超出範圍")
            var m = d - offset
            repeat(matchLen) { dst[d++] = dst[m++] }
        }
        return d - dstStart
    }

    override fun read(): Int {
        if (outPos >= outLen && !refill()) return -1
        return out[outPos++].toInt() and 0xff
    }

    override fun read(b: ByteArray, off: Int, len: Int): Int {
        if (len == 0) return 0
        if (outPos >= outLen && !refill()) return -1
        val n = minOf(len, outLen - outPos)
        out.copyInto(b, off, outPos, outPos + n)
        outPos += n
        return n
    }
}
