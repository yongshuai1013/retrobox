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
            // 不可穿過符號連結寫檔（例如 etc -> /system/etc 會指到主機）。
            var parent = dest
            var unsafe = false
            for (p in parts.dropLast(1)) {
                parent = File(parent, p)
                if (sys.isSymlink(parent)) unsafe = true
                else if (!parent.isDirectory) parent.mkdirs()
            }
            if (unsafe) continue
            val target = File(parent, parts.last())
            when (mode and 0xF000) {
                0x4000 -> if (!target.isDirectory && !sys.isSymlink(target)) {
                    target.mkdirs()
                    sys.chmod(target, (mode and 511) or 448)
                }
                0x8000 -> {
                    if (sys.isSymlink(target) || target.isFile) sys.deleteTree(target)
                    target.writeBytes(data)
                    sys.chmod(target, (mode and 511) or 128)
                }
                0xA000 -> if (!target.exists() && !sys.isSymlink(target)) {
                    sys.symlink(String(data, Charsets.UTF_8), target)
                }
            }
        }
    }
}
