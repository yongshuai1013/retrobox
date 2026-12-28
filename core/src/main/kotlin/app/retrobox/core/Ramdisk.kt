package app.retrobox.core

import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.util.zip.GZIPInputStream
import java.util.zip.Inflater

/**
 * boot.img 裡的 ramdisk 解包（gzip + cpio newc）。
 * Android 8.0 的原廠映像多半是 header v0 或 v1：兩者的 kernel_size /
 * ramdisk_size / page_size 欄位位置相同，ramdisk 也都緊跟在 kernel 之後，
 * 所以同一個偏移公式適用（v1 多出的 recovery_dtbo 段落在 ramdisk 之後）。
 * header v3 起（Android 11+）欄位搬移，公式不再成立，直接報錯。
 */
object Ramdisk {
    fun fromBootImage(boot: ByteArray): ByteArray {
        if (boot.size < 2048 || String(boot, 0, 8, Charsets.ISO_8859_1) != "ANDROID!") {
            throw IOException("boot.img 格式錯誤")
        }
        val kernelSize = boot.u32(8)
        val ramdiskSize = boot.u32(16)
        val page = boot.u32(36)
        // v1 起偏移 40 是 header_version；v0 在那裡是 unused[0]（通常為 0）。
        val headerVersion = boot.u32(40)
        if (headerVersion >= 3) throw IOException("不支援的 boot image header v$headerVersion（需要 v0–v2）")
        if (page !in 2048L..16384L) throw IOException("boot.img 分頁大小異常：$page")
        val start = page * (1 + (kernelSize + page - 1) / page)
        if (start + ramdiskSize > boot.size) throw IOException("boot.img 不完整")
        return boot.copyOfRange(start.toInt(), (start + ramdiskSize).toInt())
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
     * ramdisk（gzip+cpio 或裸 cpio）裡的條目名集合，不解資料本體。
     * 給「這份 ramdisk 能不能合成 recovery」這類先判用；格式不對
     * 回空集合，不丟例外（判不出就當沒有）。
     */
    fun entryNames(ramdisk: ByteArray): Set<String> {
        val names = HashSet<String>()
        runCatching {
            val input: InputStream = if (ramdisk.size >= 2 &&
                ramdisk[0] == 0x1f.toByte() && ramdisk[1] == 0x8b.toByte()
            ) {
                GZIPInputStream(ByteArrayInputStream(ramdisk))
            } else {
                ByteArrayInputStream(ramdisk)
            }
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
        // boot.img 的 ramdisk 是 gzip+cpio；zImage 抽出的是裸 cpio。
        val input: InputStream = if (ramdisk.size >= 2 &&
            ramdisk[0] == 0x1f.toByte() && ramdisk[1] == 0x8b.toByte()
        ) {
            GZIPInputStream(ByteArrayInputStream(ramdisk))
        } else {
            ByteArrayInputStream(ramdisk)
        }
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
