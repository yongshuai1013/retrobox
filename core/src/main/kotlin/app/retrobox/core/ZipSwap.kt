package app.retrobox.core

import java.io.File

/**
 * 把 ZIP（APK）裡 [target] 項目換成同一個 ZIP 內 [source] 項目的資料，其他項目
 * 位元組不變。系統分割區的 APK 只驗 AndroidManifest.xml 的簽章，所以可以這樣改。
 */
object ZipSwap {
    private class Entry(val name: String, val pos: Int)

    fun swap(apk: File, target: String, source: String): Boolean {
        val b = apk.readBytes()
        var eocd = -1
        for (i in b.size - 22 downTo maxOf(0, b.size - 22 - 65535)) {
            if (b.u32(i) == 0x06054b50L) {
                eocd = i
                break
            }
        }
        if (eocd < 0) return false
        val count = b.u16(eocd + 10)
        val cdOff = b.u32(eocd + 16).toInt()
        val entries = ArrayList<Entry>()
        var p = cdOff
        repeat(count) {
            val n = b.u16(p + 28)
            entries.add(Entry(String(b, p + 46, n, Charsets.UTF_8), p))
            p += 46 + n + b.u16(p + 30) + b.u16(p + 32)
        }
        val t = entries.firstOrNull { it.name == target } ?: return false
        val s = entries.firstOrNull { it.name == source } ?: return false
        val crc = b.u32(s.pos + 16)
        if (b.u32(t.pos + 16) == crc) return false // 已經換過

        val method = b.u16(s.pos + 10)
        val csize = b.u32(s.pos + 20)
        val usize = b.u32(s.pos + 24)
        val loff = b.u32(s.pos + 42).toInt()
        val dataStart = loff + 30 + b.u16(loff + 26) + b.u16(loff + 28)
        val data = b.copyOfRange(dataStart, dataStart + csize.toInt())

        val name = target.toByteArray(Charsets.UTF_8)
        val local = ByteArray(30 + name.size + data.size)
        local.putU32(0, 0x04034b50L)
        local.putU16(4, 20)
        local.putU16(8, method)
        local.putU32(10, b.u32(s.pos + 12)) // 時間與日期
        local.putU32(14, crc)
        local.putU32(18, csize)
        local.putU32(22, usize)
        local.putU16(26, name.size)
        name.copyInto(local, 30)
        data.copyInto(local, 30 + name.size)

        val cd = b.copyOfRange(cdOff, eocd)
        val r = t.pos - cdOff
        cd.putU16(r + 8, 0)
        cd.putU16(r + 10, method)
        cd.putU32(r + 12, b.u32(s.pos + 12))
        cd.putU32(r + 16, crc)
        cd.putU32(r + 20, csize)
        cd.putU32(r + 24, usize)
        cd.putU32(r + 42, cdOff.toLong())
        val tail = b.copyOfRange(eocd, b.size)
        tail.putU32(16, (cdOff + local.size).toLong())

        val tmp = File(apk.path + ".tmp")
        tmp.outputStream().use {
            it.write(b, 0, cdOff)
            it.write(local)
            it.write(cd)
            it.write(tail)
        }
        if (!tmp.renameTo(apk)) {
            tmp.copyTo(apk, overwrite = true)
            tmp.delete()
        }
        return true
    }
}
