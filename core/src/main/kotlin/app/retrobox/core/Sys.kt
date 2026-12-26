package app.retrobox.core

import java.io.Closeable
import java.io.File
import java.io.IOException

/** 平台相依的操作。Android 用 android.system.Os 實作，桌面測試用 java.nio.file。 */
interface Sys {
    fun symlink(target: String, link: File)

    /** 符號連結的目標；不是連結或讀不到時回傳 null。 */
    fun readlink(path: String): String?

    fun chmod(file: File, mode: Int)

    /** lstat（不跟隨連結）；檔案不存在時回傳 null。注意 uid/gid 是主機的值。 */
    fun stat(file: File): Stat?

    /** 送 SIGKILL。 */
    fun kill(pid: Int)

    /** 在 [socket] 路徑上監聽引擎的輸入連線。 */
    fun inputServer(socket: File): InputServer
}

/**
 * lstat 的結果。[mode] 含檔案型別位元（S_IFMT）；[dev]/[ino]/[rdev] 是主機的
 * 原始值（cpio/ext4 打包裝置節點與對照 owners 表時用）。uid/gid 是主機檔案的
 * 擁有者，在客體樹裡必須改用 [FileOwners] 對照後的客體值。
 */
data class Stat(
    val mode: Int,
    val size: Long,
    val uid: Int,
    val gid: Int,
    val mtime: Long,
    val dev: Long,
    val ino: Long,
    val nlink: Int,
    val rdev: Long,
)

interface InputServer : Closeable {
    /** 把 input_event 位元組送給所有已連線的客體行程。 */
    fun send(data: ByteArray)
}

fun Sys.isSymlink(f: File): Boolean = readlink(f.path) != null

/**
 * 遞迴刪除，但絕不跟隨符號連結。客體樹裡有指向 /system、/sys 的絕對連結，
 * 跟著走會刪到主機的檔案（Kotlin 的 deleteRecursively 會跟隨連結，所以不能用）。
 */
fun Sys.deleteTree(f: File) {
    if (!isSymlink(f) && f.isDirectory) {
        var children = f.listFiles()
        if (children == null) {
            chmod(f, 448 /* 0700 */)
            children = f.listFiles()
        }
        children?.forEach { deleteTree(it) }
    }
    if (!f.delete() && (f.exists() || isSymlink(f))) throw IOException("無法刪除 $f")
}

/**
 * 客體檔案擁有者對照表（GuestPaths.owners，引擎 syscall.c 寫入的格式）：
 * 每行 52 位元組 "%016llx %016llx %08x %08x\n" = (dev, ino, uid, gid)，
 * 後寫者勝。沒登錄的檔案在客體眼裡是 root（0:0），備份分區時比照辦理。
 */
object FileOwners {
    fun load(file: File): Map<String, IntArray> {
        val map = HashMap<String, IntArray>()
        if (!file.isFile) return map
        file.bufferedReader().useLines { lines ->
            for (line in lines) {
                val p = line.trim().split(Regex("\\s+"))
                if (p.size != 4) continue
                try {
                    val dev = p[0].toLong(16)
                    val ino = p[1].toLong(16)
                    map[key(dev, ino)] = intArrayOf(p[2].toInt(16), p[3].toInt(16))
                } catch (e: NumberFormatException) {
                    // 半行廢資料略過（寫入中途被讀到時可能出現）
                }
            }
        }
        return map
    }

    fun key(dev: Long, ino: Long): String = "$dev:$ino"

    /** [stat] 在客體眼裡的 (uid, gid)。 */
    fun resolve(map: Map<String, IntArray>, stat: Stat): IntArray =
        map[key(stat.dev, stat.ino)] ?: intArrayOf(0, 0)

    /** 把還原時新檔案的 (dev,ino) 與客體 uid/gid 追記進表裡。 */
    fun append(file: File, sys: Sys, entries: List<Triple<File, Int, Int>>) {
        if (entries.isEmpty()) return
        file.appendText(buildString {
            for ((f, uid, gid) in entries) {
                val s = sys.stat(f) ?: continue
                append(String.format("%016x %016x %08x %08x\n", s.dev, s.ino, uid, gid))
            }
        })
    }
}
