package app.retrobox.core

import java.io.EOFException
import java.io.InputStream

internal fun ByteArray.u16(o: Int): Int =
    (this[o].toInt() and 0xff) or ((this[o + 1].toInt() and 0xff) shl 8)

internal fun ByteArray.i32(o: Int): Int = u16(o) or (u16(o + 2) shl 16)

internal fun ByteArray.u32(o: Int): Long = i32(o).toLong() and 0xffffffffL

internal fun ByteArray.putU16(o: Int, v: Int) {
    this[o] = v.toByte()
    this[o + 1] = (v ushr 8).toByte()
}

internal fun ByteArray.putU32(o: Int, v: Long) {
    putU16(o, v.toInt() and 0xffff)
    putU16(o + 2, (v ushr 16).toInt() and 0xffff)
}

internal fun ByteArray.putU64(o: Int, v: Long) {
    putU32(o, v)
    putU32(o + 4, v ushr 32)
}

internal fun InputStream.readFully(b: ByteArray, off: Int = 0, len: Int = b.size - off) {
    var done = 0
    while (done < len) {
        val n = read(b, off + done, len - done)
        if (n < 0) throw EOFException("資料提早結束（少 ${len - done} 位元組）")
        done += n
    }
}

internal fun InputStream.skipFully(n: Long) {
    var left = n
    val buf = ByteArray(65536)
    while (left > 0) {
        val r = read(buf, 0, minOf(left, buf.size.toLong()).toInt())
        if (r < 0) throw EOFException("資料提早結束")
        left -= r
    }
}

/** 盡量讀滿緩衝區，回傳實際讀到的長度（0 代表已到結尾）。 */
internal fun InputStream.readUpTo(b: ByteArray): Int {
    var done = 0
    while (done < b.size) {
        val n = read(b, done, b.size - done)
        if (n < 0) break
        done += n
    }
    return done
}

internal fun ByteArray.isZero(len: Int): Boolean {
    for (i in 0 until len) if (this[i] != 0.toByte()) return false
    return true
}
