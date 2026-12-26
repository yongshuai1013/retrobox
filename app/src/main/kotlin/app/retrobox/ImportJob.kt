package app.retrobox

import android.content.Context
import android.net.Uri
import app.retrobox.core.Importer
import app.retrobox.core.deleteTree
import kotlin.concurrent.thread

/** 在背景匯入韌體；狀態放在這裡，畫面旋轉或離開再回來都看得到進度。一次一個。 */
object ImportJob {
    @Volatile
    var running = false
        private set

    /** 正在匯入的系統代號。 */
    @Volatile
    var target: String? = null
        private set

    @Volatile
    var message = ""
        private set

    @Volatile
    var result: String? = null

    /** [fresh] = 新增一套系統（失敗時整個資料夾刪掉）；否則是重新匯入（保留 SD 卡）。 */
    fun start(context: Context, uri: Uri, id: String, fresh: Boolean) {
        if (running) return
        running = true
        target = id
        result = null
        message = context.getString(R.string.stage_unpack)
        val app = context.applicationContext
        val guest = Guests.get(app, id)
        Guests.notifyListeners()
        thread(name = "import") {
            var ok = false
            result = try {
                guest.killProcesses()
                if (fresh && guest.paths.root.exists()) AndroidSys.deleteTree(guest.paths.root)
                val info = app.contentResolver.openInputStream(uri)!!.use { stream ->
                    var lastUpdate = 0L
                    Importer(AndroidSys, guest.paths).import(stream) { stage, n ->
                        val now = System.currentTimeMillis()
                        if (n == 0L || now - lastUpdate > 250) {
                            lastUpdate = now
                            message = describe(app, stage, n)
                            Guests.notifyListeners()
                        }
                    }
                }
                ok = true
                app.getString(R.string.import_done, info.model, info.release)
            } catch (e: OutOfMemoryError) {
                app.getString(R.string.import_failed, "OutOfMemoryError")
            } catch (e: Exception) {
                app.getString(R.string.import_failed, e.message ?: e.javaClass.simpleName)
            }
            if (!ok && fresh) runCatching { AndroidSys.deleteTree(guest.paths.root) }
            running = false
            target = null
            Guests.notifyListeners()
        }
    }

    private fun describe(context: Context, stage: Importer.Stage, n: Long): String = when (stage) {
        Importer.Stage.UNPACK -> context.getString(R.string.stage_unpack) +
            if (n > 0) "（${n shr 20} MB）" else ""
        Importer.Stage.SYSTEM -> context.getString(R.string.stage_system) + if (n > 0) "（$n）" else ""
        Importer.Stage.BOOT -> context.getString(R.string.stage_boot)
        Importer.Stage.CONFIGURE -> context.getString(R.string.stage_configure)
    }
}
