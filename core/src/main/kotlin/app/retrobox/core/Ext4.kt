package app.retrobox.core

import java.io.Closeable
import java.io.File
import java.io.IOException
import java.io.RandomAccessFile

/**
 * 唯讀的 ext2/3/4 走訪器，只做一件事：把整個檔案系統解到主機目錄
 * （保留符號連結與權限位元）。支援 extent 樹、傳統區塊對映、64bit 描述元。
 * [baseOffset] 是分割區在映像檔裡的起始位置（GPT 磁碟映像時非 0，見 Gpt）。
 */
class Ext4(image: File, private val baseOffset: Long = 0) : Closeable {
    private val raf = RandomAccessFile(image, "r")
    private val blockSize: Int
    private val inodesPerGroup: Long
    private val inodeSize: Int
    private val inodeTables: LongArray

    private class Inode(val mode: Int, val size: Long, val flags: Long, val block: ByteArray)

    private class Extent(val logical: Long, val physical: Long, val count: Long, val zero: Boolean)

    init {
        val sb = read(1024, 1024)
        if (sb.u16(56) != 0xEF53) throw IOException("不是 ext4 映像（超級區塊標記錯誤）")
        blockSize = 1024 shl sb.i32(24)
        inodesPerGroup = sb.u32(40)
        inodeSize = if (sb.u32(76) >= 1) sb.u16(88) else 128
        val incompat = sb.i32(96)
        if (incompat and 0x8000 != 0) throw IOException("不支援 inline_data 映像")
        val desc = if (incompat and 0x80 != 0) maxOf(32, sb.u16(254)) else 32
        val blocks = sb.u32(4)
        val first = sb.u32(20)
        val perGroup = sb.u32(32)
        val groups = ((blocks - first + perGroup - 1) / perGroup).toInt()
        val gdt = read((first + 1) * blockSize, groups * desc)
        inodeTables = LongArray(groups) { g ->
            val o = g * desc
            gdt.u32(o + 8) or (if (desc >= 64) gdt.u32(o + 40) shl 32 else 0)
        }
    }

    private fun read(pos: Long, len: Int): ByteArray {
        val b = ByteArray(len)
        raf.seek(baseOffset + pos)
        raf.readFully(b)
        return b
    }

    private fun inode(n: Long): Inode {
        val group = ((n - 1) / inodesPerGroup).toInt()
        val index = (n - 1) % inodesPerGroup
        val b = read(inodeTables[group] * blockSize + index * inodeSize, 128)
        val mode = b.u16(0)
        var size = b.u32(4)
        if (mode and 0xF000 == 0x8000) size = size or (b.u32(108) shl 32)
        return Inode(mode, size, b.u32(32), b.copyOfRange(40, 100))
    }

    /** 回傳依邏輯區塊排序的區段（空洞不列出）。 */
    private fun extents(ino: Inode): List<Extent> {
        val out = ArrayList<Extent>()
        if (ino.flags and 0x80000 != 0L) {
            walkExtentNode(ino.block, out, 0)
        } else {
            val need = (ino.size + blockSize - 1) / blockSize
            var logical = 0L
            val per = blockSize / 4L
            for (i in 0 until 12) {
                if (logical >= need) break
                val p = ino.block.u32(i * 4)
                if (p != 0L) out.add(Extent(logical, p, 1, false))
                logical++
            }
            var span = per
            for (level in 1..3) {
                if (logical >= need) break
                walkIndirect(ino.block.u32((11 + level) * 4), level, logical, need, out)
                logical += span
                span *= per
            }
        }
        return out
    }

    private fun walkExtentNode(node: ByteArray, out: MutableList<Extent>, level: Int) {
        if (node.u16(0) != 0xF30A || level > 5) throw IOException("extent 樹損毀")
        val entries = node.u16(2)
        val depth = node.u16(6)
        for (i in 0 until entries) {
            val o = 12 + i * 12
            if (depth == 0) {
                var len = node.u16(o + 4).toLong()
                val uninit = len > 32768
                if (uninit) len -= 32768
                val phys = node.u32(o + 8) or (node.u16(o + 6).toLong() shl 32)
                out.add(Extent(node.u32(o), phys, len, uninit))
            } else {
                val child = node.u32(o + 4) or (node.u16(o + 8).toLong() shl 32)
                walkExtentNode(read(child * blockSize, blockSize), out, level + 1)
            }
        }
    }

    private fun walkIndirect(block: Long, level: Int, base: Long, need: Long, out: MutableList<Extent>) {
        if (block == 0L) return
        val b = read(block * blockSize, blockSize)
        val per = blockSize / 4
        var span = 1L
        repeat(level - 1) { span *= per }
        for (i in 0 until per) {
            val logical = base + i * span
            if (logical >= need) return
            val p = b.u32(i * 4)
            if (p == 0L) continue
            if (level == 1) out.add(Extent(logical, p, 1, false))
            else walkIndirect(p, level - 1, logical, need, out)
        }
    }

    private fun content(ino: Inode, limit: Int): ByteArray {
        if (ino.size > limit) throw IOException("檔案過大")
        val data = ByteArray(ino.size.toInt())
        for (e in extents(ino)) {
            if (e.zero) continue
            val off = e.logical * blockSize
            if (off >= data.size) continue
            val len = minOf(e.count * blockSize, data.size - off).toInt()
            raf.seek(baseOffset + e.physical * blockSize)
            raf.readFully(data, off.toInt(), len)
        }
        return data
    }

    private fun writeFile(ino: Inode, dest: File) {
        val buf = ByteArray(maxOf(blockSize, 65536))
        RandomAccessFile(dest, "rw").use { out ->
            out.setLength(0)
            for (e in extents(ino)) {
                if (e.zero) continue
                var off = e.logical * blockSize
                var left = minOf(e.count * blockSize, ino.size - off)
                var src = baseOffset + e.physical * blockSize
                while (left > 0) {
                    val n = minOf(left, buf.size.toLong()).toInt()
                    raf.seek(src)
                    raf.readFully(buf, 0, n)
                    out.seek(off)
                    out.write(buf, 0, n)
                    off += n
                    src += n
                    left -= n
                }
            }
            out.setLength(ino.size)
        }
    }

    /**
     * 解出整個檔案系統到 [dest]。回傳解出的檔案數。
     * [ownerSink] 若有，每個解出的項目（目錄/檔案/連結）以其 inode 的 uid/gid 回呼，
     * 供還原備份時重建 FileOwners 對照表（新檔案的 inode 已不同）。
     */
    fun extract(
        dest: File, sys: Sys, progress: (Int) -> Unit = {},
        ownerSink: ((File, Int, Int) -> Unit)? = null,
    ): Int {
        var count = 0
        fun walk(ino: Inode, dir: File, depth: Int) {
            if (depth > 32) throw IOException("目錄層數過深")
            if (!dir.isDirectory && !dir.mkdirs()) throw IOException("無法建立 $dir")
            val data = content(ino, 16 shl 20)
            var o = 0
            while (o + 8 <= data.size) {
                val num = data.u32(o)
                val recLen = data.u16(o + 4)
                val nameLen = data[o + 6].toInt() and 0xff
                if (recLen < 8) break
                if (num != 0L && nameLen > 0) {
                    val name = String(data, o + 8, nameLen, Charsets.UTF_8)
                    if (name != "." && name != ".." && !name.contains('/') && !name.contains('\u0000') &&
                        !(depth == 0 && name == "lost+found")
                    ) {
                        val child = inode(num)
                        val target = File(dir, name)
                        when (child.mode and 0xF000) {
                            0x4000 -> {
                                walk(child, target, depth + 1)
                                sys.chmod(target, (child.mode and 511) or 448)
                            }
                            0x8000 -> {
                                writeFile(child, target)
                                sys.chmod(target, (child.mode and 511) or 128)
                                progress(++count)
                            }
                            0xA000 -> {
                                val link = if (child.size < 60 && child.flags and 0x80000 == 0L) {
                                    String(child.block, 0, child.size.toInt(), Charsets.UTF_8)
                                } else {
                                    String(content(child, 4096), Charsets.UTF_8)
                                }
                                sys.symlink(link, target)
                            }
                        }
                    }
                }
                o += recLen
            }
        }
        walk(inode(2), dest, 0)
        return count
    }

    override fun close() = raf.close()
}
