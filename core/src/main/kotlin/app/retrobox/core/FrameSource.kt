package app.retrobox.core

import java.io.Closeable
import java.io.File
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.MappedByteBuffer
import java.nio.channels.FileChannel

/**
 * 讀客體的虛擬 framebuffer（RGB565，兩頁）。引擎每次換頁會在 flip 檔寫
 * u32[4] { 'FLIP', 目前頁, 序號, 頁數 }。
 */
class FrameSource(framebuffer: File, flip: File, val width: Int, val height: Int, bytesPerPixel: Int = 2) : Closeable {
    private val fbFile = RandomAccessFile(framebuffer, "r")
    private val flipFile = RandomAccessFile(flip, "r")
    private val fb: MappedByteBuffer = fbFile.channel.map(FileChannel.MapMode.READ_ONLY, 0, fbFile.length())
    private val ctl: ByteBuffer =
        flipFile.channel.map(FileChannel.MapMode.READ_ONLY, 0, 16).order(ByteOrder.LITTLE_ENDIAN)
    private var lastSeq = -1
    private val pageBytes = width * height * bytesPerPixel

    /** 有新畫面（或 [force]）時把目前頁複製到 [dst] 並回傳 true。 */
    fun poll(dst: ByteBuffer, force: Boolean = false): Boolean {
        if (ctl.getInt(0) != FLIP_MAGIC) return false
        val seq = ctl.getInt(8)
        if (seq == lastSeq && !force) return false
        lastSeq = seq
        val page = ctl.getInt(4).coerceIn(0, maxOf(0, fb.capacity() / pageBytes - 1))
        val src = fb.duplicate()
        src.limit(page * pageBytes + pageBytes)
        src.position(page * pageBytes)
        dst.clear()
        dst.put(src)
        dst.flip()
        return true
    }

    override fun close() {
        fbFile.close()
        flipFile.close()
    }

    private companion object {
        const val FLIP_MAGIC = 0x50494c46
    }
}
