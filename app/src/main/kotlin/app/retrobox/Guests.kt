package app.retrobox

import android.content.Context
import android.os.Handler
import android.os.Looper
import android.widget.Toast
import app.retrobox.core.FirmwareInfo
import app.retrobox.core.deleteTree
import java.io.File
import java.util.concurrent.CopyOnWriteArrayList
import kotlin.concurrent.thread

/**
 * 已匯入的客體系統與全域設定。每套系統是 filesDir 下的一個資料夾：第一套是 g（沿用舊版本），
 * 之後是 g2、g3…。名字要短，客體的 Unix socket 路徑上限只有 108 位元組。
 */
object Guests {
    private val ID = Regex("g([1-9][0-9]*)?")
    private val guests = HashMap<String, Guest>()
    private val deleting = HashSet<String>()
    private val listeners = CopyOnWriteArrayList<() -> Unit>()
    private val main = Handler(Looper.getMainLooper())

    fun get(context: Context, id: String): Guest = synchronized(guests) {
        guests.getOrPut(id) { Guest(context.applicationContext, id) }
    }

    /** 已匯入的系統，依代號排序。 */
    fun installed(context: Context): List<Guest> = (context.filesDir.list() ?: emptyArray())
        .filter { ID.matches(it) && !isDeleting(it) && hasFirmware(context, it) }
        .sortedBy { number(it) }
        .map { get(context, it) }

    /** 開機中或執行中的系統。 */
    fun active(): List<Guest> = synchronized(guests) {
        guests.values.filter { it.state != Guest.State.STOPPED }.sortedBy { number(it.id) }
    }

    /** 新系統用的代號：第一個沒有韌體的。 */
    fun newId(context: Context): String = generateSequence(1) { it + 1 }
        .map { if (it == 1) "g" else "g$it" }
        .first { !isDeleting(it) && !hasFirmware(context, it) }

    fun displayName(context: Context, guest: Guest): String {
        guest.customName?.let { return it }
        val release = guest.info?.release ?: return context.getString(R.string.new_system)
        val same = installed(context).filter { it.customName == null && it.info?.release == release }
        val index = same.indexOfFirst { it.id == guest.id }
        return if (same.size < 2 || index < 0) "Android $release" else "Android $release (${index + 1})"
    }

    /** 刪除一套關機中的系統（包含它的 App、資料與 SD 卡）。 */
    fun delete(context: Context, guest: Guest) {
        if (guest.state != Guest.State.STOPPED) return
        val app = context.applicationContext
        synchronized(deleting) { deleting.add(guest.id) }
        synchronized(guests) { guests.remove(guest.id) }
        notifyListeners()
        thread(name = "delete-guest") {
            try {
                guest.killProcesses()
                // 客體樹裡有指向主機 /system 的絕對連結：deleteTree 不跟隨連結。
                AndroidSys.deleteTree(guest.paths.root)
            } catch (e: Exception) {
                val message = app.getString(R.string.delete_failed, e.message ?: e.javaClass.simpleName)
                main.post { Toast.makeText(app, message, Toast.LENGTH_LONG).show() }
            }
            synchronized(deleting) { deleting.remove(guest.id) }
            notifyListeners()
        }
    }

    private fun hasFirmware(context: Context, id: String) =
        File(File(context.filesDir, id), "firmware.properties").isFile

    private fun number(id: String) = id.drop(1).toIntOrNull() ?: 1

    private fun isDeleting(id: String) = synchronized(deleting) { id in deleting }

    // ------------------------------------------------------------ 設定

    private fun prefs(context: Context) = context.getSharedPreferences("settings", Context.MODE_PRIVATE)

    /** 這套客體的原生模式開關（存在該客體 firmware.properties 的 native 鍵）。 */
    fun nativeMode(guest: Guest): Boolean =
        FirmwareInfo.load(guest.paths.info)?.nativeMode == true

    fun setNativeMode(guest: Guest, on: Boolean) {
        val info = FirmwareInfo.load(guest.paths.info) ?: return
        info.copy(nativeMode = on).save(guest.paths.info)
    }

    fun verboseLogging(context: Context) = prefs(context).getBoolean("verbose", false)

    fun setVerboseLogging(context: Context, on: Boolean) = prefs(context).edit().putBoolean("verbose", on).apply()

    fun gpuEnabled(context: Context) = prefs(context).getBoolean("gpu", true)

    /** GPU 直接呈現（每客體開關，預設開；關閉走舊 readback 路）。 */
    fun gpuPresent(context: Context, guest: Guest) =
        prefs(context).getBoolean("gpu_present_" + guest.id, true)

    fun setGpuPresent(context: Context, guest: Guest, on: Boolean) =
        prefs(context).edit().putBoolean("gpu_present_" + guest.id, on).apply()

    fun setGpuEnabled(context: Context, on: Boolean) = prefs(context).edit().putBoolean("gpu", on).apply()

    fun networkAllowed(context: Context) = prefs(context).getBoolean("network", true)

    fun setNetworkAllowed(context: Context, on: Boolean) {
        prefs(context).edit().putBoolean("network", on).apply()
        active().forEach { it.refreshNetwork() }
    }

    // ------------------------------------------------------------ 通知

    /** 任何一套系統或匯入的狀態改變時，在主執行緒上呼叫。 */
    fun addListener(l: () -> Unit) = listeners.add(l)

    fun removeListener(l: () -> Unit) = listeners.remove(l)

    fun notifyListeners() {
        main.post { listeners.forEach { it() } }
    }
}
