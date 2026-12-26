package app.retrobox.core

import java.io.ByteArrayInputStream
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.util.zip.GZIPInputStream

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

    fun extract(ramdisk: ByteArray, dest: File, sys: Sys) {
        val input: InputStream = GZIPInputStream(ByteArrayInputStream(ramdisk))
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
