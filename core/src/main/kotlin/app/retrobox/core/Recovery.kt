package app.retrobox.core

import java.io.File
import java.io.IOException

/**
 * 恢復模式（段 0）：recovery ramdisk 解到獨立的 recovery 樹，開機時換樹拉它的
 * /init（QEMU 路）。來源優先序：匯入韌體時保留的 recovery.img；沒有時，
 * arm64 客體用 App 內建的 TWRP 映像（angler，對 Nexus 6P 8.0 客體）。
 * 掛載映射（/system、/data 落回客體樹）是段 1，這裡只保證畫面與觸控通道。
 */
object Recovery {
    /** recovery 樹是否已備妥（有 /init）。 */
    fun present(paths: GuestPaths): Boolean = File(paths.recovery, "init").isFile

    /** 把 recovery.img 的 ramdisk 解到 recovery 樹（先建 recovery.new 再取代）。 */
    fun install(paths: GuestPaths, sys: Sys, image: ByteArray) {
        val ramdisk = Ramdisk.fromBootImage(image)
        val tmp = File(paths.root, "recovery.new")
        if (tmp.exists()) sys.deleteTree(tmp)
        tmp.mkdirs()
        try {
            Ramdisk.extract(ramdisk, tmp, sys)
            if (!File(tmp, "init").isFile) throw IOException("recovery ramdisk 裡沒有 init")
            if (paths.recovery.exists()) sys.deleteTree(paths.recovery)
            if (!tmp.renameTo(paths.recovery)) throw IOException("無法啟用 recovery 樹")
        } finally {
            if (tmp.exists()) sys.deleteTree(tmp)
        }
    }

    /**
     * 確保 recovery 樹存在。[bundled] 是 App 內建 TWRP 映像的位元組（arm64 客體
     * 才傳，arm32 傳 null）；兩者都沒有就報錯，不假裝進得去。
     */
    fun ensure(paths: GuestPaths, sys: Sys, bundled: ByteArray?) {
        if (present(paths)) return
        val image = bundled ?: throw IOException(
            "這套客體沒有 recovery：匯入的韌體裡沒有 recovery.img，" +
                "內建 TWRP 只支援 arm64 客體。重新匯入含 recovery.img 的韌體後再試。")
        install(paths, sys, image)
    }
}
