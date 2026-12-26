package app.retrobox.core

import java.io.File

/**
 * 客體的行程都是我們自己的幾個執行檔，命令列帶著那套客體的 tree 路徑
 * （qemu -L、binderd --fifo、radiod --tree、渲染器 --socket）。
 */
object GuestProcesses {
    /** 結束 [guests] 的行程；[names] 是執行檔檔名。 */
    fun kill(sys: Sys, names: Set<String>, guests: List<GuestPaths>) {
        // 只比對最後兩層目錄：Android 的 /data/user/0 和 /data/data 是同一個地方。
        // recovery 的 cmdline 是 -L .../recovery，不加這條停機時
        // recovery 子行程成孤兒。
        val markers = guests.flatMap {
            listOf("/${it.root.parentFile?.name}/${it.root.name}/tree",
                   "/${it.root.parentFile?.name}/${it.root.name}/recovery")
        }.map { it.toByteArray() }
        repeat(30) {
            val pids = (File("/proc").list() ?: emptyArray())
                .mapNotNull { it.toIntOrNull() }
                .filter { pid ->
                    val exe = sys.readlink("/proc/$pid/exe") ?: return@filter false
                    if (exe.removeSuffix(" (deleted)").substringAfterLast('/') !in names) return@filter false
                    val cmdline = runCatching { File("/proc/$pid/cmdline").readBytes() }.getOrNull()
                        ?: return@filter false
                    markers.any { contains(cmdline, it) }
                }
            if (pids.isEmpty()) return
            pids.forEach { sys.kill(it) }
            Thread.sleep(100)
        }
    }

    private fun contains(data: ByteArray, part: ByteArray): Boolean =
        (0..data.size - part.size).any { i -> part.indices.all { data[i + it] == part[it] } }
}
