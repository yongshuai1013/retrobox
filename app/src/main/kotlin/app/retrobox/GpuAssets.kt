package app.retrobox

import android.content.Context
import java.io.File

/** 放進客體的 GPU 函式庫（assets/rbgl）解到 app 資料夾；app 更新後重新解。 */
object GpuAssets {
    @Synchronized
    fun directory(context: Context): File {
        val dir = File(context.filesDir, "rbgl")
        val stamp = File(dir, ".stamp")
        val version = context.packageManager.getPackageInfo(context.packageName, 0).lastUpdateTime.toString()
        if (stamp.isFile && stamp.readText() == version) return dir
        dir.mkdirs()
        for (name in context.assets.list("rbgl").orEmpty()) {
            context.assets.open("rbgl/$name").use { input -> File(dir, name).outputStream().use { input.copyTo(it) } }
        }
        stamp.writeText(version)
        return dir
    }
}
