package app.retrobox

import android.app.AlertDialog
import android.content.Intent
import android.net.Uri
import android.provider.OpenableColumns
import android.graphics.Color
import android.os.Bundle
import android.view.Gravity
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.ViewGroup.LayoutParams.WRAP_CONTENT
import android.view.WindowManager
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.TextView
import android.widget.Toast
import app.retrobox.core.InputEvents
import dev.portquarry.android.IosGuestHost
import java.io.File
import java.util.zip.ZipFile
import kotlin.concurrent.thread

/** 一套系統的螢幕與實體按鍵列。離開這個畫面客體仍在背景執行。
 *  Android 客體與 iOS 6 客體共用這個窗口：iOS 引擎宿主是基類
 *  IosGuestHost，畫面與下巴列都是這裡的，沒有另一套 iOS 介面。 */
class ScreenActivity : IosGuestHost() {
    private var iosHomeKey: View? = null
    private var iosHostKey: View? = null
    private var asking: HostLink? = null
    private lateinit var guest: Guest
    private var switchKey: View? = null
    private var installBar: LinearLayout? = null
    private var installStatus: TextView? = null
    private var installProgress: ProgressBar? = null
    private var installCancel: TextView? = null
    @Volatile private var installCancelled = false
    @Volatile private var installing = false

    private val onGuestChange = {
        if (guest.state == Guest.State.STOPPED) {
            guest.lastMessage?.let { Toast.makeText(this, it, Toast.LENGTH_LONG).show() }
            finish()
        }
        switchKey?.visibility = if (Guests.active().size > 1) View.VISIBLE else View.GONE
        askPermissions()
    }

    /** 客體要用藍牙時向使用者要手機的權限。 */
    private fun askPermissions() {
        val link = HostLink.permissionWanted ?: return
        if (asking != null || isFinishing) return
        asking = link
        requestPermissions(HostLink.bluetoothPermissions(), REQUEST_BLUETOOTH)
    }

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<String>, grantResults: IntArray) {
        if (requestCode != REQUEST_BLUETOOTH) return
        asking?.onPermissionResult()
        asking = null
    }

    override fun onCreateAndroidGuest(savedInstanceState: Bundle?) {
        val id = intent.getStringExtra(EXTRA_ID) ?: Guests.active().firstOrNull()?.id
        guest = Guests.get(this, id ?: "g")
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(Color.BLACK)
        }
        root.addView(GuestView(this, guest), LinearLayout.LayoutParams(MATCH_PARENT, 0, 1f))
        root.addView(installBarView(), LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT))
        root.addView(keyBar(), LinearLayout.LayoutParams(MATCH_PARENT, dp(52)))
        setContentView(root)
    }

    /** singleTop：從通知或清單要看另一套系統時換過去（含 Android／iOS 互換，重建窗口）。 */
    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        val id = intent.getStringExtra(EXTRA_ID) ?: return
        val current = if (iosMode()) IOS_GUEST_ID else guest.id
        if (id != current) {
            setIntent(Intent(this, ScreenActivity::class.java).putExtra(EXTRA_ID, id)
                .setData(intent.data)
                .addFlags(intent.flags and Intent.FLAG_GRANT_READ_URI_PERMISSION))
            recreate()
        }
    }

    private fun show(id: String) {
        setIntent(Intent(this, ScreenActivity::class.java).putExtra(EXTRA_ID, id))
        recreate()
    }

    /** 換到下一套執行中的系統。 */
    private fun showNext() {
        val running = Guests.active()
        if (running.size < 2) return
        val next = running[(running.indexOfFirst { it.id == guest.id } + 1) % running.size]
        Toast.makeText(this, Guests.displayName(this, next), Toast.LENGTH_SHORT).show()
        show(next.id)
    }

    override fun onStart() {
        super.onStart()
        if (iosMode()) return
        Guests.addListener(onGuestChange)
        onGuestChange()
    }

    override fun onStop() {
        if (!iosMode()) Guests.removeListener(onGuestChange)
        super.onStop()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) {
            @Suppress("DEPRECATION")
            window.decorView.systemUiVisibility = View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or
                View.SYSTEM_UI_FLAG_FULLSCREEN or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
                View.SYSTEM_UI_FLAG_LAYOUT_STABLE
        }
    }

    /** 背景安裝進度條：貼在下巴列上方的小條，不擋客體畫面、
     *  客體可繼續操作（舊形狀是不可取消的 modal 對話框，還會
     *  擋住客體自己的驗證對話框）。複製階段顯示百分比＋可取消；
     *  pm 階段不定進度＋已等秒數；完成/失敗留在條上講清原因。 */
    private fun installBarView(): LinearLayout {
        val bar = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(Color.BLACK)
            visibility = View.GONE
        }
        val row = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(12), dp(2), dp(12), dp(2))
        }
        installStatus = TextView(this).apply {
            setTextColor(Color.LTGRAY)
            textSize = 12f
            maxLines = 1
        }
        installCancel = TextView(this).apply {
            text = "✕"
            textSize = 14f
            setTextColor(Color.LTGRAY)
            gravity = Gravity.CENTER
            contentDescription = getString(android.R.string.cancel)
            setPadding(dp(10), dp(2), dp(4), dp(2))
            setOnClickListener { installCancelled = true }
        }
        row.addView(installStatus, LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f))
        row.addView(installCancel, LinearLayout.LayoutParams(WRAP_CONTENT, WRAP_CONTENT))
        // 永帥定形狀：淺藍細線貼在最下面操作列上面，進度走線長。
        installProgress = ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal).apply {
            max = 100
            val lightBlue = android.content.res.ColorStateList.valueOf(Color.rgb(100, 181, 246))
            progressTintList = lightBlue
            indeterminateTintList = lightBlue
            progressBackgroundTintList =
                android.content.res.ColorStateList.valueOf(Color.rgb(40, 40, 40))
        }
        bar.addView(row, LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT))
        bar.addView(installProgress, LinearLayout.LayoutParams(MATCH_PARENT, dp(3)))
        installBar = bar
        return bar
    }

    private fun showInstall(text: String, pct: Int?, cancellable: Boolean) {
        runOnUiThread {
            installBar?.visibility = View.VISIBLE
            installStatus?.text = text
            val lightBlue = android.content.res.ColorStateList.valueOf(Color.rgb(100, 181, 246))
            installProgress?.progressTintList = lightBlue
            installProgress?.indeterminateTintList = lightBlue
            if (pct == null) {
                installProgress?.isIndeterminate = true
            } else {
                installProgress?.isIndeterminate = false
                installProgress?.progress = pct
            }
            installCancel?.visibility = if (cancellable) View.VISIBLE else View.GONE
        }
    }

    private fun finishInstall(message: String) {
        installing = false
        val ok = message.contains("已即時安裝完成") || message.contains("已放入客體") || message.contains("已匯入客體")
        runOnUiThread {
            Toast.makeText(this, message, Toast.LENGTH_LONG).show()
            if (ok) {
                // 完成線消失，不留花樣。
                installBar?.visibility = View.GONE
            } else {
                installBar?.visibility = View.VISIBLE
                installStatus?.text = message
                installProgress?.isIndeterminate = false
                installProgress?.progress = 100
                installProgress?.progressTintList =
                    android.content.res.ColorStateList.valueOf(Color.rgb(229, 115, 115))
                installCancel?.visibility = View.GONE
                installBar?.postDelayed({ if (!installing) installBar?.visibility = View.GONE }, 8000)
            }
        }
    }

    /** 下巴列按鍵（Android／iOS 共用同一形狀）：淺灰字、按壓變淡。 */
    private fun chinButton(bar: LinearLayout, label: String, description: Int,
                           touch: (MotionEvent) -> Unit): View {
        val v = TextView(this).apply {
            text = label
            textSize = 20f
            setTextColor(Color.LTGRAY)
            gravity = Gravity.CENTER
            contentDescription = getString(description)
            setOnTouchListener { view, e ->
                touch(e)
                view.alpha = if (e.actionMasked == MotionEvent.ACTION_DOWN ||
                    e.actionMasked == MotionEvent.ACTION_MOVE
                ) 0.5f else 1f
                true
            }
        }
        bar.addView(v, LinearLayout.LayoutParams(0, MATCH_PARENT, 1f))
        return v
    }

    private fun keyBar(): LinearLayout {
        val bar = LinearLayout(this).apply { gravity = Gravity.CENTER }
        fun key(label: String, description: Int, code: Int) = chinButton(bar, label, description) { e ->
            when (e.actionMasked) {
                MotionEvent.ACTION_DOWN -> guest.sendInput(InputEvents.key(code, true, System.nanoTime(), guest.inputEventBytes))
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL ->
                    guest.sendInput(InputEvents.key(code, false, System.nanoTime(), guest.inputEventBytes))
            }
        }
        key("◁", R.string.key_back, InputEvents.KEY_BACK)
        key("○", R.string.key_home, InputEvents.KEY_HOME)
        key("☰", R.string.key_menu, InputEvents.KEY_MENU)
        key("⌕", R.string.key_search, InputEvents.KEY_SEARCH)
        key("⏻", R.string.key_power, InputEvents.KEY_POWER)
        switchKey = chinButton(bar, "⇄", R.string.key_switch) { if (it.actionMasked == MotionEvent.ACTION_UP) showNext() }
        chinButton(bar, "⋮", R.string.key_host_menu) { if (it.actionMasked == MotionEvent.ACTION_UP) showHostMenu() }
        chinButton(bar, "✕", R.string.key_leave) { if (it.actionMasked == MotionEvent.ACTION_UP) finish() }
        bar.layoutParams = LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT)
        return bar
    }

    /** iOS 客體的下巴列：與 Android 客體同一列、同字形同順序。
     *  ☰ 按鈕保留但不彈選單（iOS 沒有選單鍵，點擊無動作）；
     *  ⋮ 在 ✕ 左邊開宿主選單、✕ 離開畫面客體留著。iOS 沒有返回／
     *  搜尋鍵，對應到最近的真動作（回主畫面／Spotlight／
     *  睡眠喚醒），由 IosGuestHost 提供。 */
    override fun createGuestKeyBar(actions: IosGuestHost.IosKeyActions): View {
        val bar = LinearLayout(this).apply {
            gravity = Gravity.CENTER
            setBackgroundColor(Color.BLACK)
        }
        fun key(label: String, description: Int, action: () -> Unit): View =
            chinButton(bar, label, description) {
                if (it.actionMasked == MotionEvent.ACTION_UP) action()
            }
        key("◁", R.string.key_back) { actions.back() }
        iosHomeKey = key("○", R.string.key_home) { actions.home() }
        key("☰", R.string.key_menu) { }
        key("⌕", R.string.key_search) { actions.search() }
        key("⏻", R.string.key_power) { actions.power() }
        iosHostKey = key("⋮", R.string.key_host_menu) { actions.hostMenu() }
        key("✕", R.string.key_leave) { actions.leave() }
        return bar
    }

    override fun onIosControlsChanged(busy: Boolean, ready: Boolean) {
        iosHostKey?.isEnabled = !busy
        iosHostKey?.alpha = if (busy) 0.45f else 1f
        iosHomeKey?.isEnabled = !busy && ready
        iosHomeKey?.alpha = if (!busy && ready) 1f else 0.55f
    }

    /** 下巴列 ✕ 旁邊 ⋮ 的宿主選單（照 App 現有深色對話框形狀）：
     *  簡訊模擬、安裝 APP、匯入檔案。✕ 本身維持離開畫面。 */
    private fun showHostMenu() {
        val items = arrayOf(
            getString(R.string.host_menu_sms),
            getString(R.string.host_menu_install_apk),
            getString(R.string.host_menu_import_file),
        )
        AlertDialog.Builder(this)
            .setTitle(R.string.host_menu_title)
            .setItems(items) { _, which ->
                when (which) {
                    0 -> showSmsDialog()
                    1 -> pickApk()
                    2 -> pickImportFile()
                }
            }
            .show()
    }

    private fun showSmsDialog() {
        val pad = dp(16)
        val from = EditText(this).apply {
            hint = getString(R.string.host_sms_from_hint)
            setText("10086")
        }
        val text = EditText(this).apply {
            hint = getString(R.string.host_sms_text_hint)
            setText(R.string.host_sms_default_text)
        }
        val box = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad / 2, pad, 0)
            addView(from)
            addView(text)
        }
        AlertDialog.Builder(this)
            .setTitle(R.string.host_menu_sms)
            .setView(box)
            .setPositiveButton(R.string.host_sms_send) { _, _ ->
                val line = "sms from=" + HostLink.encode(from.text.toString().trim()) +
                    " text=" + HostLink.encode(text.text.toString())
                guest.sendRadio(line)
                Toast.makeText(this, R.string.host_sms_sent, Toast.LENGTH_SHORT).show()
            }
            .setNegativeButton(android.R.string.cancel, null)
            .show()
    }


    /** 從宿主選 APK 裝進當前客體：串流複製（進度顯示百分比），
     *  驗證 zip 與套件資訊、minSdk 不超過客體版本。
     *  API 10（2.3）以上客體即時安裝：複製到 /data/local/tmp 後叫
     *  客體自己的 pm install -r，桌面立刻出現，成敗照 pm 輸出判；
     *  開機未完成明講等進桌面，不靜默落盤冒充即時。
     *  1.1／1.6 老客體與恢復模式保留 /data/app 重啟法並明講需重啟。 */
    private fun pickApk() {
        startActivityForResult(
            Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = "*/*"
            }, REQUEST_APK)
    }

    override fun onActivityResultAndroidGuest(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        val uri = data?.data
        if (resultCode != RESULT_OK || uri == null) return
        when (requestCode) {
            REQUEST_APK -> installApk(uri)
            REQUEST_IMPORT -> importFile(uri)
        }
    }

    /** 匯入檔案：選宿主檔案背景複製進客體 /sdcard/Download，
     *  淺藍線進度同安裝形狀，不擋客體畫面，可取消複製；
     *  完成提示客體路徑，失敗講原因。同名自動加 (1)(2)。 */
    private fun pickImportFile() {
        startActivityForResult(
            Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = "*/*"
            }, REQUEST_IMPORT)
    }

    private fun importFile(uri: Uri) {
        if (guest.info == null) {
            Toast.makeText(this, R.string.no_firmware, Toast.LENGTH_LONG).show()
            return
        }
        if (installing) {
            Toast.makeText(this, R.string.host_apk_busy, Toast.LENGTH_SHORT).show()
            return
        }
        installing = true
        installCancelled = false
        var name = contentResolver.query(uri,
            arrayOf(OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE), null, null, null)
            ?.use { c ->
                if (c.moveToFirst()) {
                    val n = if (!c.isNull(0)) c.getString(0) else null
                    val s = if (!c.isNull(1)) c.getLong(1) else -1L
                    n to s
                } else null to -1L
            } ?: (null to -1L)
        val total = name.second
        val rawName = (name.first ?: "imported-file").substringAfterLast('/')
            .substringAfterLast('\\').trim()
        val safeName = rawName.ifBlank { "imported-file" }
        showInstall(getString(R.string.host_import_copying, 0), 0, true)
        thread(name = "guest-import-file") {
            var part: File? = null
            val message = try {
                val dir = File(guest.paths.sdcard, "Download").apply { mkdirs() }
                var dest = File(dir, safeName)
                if (dest.exists()) {
                    val dot = safeName.lastIndexOf('.')
                    val base = if (dot > 0) safeName.substring(0, dot) else safeName
                    val ext = if (dot > 0) safeName.substring(dot) else ""
                    var i = 1
                    while (dest.exists()) { dest = File(dir, "$base ($i)$ext"); i++ }
                }
                part = File(dir, ".rb-import.part")
                if (part.exists()) part.delete()
                var done = 0L
                var lastPct = -1
                val input = contentResolver.openInputStream(uri)
                    ?: throw IllegalStateException(getString(R.string.host_apk_open_failed))
                input.use { ins ->
                    part.outputStream().use { out ->
                        val buf = ByteArray(65536)
                        while (true) {
                            if (installCancelled)
                                throw IllegalStateException(getString(R.string.host_import_cancelled))
                            val n = ins.read(buf)
                            if (n < 0) break
                            out.write(buf, 0, n)
                            done += n
                            val pct = if (total > 0) (done * 100 / total).toInt() else -1
                            if (pct != lastPct) {
                                lastPct = pct
                                showInstall(
                                    if (pct >= 0) getString(R.string.host_import_copying, pct)
                                    else getString(R.string.host_import_copying_mb, done / 1048576.0),
                                    if (pct >= 0) pct else null, true)
                            }
                        }
                    }
                }
                if (!part.renameTo(dest))
                    throw IllegalStateException(getString(R.string.host_apk_move_failed))
                part = null
                getString(R.string.host_import_done, dest.name)
            } catch (e: Exception) {
                part?.delete()
                getString(R.string.host_import_failed, e.message ?: e.javaClass.simpleName)
            }
            finishInstall(message)
        }
    }

    private fun installApk(uri: Uri) {
        val info = guest.info
        if (info == null) {
            Toast.makeText(this, R.string.no_firmware, Toast.LENGTH_LONG).show()
            return
        }
        if (installing) {
            Toast.makeText(this, R.string.host_apk_busy, Toast.LENGTH_SHORT).show()
            return
        }
        installing = true
        installCancelled = false
        val immediate = info.sdk >= 10 && !guest.recoveryMode
        val total = contentResolver.query(uri, arrayOf(OpenableColumns.SIZE), null, null, null)
            ?.use { if (it.moveToFirst() && !it.isNull(0)) it.getLong(0) else -1L } ?: -1L
        showInstall(getString(R.string.host_apk_copying, 0), 0, true)
        thread(name = "guest-install-apk") {
            var part: File? = null
            var staged: File? = null
            val message = try {
                if (immediate && (guest.state != Guest.State.RUNNING || !guest.bootCompleted()))
                    throw IllegalStateException(getString(R.string.host_apk_not_ready))
                val dir = File(guest.paths.tree,
                    if (immediate) "data/local/tmp" else "data/app").apply { mkdirs() }
                part = File(dir, ".rb-install.part")
                var done = 0L
                var lastPct = -1
                val input = contentResolver.openInputStream(uri)
                    ?: throw IllegalStateException(getString(R.string.host_apk_open_failed))
                input.use { ins ->
                    part.outputStream().use { out ->
                        val buf = ByteArray(65536)
                        while (true) {
                            if (installCancelled)
                                throw IllegalStateException(getString(R.string.host_apk_cancelled))
                            val n = ins.read(buf)
                            if (n < 0) break
                            out.write(buf, 0, n)
                            done += n
                            val pct = if (total > 0) (done * 100 / total).toInt() else -1
                            if (pct != lastPct) {
                                lastPct = pct
                                showInstall(
                                    if (pct >= 0) getString(R.string.host_apk_copying, pct)
                                    else getString(R.string.host_apk_copying_mb, done / 1048576.0),
                                    if (pct >= 0) pct else null, true)
                            }
                        }
                    }
                }
                // 驗證：zip 裡要有 AndroidManifest.xml，宿主解析得出套件名。
                ZipFile(part).use { zip ->
                    if (zip.getEntry("AndroidManifest.xml") == null)
                        throw IllegalStateException(getString(R.string.host_apk_not_apk))
                }
                @Suppress("DEPRECATION")
                val pkg = packageManager.getPackageArchiveInfo(part.path, 0)
                    ?: throw IllegalStateException(getString(R.string.host_apk_parse_failed))
                val minSdk = pkg.applicationInfo?.minSdkVersion ?: 0
                if (minSdk > info.sdk)
                    throw IllegalStateException(getString(R.string.host_apk_min_sdk, minSdk, info.sdk))
                if (!immediate) {
                    val dest = File(dir, pkg.packageName + ".apk")
                    if (dest.exists()) dest.delete()
                    if (!part.renameTo(dest))
                        throw IllegalStateException(getString(R.string.host_apk_move_failed))
                    part = null
                    getString(R.string.host_apk_done_reboot_old, pkg.packageName)
                } else {
                    staged = File(dir, "rb-install.apk")
                    if (staged.exists()) staged.delete()
                    if (!part.renameTo(staged))
                        throw IllegalStateException(getString(R.string.host_apk_move_failed))
                    part = null
                    val t0 = System.currentTimeMillis()
                    showInstall(getString(R.string.host_apk_installing_sec, 0), null, false)
                    val ticker = thread(name = "guest-install-ticker", isDaemon = true) {
                        runCatching {
                            while (installing) {
                                Thread.sleep(1000)
                                if (!installing) break
                                val sec = (System.currentTimeMillis() - t0) / 1000
                                showInstall(getString(R.string.host_apk_installing_sec, sec), null, false)
                            }
                        }
                    }
                    val result = try {
                        guest.installApkNow("/data/local/tmp/rb-install.apk") { line ->
                            val sec = (System.currentTimeMillis() - t0) / 1000
                            showInstall(
                                getString(R.string.host_apk_installing_sec, sec) + " " + line.take(40),
                                null, false)
                        } ?: throw IllegalStateException(getString(R.string.host_apk_not_ready))
                    } finally {
                        ticker.interrupt()
                    }
                    staged.delete()
                    staged = null
                    val out = result.output
                    when {
                        out.lineSequence().any { it.trim() == "Success" } ->
                            getString(R.string.host_apk_done_now, pkg.packageName)
                        else -> {
                            val failure = Regex("""Failure \[[^]]+]""").find(out)?.value
                                ?: out.trim().lineSequence().lastOrNull { it.isNotBlank() }
                                ?: "pm exit ${result.exitCode}"
                            getString(R.string.host_apk_pm_failed, failure)
                        }
                    }
                }
            } catch (e: Exception) {
                part?.delete()
                staged?.delete()
                getString(R.string.host_apk_failed, e.message ?: e.javaClass.simpleName)
            }
            finishInstall(message)
        }
    }

    /** 系統的返回手勢／返回鍵轉給客體。 */
    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean = forwardKey(keyCode, event, true)
        || super.onKeyDown(keyCode, event)

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean = forwardKey(keyCode, event, false)
        || super.onKeyUp(keyCode, event)

    private fun forwardKey(keyCode: Int, event: KeyEvent, down: Boolean): Boolean {
        if (iosMode()) return false
        val code = when (keyCode) {
            KeyEvent.KEYCODE_BACK -> InputEvents.KEY_BACK
            KeyEvent.KEYCODE_MENU -> InputEvents.KEY_MENU
            else -> return false
        }
        if (event.repeatCount == 0) guest.sendInput(InputEvents.key(code, down, System.nanoTime(), guest.inputEventBytes))
        return true
    }

    private fun dp(v: Int) = (v * resources.displayMetrics.density).toInt()

    companion object {
        const val EXTRA_ID = IosGuestHost.EXTRA_GUEST
        const val IOS_ID = IosGuestHost.IOS_GUEST_ID
        private const val REQUEST_BLUETOOTH = 1
        private const val REQUEST_APK = 2
        private const val REQUEST_IMPORT = 3
    }
}
