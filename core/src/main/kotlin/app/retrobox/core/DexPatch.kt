package app.retrobox.core

import java.io.File
import java.util.zip.Adler32
import java.util.zip.ZipEntry
import java.util.zip.ZipFile
import java.util.zip.ZipOutputStream

/**
 * 引擎以模擬器模式（ro.kernel.qemu=1）開機，而 SystemServer 在模擬器上不啟動
 * 藍牙服務；2.x 的 WiFi 程式卻假設它一定存在，一開 WiFi 整個系統就因為
 * NullPointerException 重啟。這裡把 services.jar 裡那一個判斷改成「不是模擬器」，
 * 其他依賴 ro.kernel.qemu 的行為（音效、圖形）不受影響。
 */
object DexPatch {
    /** 判斷成立時印的訊息，用來確認改對地方。 */
    private val MESSAGES = setOf(
        "Registering null Bluetooth Service (emulator)", // 2.x
        "No Bluetooh Service (emulator)", // 4.x（原始碼就是這樣拼）
    )

    private const val CONST_STRING = 0x1a
    private const val GOTO_16 = 0x29
    private const val IF_EQZ = 0x38

    /** 改寫過回傳 true；已經改過或這版韌體沒有這個判斷時回傳 false。 */
    fun enableBluetoothService(framework: File): Boolean {
        val odex = File(framework, "services.odex")
        if (odex.isFile) {
            val b = odex.readBytes()
            if (b.size < 40 || String(b, 0, 3, Charsets.US_ASCII) != "dey") return false
            val base = b.u32(8).toInt()
            val length = b.u32(12).toInt()
            if (base <= 0 || length < 0x70 || base + length > b.size) return false
            if (!patch(b, base, length)) return false
            replace(odex) { it.writeBytes(b) }
            return true
        }
        val jar = File(framework, "services.jar")
        if (!jar.isFile) return false
        ZipFile(jar).use { zip ->
            val entry = zip.getEntry("classes.dex") ?: return false
            val dex = zip.getInputStream(entry).use { it.readBytes() }
            if (dex.size < 0x70 || !patch(dex, 0, dex.size)) return false
            replace(jar) { tmp ->
                ZipOutputStream(tmp.outputStream()).use { out ->
                    for (e in zip.entries()) {
                        val data = if (e.name == entry.name) dex else zip.getInputStream(e).use { it.readBytes() }
                        out.putNextEntry(ZipEntry(e.name).apply { time = e.time })
                        out.write(data)
                        out.closeEntry()
                    }
                }
            }
        }
        return true
    }

    private fun replace(file: File, write: (File) -> Unit) {
        val tmp = File(file.path + ".tmp")
        write(tmp)
        if (!tmp.renameTo(file)) throw java.io.IOException("無法改寫 ${file.name}")
    }

    /** [b] 的 [base, base + length) 是一個 dex；找到判斷就改掉。 */
    private fun patch(b: ByteArray, base: Int, length: Int): Boolean {
        var qemu = -1
        var message = -1
        val count = b.u32(base + 0x38).toInt()
        val table = base + b.u32(base + 0x3c).toInt()
        for (i in 0 until count) {
            var p = base + b.u32(table + i * 4).toInt()
            while (b[p++].toInt() and 0x80 != 0) Unit // uleb128 長度
            var end = p
            while (b[end].toInt() != 0) end++
            if (end - p !in 14..45) continue
            val s = String(b, p, end - p, Charsets.UTF_8)
            if (s == "ro.kernel.qemu") qemu = i else if (s in MESSAGES) message = i
        }
        if (qemu !in 0..0xffff || message !in 0..0xffff) return false

        // const-string "ro.kernel.qemu" … if-eqz +X … const-string <訊息>
        // → 把 if-eqz 換成 goto/16 +X（長度相同、跳躍起點相同）。
        fun loads(at: Int, string: Int) = b[at].toInt() and 0xff == CONST_STRING && b.u16(at + 2) == string
        val last = base + length - 4
        var p = base + 0x70
        while (p <= last) {
            if (loads(p, qemu)) {
                for (q in p + 4..minOf(p + 40, last) step 2) {
                    if (b[q].toInt() and 0xff != IF_EQZ) continue
                    if ((q + 4..minOf(q + 24, last) step 2).none { loads(it, message) }) continue
                    b[q] = GOTO_16.toByte()
                    b[q + 1] = 0
                    updateChecksum(b, base, length)
                    return true
                }
            }
            p += 2
        }
        return false
    }

    /**
     * 只更新 adler32（dexopt 會驗）。SHA-1 欄位刻意保留原值：2.x 的 services.jar
     * 在 BOOTCLASSPATH 上，排在它後面的 odex 把這個值記成相依簽章，改了會全部失效。
     */
    private fun updateChecksum(b: ByteArray, base: Int, length: Int) {
        Adler32().run {
            update(b, base + 12, length - 12)
            b.putU32(base + 8, value)
        }
    }
}
