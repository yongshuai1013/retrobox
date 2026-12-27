package app.retrobox.core

import java.io.File
import java.io.IOException
import java.io.RandomAccessFile

/**
 * ext4 映像寫入器：把一個目錄樹（分區內容）寫成真正的 ext4 映像檔，
 * 供分區備份輸出原廠風格的 system.img/vendor.img/data.img。
 * 設計取捨（與唯讀的 [Ext4] 對齊）：
 *  - 4K 區塊、128 位元組 inode、extent 樹（深度 0，每檔最多 4 段，單段上限
 *    32767 區塊以符合 reader 對 ee_len=32768 的處理）、線性目錄（無 htree）。
 *  - 不開 metadata_csum / 64bit / journal / flex_bg 等 feature，免去各處校驗和；
 *    核心與 e2fsck 都接受這種最簡形式。
 *  - uid/gid 取客體視角（[FileOwners] 對照，缺省 root）；保留 mode、symlink、
 *    裝置節點、hardlink、mtime。xattr 不保留（與 [Ext4.extract] 的行為一致）。
 */
class Ext4Writer(
    private val sys: Sys,
    private val owners: Map<String, IntArray>,
) {
    private val blockSize = 4096
    private val inodeSize = 128
    private val inodesPerGroup = 2048
    private val blocksPerGroup = 32768

    private data class Extent(val logical: Long, val phys: Long, val len: Long)

    private class Node(
        val file: File,
        val stat: Stat,
        val uid: Int,
        val gid: Int,
        val linkTarget: String?,
    ) {
        val children = ArrayList<Node>()
        var name = ""
        var inode = 0
        var links = 1
        var extents: List<Extent> = emptyList()
        var dataBlocks = 0L
    }

    /** 掃描 + 分配 inode（不含 root 的子項遞迴；root inode=2）。 */
    private fun scan(root: File): Node {
        val hardlinks = HashMap<String, Node>()

        fun build(file: File, name: String): Node {
            val st = sys.stat(file) ?: throw IOException("讀不到檔案狀態：$file")
            val (uid, gid) = FileOwners.resolve(owners, st)
            val type = st.mode and 0xF000
            val node = Node(file, st, uid, gid, if (type == 0xA000) sys.readlink(file.path) else null)
            node.name = name
            if (type == 0x4000) {
                val kids = file.listFiles()?.sortedBy { it.name } ?: emptyList()
                for (k in kids) node.children.add(build(k, k.name))
            } else if (type == 0x8000 && st.nlink > 1) {
                val key = FileOwners.key(st.dev, st.ino)
                val prev = hardlinks[key]
                if (prev != null) {
                    prev.links++
                    return prev
                }
                hardlinks[key] = node
            }
            return node
        }
        return build(root, "")
    }

    private fun dirEntrySize(nameLen: Int) = (8 + nameLen + 3) / 4 * 4

    /** 目錄資料打包成區塊（[.]/[..] + 子項）。回傳每個區塊的內容長度（固定 blockSize）。 */
    private fun packDir(dir: Node, parentInode: Int): List<ByteArray> {
        val blocks = ArrayList<ByteArray>()
        var cur = ByteArray(blockSize)
        var used = 0
        var lastEntryOffset = -1

        fun putEntry(inode: Int, nameBytes: ByteArray, fileType: Int) {
            val need = dirEntrySize(nameBytes.size)
            if (used > 0 && used + need > blockSize) {
                // 收尾前一個 entry：rec_len 拉到區塊尾
                cur.putU16(lastEntryOffset + 4, blockSize - lastEntryOffset)
                blocks.add(cur)
                cur = ByteArray(blockSize)
                used = 0
            }
            lastEntryOffset = used
            cur.putU32(used, inode.toLong())
            cur.putU16(used + 4, need)
            cur[used + 6] = nameBytes.size.toByte()
            cur[used + 7] = fileType.toByte()
            System.arraycopy(nameBytes, 0, cur, used + 8, nameBytes.size)
            used += need
        }

        putEntry(dir.inode, ".".toByteArray(Charsets.UTF_8), 2)
        putEntry(parentInode, "..".toByteArray(Charsets.UTF_8), 2)
        for (child in dir.children) {
            val ft = when (child.stat.mode and 0xF000) {
                0x4000 -> 2
                0x8000 -> 1
                0xA000 -> 3
                0x2000 -> 4
                0x6000 -> 5
                0x1000 -> 6
                0xC000 -> 7
                else -> 0
            }
            putEntry(child.inode, child.name.toByteArray(Charsets.UTF_8), ft)
        }
        cur.putU16(lastEntryOffset + 4, blockSize - lastEntryOffset)
        blocks.add(cur)
        return blocks
    }

    /** 預估節點需要的資料區塊數（目錄需先知道子項 inode 才能打包，但大小與 inode 無關）。 */
    private fun dataBlockCount(node: Node): Long {
        val type = node.stat.mode and 0xF000
        return when (type) {
            0x8000 -> (node.stat.size + blockSize - 1) / blockSize
            0x4000 -> {
                var blocks = 1L
                var used = dirEntrySize(1) + dirEntrySize(2)
                for (c in node.children) {
                    val need = dirEntrySize(c.name.toByteArray(Charsets.UTF_8).size)
                    if (used + need > blockSize) {
                        blocks++
                        used = 0
                    }
                    used += need
                }
                blocks
            }
            0xA000 -> if ((node.linkTarget?.toByteArray(Charsets.UTF_8)?.size ?: 0) < 60) 0 else 1
            else -> 0
        }
    }

    fun write(root: File, out: File, progress: (done: Int, total: Int) -> Unit = { _, _ -> }) {
        val rootNode = scan(root)
        // 分配 inode 號：root=2，其餘從 11 起（1..10 是保留 inode 的慣例位置）
        val all = ArrayList<Node>()
        var nextIno = 11
        fun assign(node: Node, isRoot: Boolean) {
            if (node.inode == 0) {
                node.inode = if (isRoot) 2 else nextIno++
            }
            all.add(node)
            for (c in node.children) assign(c, false)
        }
        assign(rootNode, true)

        var neededData = 0L
        val nodeBlocks = HashMap<Node, Long>()
        for (n in all.distinct()) {
            val b = dataBlockCount(n)
            nodeBlocks[n] = b
            neededData += b
        }
        val neededInodes = nextIno
        val inodeTableBlocks = (inodesPerGroup * inodeSize + blockSize - 1) / blockSize

        // 決定群組數：每組 = 超級區塊備份(1) + GDT 備份 + block bitmap(1) + inode bitmap(1) + inode table
        var groups = 1
        var gdtBlocks = 1
        var metaPerGroup = 0
        while (true) {
            gdtBlocks = (groups * 32 + blockSize - 1) / blockSize
            metaPerGroup = 1 + gdtBlocks + 2 + inodeTableBlocks
            val capacity = groups.toLong() * (blocksPerGroup - metaPerGroup)
            val inodeCapacity = groups.toLong() * inodesPerGroup
            if (capacity >= neededData && inodeCapacity >= neededInodes) break
            groups++
        }
        val totalBlocks = groups.toLong() * blocksPerGroup

        // 分配資料區塊：順序分配，跨群組時切段（extent）。每檔最多 4 段。
        val groupUsedBlocks = LongArray(groups)
        val groupUsedInodes = IntArray(groups)
        val groupDirs = IntArray(groups)
        for (n in all.distinct()) {
            groupUsedInodes[(n.inode - 1) / inodesPerGroup]++
            if (n.stat.mode and 0xF000 == 0x4000) groupDirs[(n.inode - 1) / inodesPerGroup]++
        }
        var curGroup = 0
        var curOffset = metaPerGroup // 群組內的區塊位移
        fun alloc(countBlocks: Long, node: Node): List<Extent> {
            val extents = ArrayList<Extent>()
            var logical = 0L
            var left = countBlocks
            while (left > 0) {
                if (curOffset >= blocksPerGroup) {
                    curGroup++
                    curOffset = metaPerGroup
                    if (curGroup >= groups) throw IOException("ext4 分區容量不足")
                }
                val take = minOf(left, (blocksPerGroup - curOffset).toLong(), 32767L)
                val phys = curGroup.toLong() * blocksPerGroup + curOffset
                extents.add(Extent(logical, phys, take))
                groupUsedBlocks[curGroup] += take
                logical += take
                curOffset += take.toInt()
                left -= take
                if (extents.size > 4) throw IOException("檔案需要的 extent 超過 4 段（>${4L * 32767 * blockSize} 位元組）：${node.file}")
            }
            return extents
        }
        for (n in all.distinct()) {
            val b = nodeBlocks[n] ?: 0
            n.dataBlocks = b
            n.extents = if (b > 0) alloc(b, n) else emptyList()
        }

        // 寫映像
        RandomAccessFile(out, "rw").use { raf ->
            raf.setLength(0)
            raf.setLength(totalBlocks * blockSize)
            val now = (System.currentTimeMillis() / 1000).toInt()
            val freeBlocks = totalBlocks - groups.toLong() * metaPerGroup - neededData
            val freeInodes = groups * inodesPerGroup - groupUsedInodes.sum() - 10 // 保留 inode

            fun blockTable(group: Int): Long = group.toLong() * blocksPerGroup
            fun blockBitmapBlock(group: Int): Long = blockTable(group) + 1 + gdtBlocks
            fun inodeBitmapBlock(group: Int): Long = blockTable(group) + 1 + gdtBlocks + 1
            fun inodeTableBlock(group: Int): Long = blockTable(group) + 1 + gdtBlocks + 2

            // 群組描述符
            val gdt = ByteArray(gdtBlocks * blockSize)
            for (g in 0 until groups) {
                val o = g * 32
                gdt.putU32(o, blockBitmapBlock(g))
                gdt.putU32(o + 4, inodeBitmapBlock(g))
                gdt.putU32(o + 8, inodeTableBlock(g))
                val freeI = inodesPerGroup - groupUsedInodes[g] - if (g == 0) 10 else 0
                gdt.putU16(o + 12, (blocksPerGroup - metaPerGroup - groupUsedBlocks[g]).toInt())
                gdt.putU16(o + 14, freeI)
                gdt.putU16(o + 16, groupDirs[g])
                gdt.putU16(o + 26, freeI)
            }
            // 超級區塊（主 + 每組備份；s_block_group_nr 依組別不同）
            fun superblock(group: Int): ByteArray {
                val sb = ByteArray(1024)
                sb.putU32(0, groups.toLong() * inodesPerGroup)
                sb.putU32(4, totalBlocks)
                sb.putU32(12, freeBlocks)
                sb.putU32(16, freeInodes.toLong())
                sb.putU32(20, 0) // first_data_block
                sb.putU32(24, 2) // log_block_size (1024<<2=4096)
                sb.putU32(28, 2)
                sb.putU32(32, blocksPerGroup.toLong())
                sb.putU32(36, blocksPerGroup.toLong())
                sb.putU32(40, inodesPerGroup.toLong())
                sb.putU32(44, now.toLong())
                sb.putU32(48, now.toLong())
                sb.putU16(52, 0)
                sb.putU16(54, 0xFFFF) // max_mnt_count = -1
                sb.putU16(56, 0xEF53)
                sb.putU16(58, 1) // state clean
                sb.putU16(60, 1) // errors continue
                sb.putU32(64, now.toLong())
                sb.putU32(72, 0) // creator_os Linux
                sb.putU32(76, 1) // rev_level dynamic
                sb.putU32(84, 11) // first_ino
                sb.putU16(88, inodeSize)
                sb.putU16(90, group)
                sb.putU32(92, 0) // compat
                sb.putU32(96, 0x42) // incompat: FILETYPE(0x2) | EXTENTS(0x40)
                sb.putU32(100, 0x1) // ro_compat: SPARSE_SUPER
                sb.putU32(272, now.toLong()) // mkfs_time
                return sb
            }
            for (g in 0 until groups) {
                raf.seek(blockTable(g) * blockSize + 1024)
                raf.write(superblock(g))
                raf.seek(blockTable(g) * blockSize + blockSize)
                raf.write(gdt)
            }

            // 區塊 / inode bitmap
            for (g in 0 until groups) {
                val bb = ByteArray(blockSize)
                // metadata 區塊
                for (i in 0 until metaPerGroup) setBit(bb, i)
                // 已分配資料區塊：掃所有 extents 落在本組的段
                for (n in all.distinct()) {
                    for (e in n.extents) {
                        if (e.phys / blocksPerGroup == g.toLong()) {
                            var b = (e.phys % blocksPerGroup).toInt()
                            var left = e.len.toInt()
                            while (left > 0) {
                                setBit(bb, b)
                                b++
                                left--
                            }
                        }
                    }
                }
                raf.seek(blockBitmapBlock(g) * blockSize)
                raf.write(bb)

                val ib = ByteArray(blockSize)
                if (g == 0) for (i in 0 until 10) setBit(ib, i) // 保留 inode 1..10
                for (n in all.distinct()) {
                    if ((n.inode - 1) / inodesPerGroup == g) setBit(ib, (n.inode - 1) % inodesPerGroup)
                }
                raf.seek(inodeBitmapBlock(g) * blockSize)
                raf.write(ib)
            }

            // inode table 與資料
            val parentMap = HashMap<Node, Node>()
            fun linkParents(node: Node) {
                for (c in node.children) {
                    parentMap[c] = node
                    linkParents(c)
                }
            }
            linkParents(rootNode)

            fun writeInode(node: Node) {
                val buf = ByteArray(inodeSize)
                buf.putU16(0, node.stat.mode)
                buf.putU16(2, node.uid and 0xFFFF)
                val isDir = node.stat.mode and 0xF000 == 0x4000
                val isLink = node.stat.mode and 0xF000 == 0xA000
                val type = node.stat.mode and 0xF000
                buf.putU32(4, node.stat.size and 0xffffffffL)
                val t = node.stat.mtime
                buf.putU32(8, t)
                buf.putU32(12, t)
                buf.putU32(16, t)
                buf.putU16(24, node.gid and 0xFFFF)
                buf.putU16(26, node.links)
                buf.putU32(28, node.dataBlocks * (blockSize / 512))
                val useExtents = (type == 0x8000 || type == 0x4000) ||
                    (isLink && node.dataBlocks > 0)
                buf.putU32(32, if (useExtents) 0x80000L else 0)
                if (type == 0x8000) buf.putU32(108, node.stat.size shr 32)
                when {
                    useExtents -> {
                        buf.putU16(40, 0xF30A)
                        buf.putU16(42, node.extents.size)
                        buf.putU16(44, 4)
                        buf.putU16(46, 0)
                        node.extents.forEachIndexed { i, e ->
                            val o = 40 + 12 + i * 12
                            buf.putU32(o, e.logical)
                            buf.putU16(o + 4, e.len.toInt())
                            buf.putU16(o + 6, (e.phys shr 32).toInt())
                            buf.putU32(o + 8, e.phys and 0xffffffffL)
                        }
                    }
                    isLink -> {
                        val target = node.linkTarget?.toByteArray(Charsets.UTF_8) ?: ByteArray(0)
                        System.arraycopy(target, 0, buf, 40, minOf(target.size, 60))
                    }
                    type == 0x2000 || type == 0x6000 -> {
                        buf.putU32(40, makedev(devMajor(node.stat.rdev), devMinor(node.stat.rdev)))
                    }
                }
                val group = (node.inode - 1) / inodesPerGroup
                val index = (node.inode - 1) % inodesPerGroup
                raf.seek(inodeTableBlock(group) * blockSize + index.toLong() * inodeSize)
                raf.write(buf)
            }

            var doneCount = 0
            val totalNodes = all.distinct().size
            for (n in all.distinct()) {
                writeInode(n)
                if (n.stat.mode and 0xF000 == 0x4000) {
                    val parent = parentMap[n]?.inode ?: 2
                    val packed = packDir(n, parent)
                    check(packed.size.toLong() == n.dataBlocks) { "目錄區塊數不一致" }
                    packed.forEachIndexed { i, blockBytes ->
                        val e = n.extents.first { i.toLong() >= it.logical && i.toLong() < it.logical + it.len }
                        val phys = e.phys + (i - e.logical)
                        raf.seek(phys * blockSize)
                        raf.write(blockBytes)
                    }
                } else if (n.stat.mode and 0xF000 == 0x8000 && n.dataBlocks > 0) {
                    n.file.inputStream().use { input ->
                        val buf = ByteArray(65536)
                        // extents 是整區塊，檔案大小通常不是區塊倍數：
                        // 最後一塊的尾巴要補零，不能要求 input 讀滿
                        // 整塊（備份失敗截圖 20261227-1326：AccountManager.apk
                        // 讀到 EOF 還差 padding，被誤判檔案讀取中斷）。
                        // 真中斷只認 remaining 還沒讀完就 EOF。
                        var remaining = n.stat.size
                        var fe = 0
                        while (fe < n.extents.size) {
                            val e = n.extents[fe]
                            raf.seek(e.phys * blockSize)
                            var left = e.len * blockSize
                            while (left > 0) {
                                if (remaining <= 0) {
                                    val pad = minOf(left, buf.size.toLong()).toInt()
                                    raf.write(ByteArray(pad))
                                    left -= pad
                                    continue
                                }
                                val want = minOf(left, remaining, buf.size.toLong()).toInt()
                                val rd = input.read(buf, 0, want)
                                if (rd < 0) throw IOException("檔案讀取中斷：${n.file}")
                                raf.write(buf, 0, rd)
                                left -= rd
                                remaining -= rd
                            }
                            fe++
                        }
                    }
                } else if (n.stat.mode and 0xF000 == 0xA000 && n.dataBlocks > 0) {
                    val target = n.linkTarget?.toByteArray(Charsets.UTF_8) ?: ByteArray(0)
                    val e = n.extents.first()
                    raf.seek(e.phys * blockSize)
                    raf.write(target)
                }
                progress(++doneCount, totalNodes)
            }
        }
    }

    private fun setBit(bitmap: ByteArray, bit: Int) {
        bitmap[bit / 8] = (bitmap[bit / 8].toInt() or (1 shl (bit % 8))).toByte()
    }
}
