package app.retrobox.core

import java.io.File
import java.io.IOException

/**
 * 恢復模式（段 0）：recovery ramdisk 解到獨立的 recovery 樹，開機時換樹拉它的
 * /init（QEMU 路）。App 不內建 recovery／TWRP 映像（省體積）：來源是匯入韌體時
 * 保留的 recovery.img，或用戶在客體設定頁自己上載的 recovery.img（存客體目錄）。
 * 掛載映射（/system、/data 落回客體樹）是段 1，這裡只保證畫面與觸控通道。
 */
object Recovery {
    /** recovery 樹是否已備妥（有 /init）。 */
    fun present(paths: GuestPaths): Boolean = File(paths.recovery, "init").isFile

    /**
     * 把 recovery.img 的 ramdisk 解到 recovery 樹（先建 recovery.new 再取代）。
     * [guest64Bit] 非 null 時驗證 ramdisk /init 的 ELF 位元數與客體一致
     * （32 位元 ARM／64 位元 AArch64），不一致誠實報錯、不動舊樹。
     * 成功後映像本體存到客體目錄 recovery.img，供日後重建與辨識來源。
     */
    fun install(paths: GuestPaths, sys: Sys, image: ByteArray, guest64Bit: Boolean? = null) {
        val ramdisk = Ramdisk.fromBootImage(image)
        val tmp = File(paths.root, "recovery.new")
        if (tmp.exists()) sys.deleteTree(tmp)
        tmp.mkdirs()
        try {
            Ramdisk.extract(ramdisk, tmp, sys)
            val init = File(tmp, "init")
            if (!init.isFile) throw IOException("recovery ramdisk 裡沒有 init")
            if (guest64Bit != null) checkInitAbi(init, guest64Bit)
            if (paths.recovery.exists()) sys.deleteTree(paths.recovery)
            if (!tmp.renameTo(paths.recovery)) throw IOException("無法啟用 recovery 樹")
            paths.recoveryImage.writeBytes(image)
        } finally {
            if (tmp.exists()) sys.deleteTree(tmp)
        }
    }

    /** 確保 recovery 樹存在；沒有就報錯指路上載入口，不假裝進得去。 */
    fun ensure(paths: GuestPaths) {
        if (present(paths)) return
        throw IOException(
            "這套客體沒有 recovery 映像：到客體設定頁「上載 recovery.img」" +
                "選一份與客體位元數一致的 recovery／TWRP 映像，或重新匯入含 recovery.img 的韌體。")
    }

    private fun checkInitAbi(init: File, guest64Bit: Boolean) {
        val head = ByteArray(20)
        val n = init.inputStream().use { it.read(head) }
        val elf = n >= 20 && head[0] == 0x7f.toByte() &&
            String(head, 1, 3, Charsets.US_ASCII) == "ELF"
        if (!elf) throw IOException("recovery ramdisk 的 init 不是 ELF 執行檔")
        val machine = (head[18].toInt() and 0xff) or ((head[19].toInt() and 0xff) shl 8)
        val image64Bit = when {
            machine == 183 && head[4] == 2.toByte() -> true
            machine == 40 && head[4] == 1.toByte() -> false
            else -> throw IOException("recovery init 不是 ARM／AArch64（e_machine=$machine）")
        }
        if (image64Bit != guest64Bit) throw IOException(
            "recovery 映像位元數不符：客體是 ${if (guest64Bit) "64" else "32"} 位元，" +
                "這份映像是 ${if (image64Bit) "64" else "32"} 位元。請選對應位元數的 recovery.img。")
    }
}
