package app.retrobox.core.boot

import app.retrobox.core.u16
import app.retrobox.core.u32
import java.io.IOException
import java.io.OutputStream
import java.security.MessageDigest

/**
 * Android boot image（ANDROID!）的解析與組裝。
 * 讀取：header v0–v4（欄位佈局依 AOSP mkbootimg；與 amg 的解析一致）。
 * 寫入：一律 header v1（kernel/ramdisk/second/recovery_dtbo 四段，dtbo 為空），
 * id 為 mkbootimg 的 SHA-1（各段「資料＋小端長度」依序雜湊，不含填充）。
 * 供分區備份把客體 ramdisk 包成真正的 boot.img，以及還原時解回。
 */
object BootImage {
    private val MAGIC = "ANDROID!".toByteArray(Charsets.US_ASCII)
    private const val V0_HEADER_SIZE = 1632
    private const val V1_HEADER_SIZE = 1648
    private const val V2_HEADER_SIZE = 1660
    private const val V3_PAGE_SIZE = 4096

    class Info(
        val headerVersion: Int,
        val pageSize: Int,
        val osVersionRaw: Int,
        val name: String,
        val cmdline: String,
        val kernelOffset: Long,
        val kernelSize: Long,
        val ramdiskOffset: Long,
        val ramdiskSize: Long,
        val secondOffset: Long,
        val secondSize: Long,
        val recoveryDtboOffset: Long,
        val recoveryDtboSize: Long,
        val dtbOffset: Long,
        val dtbSize: Long,
    ) {
        fun kernel(data: ByteArray): ByteArray = slice(data, kernelOffset, kernelSize)
        fun ramdisk(data: ByteArray): ByteArray = slice(data, ramdiskOffset, ramdiskSize)
        fun recoveryDtbo(data: ByteArray): ByteArray = slice(data, recoveryDtboOffset, recoveryDtboSize)
        fun dtb(data: ByteArray): ByteArray = slice(data, dtbOffset, dtbSize)
    }

    private fun slice(data: ByteArray, offset: Long, size: Long): ByteArray {
        if (size == 0L) return ByteArray(0)
        if (offset < 0 || offset + size > data.size) throw IOException("boot.img 區段超出範圍")
        return data.copyOfRange(offset.toInt(), (offset + size).toInt())
    }

    private fun alignUp(value: Long, page: Int): Long =
        (value + page - 1) / page * page

    private fun cstr(data: ByteArray, offset: Int, max: Int): String {
        var end = offset
        val limit = minOf(offset + max, data.size)
        while (end < limit && data[end] != 0.toByte()) end++
        return String(data, offset, end - offset, Charsets.UTF_8)
    }

    fun parse(data: ByteArray): Info {
        if (data.size < 48 || !MAGIC.contentEquals(data.copyOfRange(0, 8))) {
            throw IOException("不是 boot.img（缺少 ANDROID! 魔術碼）")
        }
        val version = data.u32(40)
        return when (version) {
            3L, 4L -> parseV3(data, version.toInt())
            else -> {
                if (version > 2) throw IOException("不支援的 boot image header v$version")
                parseV0ToV2(data, version.toInt())
            }
        }
    }

    private fun parseV0ToV2(data: ByteArray, version: Int): Info {
        val minHeader = when (version) {
            0 -> V0_HEADER_SIZE
            1 -> V1_HEADER_SIZE
            else -> V2_HEADER_SIZE
        }
        if (data.size < minHeader) throw IOException("boot.img 表頭截短")
        val pageSize = data.u32(36)
        if (pageSize < minHeader || pageSize > 65536 || (pageSize and (pageSize - 1)) != 0L) {
            throw IOException("boot.img 分頁大小異常：$pageSize")
        }
        if (data.size < pageSize) throw IOException("boot.img 不完整")
        val kernelSize = data.u32(8)
        val ramdiskSize = data.u32(16)
        val secondSize = data.u32(24)
        val dtboSize = if (version >= 1) data.u32(1632) else 0L
        val dtbSize = if (version >= 2) data.u32(1648) else 0L

        var offset = pageSize
        val kernelOffset = offset; offset += alignUp(kernelSize, pageSize.toInt())
        val ramdiskOffset = offset; offset += alignUp(ramdiskSize, pageSize.toInt())
        val secondOffset = offset; offset += alignUp(secondSize, pageSize.toInt())
        val dtboOffset = offset; offset += alignUp(dtboSize, pageSize.toInt())
        val dtbOffset = offset

        val cmdline = cstr(data, 64, 512) + cstr(data, 608, 1024)
        return Info(
            version, pageSize.toInt(), data.u32(44).toInt(),
            cstr(data, 48, 16), cmdline,
            kernelOffset, kernelSize,
            ramdiskOffset, ramdiskSize,
            secondOffset, secondSize,
            dtboOffset, dtboSize,
            dtbOffset, dtbSize,
        )
    }

    private fun parseV3(data: ByteArray, version: Int): Info {
        if (data.size < V3_PAGE_SIZE) throw IOException("boot.img v$version 不完整")
        val kernelSize = data.u32(8)
        val ramdiskSize = data.u32(12)
        var offset = V3_PAGE_SIZE.toLong()
        val kernelOffset = offset; offset += alignUp(kernelSize, V3_PAGE_SIZE)
        val ramdiskOffset = offset
        return Info(
            version, V3_PAGE_SIZE, data.u32(16).toInt(),
            "", cstr(data, 44, 1536),
            kernelOffset, kernelSize,
            ramdiskOffset, ramdiskSize,
            0, 0, 0, 0, 0, 0,
        )
    }

    /** 從完整映像位元組取 kernel 段（匯入時保留原廠 kernel 供備份使用）。 */
    fun kernelOf(data: ByteArray): ByteArray = parse(data).kernel(data)

    private fun putU32(b: ByteArray, offset: Int, v: Long) {
        b[offset] = v.toByte()
        b[offset + 1] = (v shr 8).toByte()
        b[offset + 2] = (v shr 16).toByte()
        b[offset + 3] = (v shr 24).toByte()
    }

    private fun putU64(b: ByteArray, offset: Int, v: Long) {
        putU32(b, offset, v)
        putU32(b, offset + 4, v shr 32)
    }

    private fun le32(v: Int): ByteArray = byteArrayOf(
        v.toByte(), (v shr 8).toByte(), (v shr 16).toByte(), (v shr 24).toByte()
    )

    /**
     * 組一顆 header v1 boot.img 寫到 [out]。[second]、[dtbo]、[dtb] 目前備份流程不帶
     * （dtb 需 v2 表頭），保留參數並支援 dtb 時自動升 v2。
     */
    fun build(
        out: OutputStream,
        kernel: ByteArray,
        ramdisk: ByteArray,
        second: ByteArray = ByteArray(0),
        dtbo: ByteArray = ByteArray(0),
        dtb: ByteArray = ByteArray(0),
        cmdline: String = "",
        name: String = "",
        osVersionRaw: Int = 0,
        pageSize: Int = 2048,
    ) {
        val version = if (dtb.isNotEmpty()) 2 else 1
        val headerSize = if (version == 2) V2_HEADER_SIZE else V1_HEADER_SIZE
        require(pageSize >= headerSize && pageSize and (pageSize - 1) == 0) { "page size 過小" }

        val sha1 = MessageDigest.getInstance("SHA-1")
        fun hashSection(section: ByteArray) {
            sha1.update(section)
            sha1.update(le32(section.size))
        }
        hashSection(kernel)
        hashSection(ramdisk)
        hashSection(second)
        hashSection(dtbo)
        if (version == 2) hashSection(dtb)
        val id = sha1.digest()

        val hdr = ByteArray(pageSize)
        System.arraycopy(MAGIC, 0, hdr, 0, 8)
        putU32(hdr, 8, kernel.size.toLong())
        putU32(hdr, 12, 0x10008000) // kernel_addr（base 0x10000000 + 0x8000）
        putU32(hdr, 16, ramdisk.size.toLong())
        putU32(hdr, 20, 0x11000000) // ramdisk_addr
        putU32(hdr, 24, second.size.toLong())
        putU32(hdr, 28, 0x10f00000) // second_addr
        putU32(hdr, 32, 0x10000100) // tags_addr
        putU32(hdr, 36, pageSize.toLong())
        putU32(hdr, 40, version.toLong())
        putU32(hdr, 44, osVersionRaw.toLong())
        val nameBytes = name.toByteArray(Charsets.UTF_8).copyOf(minOf(name.length, 15))
        System.arraycopy(nameBytes, 0, hdr, 48, nameBytes.size)
        val cmdBytes = cmdline.toByteArray(Charsets.UTF_8)
        val first = minOf(cmdBytes.size, 511)
        System.arraycopy(cmdBytes, 0, hdr, 64, first)
        System.arraycopy(id, 0, hdr, 576, id.size)
        if (cmdBytes.size > first) {
            val extra = minOf(cmdBytes.size - first, 1023)
            System.arraycopy(cmdBytes, first, hdr, 608, extra)
        }
        val dtboOffset = if (dtbo.isNotEmpty()) {
            pageSize + alignUp(kernel.size.toLong(), pageSize) +
                alignUp(ramdisk.size.toLong(), pageSize) +
                alignUp(second.size.toLong(), pageSize)
        } else {
            0L
        }
        putU32(hdr, 1632, dtbo.size.toLong())
        putU64(hdr, 1636, dtboOffset)
        putU32(hdr, 1644, headerSize.toLong())
        if (version == 2) {
            putU32(hdr, 1648, dtb.size.toLong())
            putU64(hdr, 1652, 0x11f00000)
        }

        fun writeSection(section: ByteArray) {
            out.write(section)
            val pad = alignUp(section.size.toLong(), pageSize) - section.size
            if (pad > 0) out.write(ByteArray(pad.toInt()))
        }
        out.write(hdr)
        writeSection(kernel)
        writeSection(ramdisk)
        writeSection(second)
        writeSection(dtbo)
        if (version == 2) writeSection(dtb)
    }

    /** "2.3.6" → os_version 欄位值；無法解析時回 0。 */
    fun encodeOsVersion(release: String?): Int {
        if (release == null) return 0
        val parts = release.trim().split('.').map { it.toIntOrNull() ?: return 0 }
        if (parts.isEmpty() || parts.size > 3 || parts.any { it !in 0..127 }) return 0
        val a = parts.getOrElse(0) { 0 }
        val b = parts.getOrElse(1) { 0 }
        val c = parts.getOrElse(2) { 0 }
        return ((a shl 14) or (b shl 7) or c) shl 11
    }

    fun decodeOsVersion(raw: Int): String {
        val ver = raw ushr 11
        if (ver == 0) return ""
        return "${(ver shr 14) and 0x7f}.${(ver shr 7) and 0x7f}.${ver and 0x7f}"
    }
}
