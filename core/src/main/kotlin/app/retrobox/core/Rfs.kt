package app.retrobox.core

import java.io.Closeable
import java.io.File
import java.io.IOException
import java.io.RandomAccessFile

/**
 * Samsung RFS（Robust FAT）唯讀走訪器：Odin 包的 factoryfs.rfs 就是 /system。
 * 本體是標準 FAT32（2026-12-27 段 0 以同形狀 GT-I9000 XEO 包實證：
 * bytes/sector 4096、root cluster 2、整棵樹 1995 檔走得完），
 * Unix 權限不在 FAT 欄位裡，而是每個檔案後面跟一筆 attr 0xCF 的
 * `.btfs` 擴充目錄項：mode 在 offset 14（u16，含 setuid/setgid 位，
 * 如 ping 2755、run-as 6750）、uid 在 offset 16（u32）、gid 在
 * offset 20（u32，如 bin 群組 2000）。照 .btfs 還原，不靠猜。
 * 沒有 .btfs 的項目退回保守預設（目錄 0755、檔案 0644，bin 類目錄
 * 下的檔案 0755），uid/gid 視為 root。
 */
class Rfs(image: File) : Closeable {
    private val raf = RandomAccessFile(image, "r")
    private val clusterSize: Int
    private val dataStart: Long
    private val rootCluster: Long
    private val clusterCount: Long
    private val fat: ByteArray

    private class Entry(
        val name: String,
        val directory: Boolean,
        val cluster: Long,
        val size: Long,
        var mode: Int? = null,
        var typeBits: Int = 0,
        var uid: Int = 0,
        var gid: Int = 0,
    )

    init {
      try {
        val head = ByteArray(512)
        raf.readFully(head)
        if (!matches(head)) throw IOException("不是 RFS/FAT32 映像（BPB 標記錯誤）")
        val bytesPerSector = head.u16(11)
        val sectorsPerCluster = head[13].toInt() and 0xff
        val reserved = head.u16(14)
        val numFats = head[16].toInt() and 0xff
        val fatSectors = head.u32(36)
        val totalSectors = head.u32(32).takeIf { it > 0 } ?: head.u16(19).toLong()
        clusterSize = bytesPerSector * sectorsPerCluster
        rootCluster = head.u32(44)
        val fatStart = reserved.toLong() * bytesPerSector
        val fatBytes = fatSectors * bytesPerSector
        if (fatBytes > 64L shl 20) throw IOException("RFS：FAT 過大")
        dataStart = fatStart + numFats * fatBytes
        if (dataStart >= raf.length()) throw IOException("RFS：映像不完整")
        clusterCount = (totalSectors * bytesPerSector - dataStart) / clusterSize
        if (rootCluster < 2 || rootCluster >= clusterCount + 2) {
            throw IOException("RFS：root cluster 異常：$rootCluster")
        }
        fat = ByteArray(fatBytes.toInt())
        raf.seek(fatStart)
        raf.readFully(fat)
      } catch (e: Throwable) {
        raf.close()
        throw e
      }
    }

    /**
     * 解出整個檔案系統到 [dest]，回傳檔案數。
     * [ownerSink] 若有，每個 .btfs 帶非 root uid/gid 的項目回呼，
     * 供匯入時重建 FileOwners 對照表（客體眼裡的擁有者）。
     */
    fun extract(
        dest: File, sys: Sys, progress: (Int) -> Unit = {},
        ownerSink: ((File, Int, Int) -> Unit)? = null,
    ): Int {
        if (!dest.isDirectory && !dest.mkdirs()) throw IOException("無法建立 $dest")
        var count = 0
        val visitedDirs = HashSet<Long>()
        // 目錄權限最後再設：唯讀目錄要等內容寫完（同 Yaffs2）。
        val dirModes = ArrayList<Pair<File, Int>>()
        fun walk(cluster: Long, dir: File, depth: Int) {
            if (depth > 32) throw IOException("RFS：目錄層數過深")
            if (cluster == 0L) return // 空目錄可以沒有 cluster
            if (!visitedDirs.add(cluster)) throw IOException("RFS：目錄 cluster 迴圈：$cluster")
            for (e in readDirectory(cluster)) {
                val target = File(dir, e.name)
                if (sys.isSymlink(target)) sys.deleteTree(target)
                if (e.typeBits == 0xa000) {
                    // .btfs 型別位宣告 symlink：檔案內容就是目標路徑文字。
                    // 段 0 樣本未見此形狀（toolbox 是實體檔），這是防禦格：
                    // 真出現時建真連結，不靜默產出內容是路徑的普通檔。
                    if (target.exists()) sys.deleteTree(target)
                    if (e.size !in 1..4096) throw IOException("RFS：symlink 長度異常：${e.name}")
                    val link = String(readChain(e.cluster, 8192), 0, e.size.toInt(), Charsets.UTF_8)
                        .trimEnd('\u0000')
                    if (link.isEmpty()) throw IOException("RFS：symlink 目標為空：${e.name}")
                    sys.symlink(link, target)
                    if (e.uid != 0 || e.gid != 0) ownerSink?.invoke(target, e.uid, e.gid)
                    progress(++count)
                } else if (e.directory) {
                    if (!target.isDirectory && !target.mkdirs()) {
                        throw IOException("無法建立 $target")
                    }
                    dirModes.add(target to ((e.mode?.and(4095) ?: 493) or 448))
                    if (e.uid != 0 || e.gid != 0) ownerSink?.invoke(target, e.uid, e.gid)
                    walk(e.cluster, target, depth + 1)
                } else {
                    writeFile(e, target)
                    val fallback = if (dir.name in setOf("bin", "xbin", "sbin")) 493 else 420
                    sys.chmod(target, (e.mode?.and(4095) ?: fallback) or 128)
                    if (e.uid != 0 || e.gid != 0) ownerSink?.invoke(target, e.uid, e.gid)
                    progress(++count)
                }
            }
        }
        walk(rootCluster, dest, 0)
        for ((dir, mode) in dirModes) sys.chmod(dir, mode)
        if (count == 0) throw IOException("RFS：映像裡沒有檔案")
        return count
    }

    private fun clusterOffset(cluster: Long): Long = dataStart + (cluster - 2) * clusterSize

    private fun nextCluster(cluster: Long): Long {
        val off = cluster * 4
        if (off + 4 > fat.size) throw IOException("RFS：cluster 超出 FAT：$cluster")
        return fat.u32(off.toInt()) and 0x0fffffffL
    }

    /** 沿 FAT 鏈讀一串 cluster（目錄用）；[limit] 是總量上限。 */
    private fun readChain(start: Long, limit: Int): ByteArray {
        if (start == 0L) return ByteArray(0)
        val out = java.io.ByteArrayOutputStream()
        val seen = HashSet<Long>()
        var cluster = start
        while (true) {
            if (cluster < 2 || cluster >= clusterCount + 2) {
                throw IOException("RFS：cluster 異常：$cluster")
            }
            if (!seen.add(cluster)) throw IOException("RFS：cluster 鏈迴圈：$cluster")
            val buf = ByteArray(clusterSize)
            raf.seek(clusterOffset(cluster))
            raf.readFully(buf)
            out.write(buf)
            if (out.size() > limit) throw IOException("RFS：目錄過大")
            val next = nextCluster(cluster)
            if (next >= 0x0ffffff8L) break
            if (next < 2) throw IOException("RFS：cluster 鏈中斷：$cluster -> $next")
            cluster = next
        }
        return out.toByteArray()
    }

    private fun writeFile(e: Entry, dest: File) {
        if (e.size > 512L shl 20) throw IOException("RFS：檔案過大：${e.name}")
        RandomAccessFile(dest, "rw").use { out ->
            out.setLength(0)
            var left = e.size
            if (left == 0L) return
            val seen = HashSet<Long>()
            var cluster = e.cluster
            while (left > 0) {
                if (cluster < 2 || cluster >= clusterCount + 2) {
                    throw IOException("RFS：${e.name} cluster 異常：$cluster")
                }
                if (!seen.add(cluster)) throw IOException("RFS：${e.name} cluster 鏈迴圈")
                val n = minOf(left, clusterSize.toLong()).toInt()
                val buf = ByteArray(n)
                raf.seek(clusterOffset(cluster))
                raf.readFully(buf)
                out.write(buf)
                left -= n
                if (left > 0) {
                    val next = nextCluster(cluster)
                    if (next < 2 || next >= 0x0ffffff8L) {
                        throw IOException("RFS：${e.name} 資料不完整")
                    }
                    cluster = next
                }
            }
        }
    }

    private fun readDirectory(cluster: Long): List<Entry> {
        val data = readChain(cluster, 32 shl 20)
        val entries = ArrayList<Entry>()
        val lfn = HashMap<Int, String>()
        var lfnChecksum = -1
        // .btfs 只屬於緊貼在它前面的那一筆；中間隔了別的目錄項就不算。
        var btfsTarget: Entry? = null
        var o = 0
        while (o + 32 <= data.size) {
            val first = data[o].toInt() and 0xff
            if (first == 0) break
            val attr = data[o + 11].toInt() and 0xff
            when {
                first == 0xe5 -> { lfn.clear(); lfnChecksum = -1; btfsTarget = null }
                attr == 0x0f -> {
                    btfsTarget = null
                    val seq = first and 0x1f
                    if (first and 0x40 != 0) lfn.clear()
                    if (seq in 1..20) {
                        lfn[seq] = lfnPart(data, o)
                        lfnChecksum = data[o + 13].toInt() and 0xff
                    }
                }
                attr == 0xcf -> {
                    // .btfs 擴充項：權限與擁有者屬於前一筆檔案/目錄。
                    // 值域不合理就當沒看到，退回預設，不讓壞欄位拖垮匯入。
                    val rawMode = data.u16(o + 14)
                    val uid = data.u32(o + 16)
                    val gid = data.u32(o + 20)
                    val last = btfsTarget
                    // 實證 mode 只有權限位；若變體帶檔案型別位也只取低 12 位。
                    // mode 與 uid/gid 分開驗：一邊壞掉不連坐另一邊。
                    if (last != null) {
                        if (rawMode and 4095 != 0) {
                            last.mode = rawMode and 4095
                            last.typeBits = rawMode and 0xf000
                        }
                        if (uid < 100000 && gid < 100000) {
                            last.uid = uid.toInt()
                            last.gid = gid.toInt()
                        }
                    }
                    btfsTarget = null
                    lfn.clear(); lfnChecksum = -1
                }
                attr and 0x08 != 0 -> { lfn.clear(); lfnChecksum = -1; btfsTarget = null } // volume label
                else -> {
                    val name = longName(lfn, lfnChecksum, data, o) ?: shortName(data, o)
                    lfn.clear(); lfnChecksum = -1
                    // 子目錄的 "."／".." 直接跳過（不能 continue，
                    // 會跳過迴圈尾的 o += 32 變無限迴圈）。
                    if (name.isEmpty() || name == "." || name == "..") {
                        btfsTarget = null
                    } else {
                        if (name.contains('/') || name.contains('\\') || name.contains('\u0000')) {
                            throw IOException("RFS：檔名異常：$name")
                        }
                        val entry = Entry(
                            name,
                            attr and 0x10 != 0,
                            (data.u16(o + 20).toLong() shl 16) or data.u16(o + 26).toLong(),
                            data.u32(o + 28),
                        )
                        entries.add(entry)
                        btfsTarget = entry
                    }
                }
            }
            o += 32
        }
        return entries
    }

    private fun lfnPart(data: ByteArray, o: Int): String {
        val sb = StringBuilder()
        for (range in listOf(1..10, 14..25, 28..31)) {
            var i = range.first
            while (i <= range.last) {
                sb.append(data.u16(o + i).toChar())
                i += 2
            }
        }
        return sb.toString()
    }

    private fun longName(lfn: Map<Int, String>, checksum: Int, data: ByteArray, o: Int): String? {
        if (lfn.isEmpty() || checksum != shortChecksum(data, o)) return null
        val max = lfn.keys.maxOrNull() ?: return null
        if ((1..max).any { it !in lfn }) return null
        val name = (1..max).joinToString("") { lfn[it]!! }
            .substringBefore('\u0000').trimEnd('\uffff')
        return name.ifEmpty { null }
    }

    private fun shortChecksum(data: ByteArray, o: Int): Int {
        var sum = 0
        for (i in 0 until 11) {
            sum = ((sum and 1) shl 7) + (sum ushr 1) + (data[o + i].toInt() and 0xff)
            sum = sum and 0xff
        }
        return sum
    }

    private fun shortName(data: ByteArray, o: Int): String {
        fun part(off: Int, len: Int, lower: Boolean): String {
            val bytes = data.copyOfRange(o + off, o + off + len)
            if (bytes.isNotEmpty() && bytes[0] == 0x05.toByte()) bytes[0] = 0xe5.toByte()
            val s = String(bytes, Charsets.ISO_8859_1).trimEnd(' ')
            return if (lower) s.lowercase() else s
        }
        // NTRes（offset 12）：0x08 檔名小寫、0x10 副檔名小寫。
        val nt = data[o + 12].toInt() and 0xff
        val base = part(0, 8, nt and 0x08 != 0)
        val ext = part(8, 3, nt and 0x10 != 0)
        return if (ext.isEmpty()) base else "$base.$ext"
    }

    override fun close() = raf.close()

    companion object {
        /** [head] 至少 512 位元組：FAT32 BPB 的形狀檢查。 */
        fun matches(head: ByteArray): Boolean {
            if (head.size < 512) return false
            val bps = head.u16(11)
            val spc = head[13].toInt() and 0xff
            return bps in setOf(512, 1024, 2048, 4096) &&
                spc > 0 && spc and (spc - 1) == 0 &&
                head.u16(14) > 0 && (head[16].toInt() and 0xff) >= 1 &&
                head.u16(17) == 0 && head.u32(36) > 0 && head.u32(44) >= 2 &&
                String(head, 82, 8, Charsets.ISO_8859_1) == "FAT32   " &&
                head[510] == 0x55.toByte() && head[511] == 0xaa.toByte()
        }
    }
}
