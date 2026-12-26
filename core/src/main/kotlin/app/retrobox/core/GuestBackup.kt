package app.retrobox.core

import app.retrobox.core.boot.BootImage
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.util.zip.GZIPOutputStream

/**
 * 客體分區備份/還原：把各分區輸出成原廠風格的映像檔，可還原回客體（也可被
 * [Importer] 重新匯入）：boot.img（ramdisk cpio+gzip，kernel 沿用匯入時保留的
 * 原廠 kernel）、system.img / vendor.img / product.img / data.img（ext4 經
 * Android sparse 包裝）。備份與還原都必須在客體停止時進行。
 * [dest]/[src] 是已備妥的一般目錄（Android 端經 SAF 選定後由 app 層搬運）。
 */
object GuestBackup {
    /** tree 根目錄下不屬於 ramdisk 的目錄（分區或執行期重建者）。 */
    private val NOT_RAMDISK = setOf("system", "vendor", "product", "data", "cache", "dev", "proc", "sys")
    private val IMAGE_PARTITIONS = listOf("system", "vendor", "product", "data")

    /** 這套客體有哪些可備份的分區（data 依 [includeData]）。 */
    fun partitions(paths: GuestPaths, includeData: Boolean): List<String> {
        val out = ArrayList<String>()
        out.add("boot")
        for (name in IMAGE_PARTITIONS) {
            if (name == "data" && !includeData) continue
            val dir = File(paths.tree, name)
            if (!dir.isDirectory) continue
            if ((name == "vendor" || name == "product") && dir.list().isNullOrEmpty()) continue
            out.add(name)
        }
        return out
    }

    fun backup(
        paths: GuestPaths, sys: Sys, dest: File, includeData: Boolean,
        progress: (String, Int) -> Unit = { _, _ -> },
    ) {
        dest.mkdirs()
        val owners = FileOwners.load(paths.owners)
        val parts = partitions(paths, includeData)
        val totalSteps = parts.size + 1
        var step = 0
        fun tick(label: String) {
            step++
            progress(label, step * 100 / totalSteps)
        }

        // --- boot.img（ramdisk） ---
        val ramdiskGz = ByteArrayOutputStream().use { bytes ->
            GZIPOutputStream(bytes).use { gz ->
                Cpio.write(collectRamdisk(paths.tree, sys, owners), gz)
            }
            bytes.toByteArray()
        }
        val kernel = if (paths.kernel.isFile) paths.kernel.readBytes() else ByteArray(0)
        val info = FirmwareInfo.load(paths.info)
        File(dest, "boot.img").outputStream().use { out ->
            BootImage.build(
                out, kernel, ramdiskGz,
                osVersionRaw = BootImage.encodeOsVersion(info?.release),
            )
        }
        tick("boot.img")

        // --- system/vendor/product/data（ext4 → sparse） ---
        val tmpRaw = File(paths.root, "backup.raw")
        try {
            for (name in parts) {
                if (name == "boot") continue
                val dir = File(paths.tree, name)
                Ext4Writer(sys, owners).write(dir, tmpRaw) { done, total ->
                    progress("$name.img", if (total == 0) 100 else done * 100 / total)
                }
                SparseImage.writeSparse(tmpRaw, File(dest, "$name.img"))
                tmpRaw.delete()
                tick("$name.img")
            }
        } finally {
            tmpRaw.delete()
        }
    }

    fun restore(
        paths: GuestPaths, sys: Sys, src: File,
        progress: (String) -> Unit = {},
    ) {
        val applied = ArrayList<String>()

        // --- boot.img → ramdisk 覆寫回 tree 根 ---
        val bootFile = File(src, "boot.img")
        if (bootFile.isFile) {
            val data = readBounded(bootFile, 256 shl 20)
            val info = BootImage.parse(data)
            val ramdisk = info.ramdisk(data)
            if (ramdisk.size < 2 || ramdisk[0] != 0x1f.toByte() || ramdisk[1] != 0x8b.toByte()) {
                throw IOException("boot.img 的 ramdisk 不是 gzip 格式（新版 Android 的 lz4 映像不受支援）")
            }
            Ramdisk.extract(ramdisk, paths.tree, sys)
            applied.add("boot.img")
            progress("boot.img")
        }

        val tmpRaw = File(paths.root, "restore.raw")
        val ownerEntries = ArrayList<Triple<File, Int, Int>>()
        try {
            for (name in IMAGE_PARTITIONS) {
                val img = File(src, "$name.img")
                if (!img.isFile) continue
                val target = File(paths.tree, name)
                val fresh = File(paths.tree, "$name.restore-new")
                if (fresh.exists()) sys.deleteTree(fresh)
                img.inputStream().use { SparseImage.writeRaw(it, tmpRaw) }
                Ext4(tmpRaw).use { ext4 ->
                    ext4.extract(fresh, sys, {}, { file, uid, gid ->
                        // 路徑換成最終位置（rename 後 inode 不變）供 owners 追記
                        val rel = file.path.removePrefix(fresh.path)
                        ownerEntries.add(Triple(File(target.path + rel), uid, gid))
                    })
                }
                tmpRaw.delete()
                if (target.exists()) sys.deleteTree(target)
                if (!fresh.renameTo(target)) throw IOException("無法啟用還原的分區 $name")
                applied.add("$name.img")
                progress("$name.img")
            }
        } finally {
            tmpRaw.delete()
            val fresh = File(paths.tree, "system.restore-new")
            if (fresh.exists()) runCatching { sys.deleteTree(fresh) }
        }
        if (ownerEntries.isNotEmpty()) {
            FileOwners.append(paths.owners, sys, ownerEntries)
        }
        if (applied.isEmpty()) throw IOException("所選資料夾裡沒有可還原的分區映像")
    }

    private fun collectRamdisk(tree: File, sys: Sys, owners: Map<String, IntArray>): List<Cpio.Entry> {
        val out = ArrayList<Cpio.Entry>()
        fun walk(dir: File, prefix: String) {
            val kids = dir.listFiles()?.sortedBy { it.name } ?: return
            for (k in kids) {
                val name = if (prefix.isEmpty()) k.name else "$prefix/${k.name}"
                val st = sys.stat(k) ?: continue
                val (uid, gid) = FileOwners.resolve(owners, st)
                val type = st.mode and 0xF000
                out.add(
                    Cpio.Entry(
                        name, k, st, uid, gid,
                        if (type == 0xA000) sys.readlink(k.path) else null,
                    )
                )
                if (type == 0x4000) walk(k, name)
            }
        }
        val top = tree.listFiles()?.sortedBy { it.name } ?: return out
        for (k in top) {
            if (k.name in NOT_RAMDISK && !sys.isSymlink(k)) continue
            val st = sys.stat(k) ?: continue
            val (uid, gid) = FileOwners.resolve(owners, st)
            val type = st.mode and 0xF000
            out.add(
                Cpio.Entry(
                    k.name, k, st, uid, gid,
                    if (type == 0xA000) sys.readlink(k.path) else null,
                )
            )
            if (type == 0x4000) walk(k, k.name)
        }
        return out
    }

    private fun readBounded(file: File, limit: Int): ByteArray {
        val out = ByteArrayOutputStream()
        file.inputStream().use { input ->
            val buf = ByteArray(65536)
            while (true) {
                val n = input.read(buf)
                if (n < 0) break
                out.write(buf, 0, n)
                if (out.size() > limit) throw IOException("映像檔案過大")
            }
        }
        return out.toByteArray()
    }
}
