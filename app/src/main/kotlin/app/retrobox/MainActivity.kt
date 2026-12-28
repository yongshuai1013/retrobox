package app.retrobox

import android.Manifest
import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.Build
import android.os.Bundle
import android.provider.Settings
import android.view.Gravity
import android.view.Menu
import android.view.MenuItem
import android.view.View
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.ViewGroup.LayoutParams.WRAP_CONTENT
import android.view.WindowManager
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.PopupMenu
import android.widget.ProgressBar
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import app.retrobox.core.Diagnostics
import app.retrobox.core.deleteTree
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import dev.portquarry.android.IosGuestHost
import kotlin.concurrent.thread

/** 系統清單：每套系統一張卡片；右上角選單有「設定」。 */
class MainActivity : Activity() {
    private lateinit var status: TextView
    private lateinit var progress: ProgressBar
    private lateinit var list: LinearLayout
    private lateinit var add: Button
    private lateinit var ios6: View
    private lateinit var ios6Detail: TextView
    private lateinit var ios6Boot: Button
    private lateinit var ios6Shutdown: Button
    private lateinit var phantom: TextView
    private val cards = LinkedHashMap<String, Card>()
    private val onChange = { refresh() }

    /** 檔案選擇器開著時 Activity 可能重建，這些要跟著保存。 */
    private var importTarget: String? = null
    private var importFresh = false
    private var diagnosticsTarget: String? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        savedInstanceState?.let {
            importTarget = it.getString(STATE_IMPORT)
            importFresh = it.getBoolean(STATE_FRESH)
            diagnosticsTarget = it.getString(STATE_DIAGNOSTICS)
        }
        val column = vertical().apply {
            val p = dp(16)
            setPadding(p, p, p, p)
            isFocusableInTouchMode = true // 否則可選取的說明文字會搶走焦點，畫面自己捲到底
        }
        status = column.addRow(TextView(this).apply { textSize = 15f }, 0)
        progress = column.addRow(ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal).apply {
            isIndeterminate = true
        })
        list = column.addRow(vertical(), 0)
        ios6 = column.addRow(ios6Card(), 12)
        add = column.addRow(button(R.string.add_system) { chooseFirmware(Guests.newId(this), true) }, 16)
        phantom = column.addRow(TextView(this).apply {
            text = getString(R.string.phantom_note)
            setTextIsSelectable(true)
        }, 24)
        setContentView(ScrollView(this).apply { addView(column, MATCH_PARENT, WRAP_CONTENT) })
    }

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        outState.putString(STATE_IMPORT, importTarget)
        outState.putBoolean(STATE_FRESH, importFresh)
        outState.putString(STATE_DIAGNOSTICS, diagnosticsTarget)
    }

    override fun onCreateOptionsMenu(menu: Menu): Boolean {
        menu.add(0, MENU_SETTINGS, 0, R.string.settings).setShowAsAction(MenuItem.SHOW_AS_ACTION_NEVER)
        menu.add(0, MENU_IOS_PROBE, 1, R.string.ios_probe).setShowAsAction(MenuItem.SHOW_AS_ACTION_NEVER)
        return true
    }

    override fun onOptionsItemSelected(item: MenuItem): Boolean {
        when (item.itemId) {
            MENU_SETTINGS -> startActivity(Intent(this, SettingsActivity::class.java))
            MENU_IOS_PROBE -> runIosProbe()
            else -> return super.onOptionsItemSelected(item)
        }
        return true
    }

    /** iOS 原生探針：exec ELF32 helper，判 32 位元原生執行＋seccomp PC 分流＋速度。 */
    private fun runIosProbe() {
        Toast.makeText(this, R.string.ios_probe_running, Toast.LENGTH_SHORT).show()
        thread(name = "ios-probe") {
            val text = try {
                val exe = java.io.File(applicationInfo.nativeLibraryDir, "librbiosprobe.so")
                if (!exe.isFile) throw IllegalStateException("librbiosprobe.so missing")
                val proc = ProcessBuilder(exe.absolutePath)
                    .redirectErrorStream(true).start()
                val out = proc.inputStream.bufferedReader().readText()
                val code = proc.waitFor()
                "exit=$code\n$out"
            } catch (e: Exception) {
                "exec=FAIL ${e.javaClass.simpleName}: ${e.message}"
            }
            try {
                java.io.File(filesDir, "ios-native-probe.txt").writeText(text)
            } catch (_: Exception) {
            }
            runOnUiThread {
                if (isFinishing || isDestroyed) return@runOnUiThread
                AlertDialog.Builder(this)
                    .setTitle(R.string.ios_probe)
                    .setMessage(text)
                    .setPositiveButton(android.R.string.ok, null)
                    .show()
            }
        }
    }

    override fun onStart() {
        super.onStart()
        Guests.addListener(onChange)
        refresh()
    }

    override fun onStop() {
        Guests.removeListener(onChange)
        super.onStop()
    }

    private fun refresh() {
        val guests = Guests.installed(this)
        val importing = ImportJob.running

        val lines = ArrayList<String>()
        when {
            importing -> lines.add(ImportJob.message)
            guests.isEmpty() -> lines.add(getString(R.string.intro))
        }
        if (!importing) ImportJob.result?.let { lines.add(it) }
        status.text = lines.joinToString("\n\n")
        status.visibility = if (lines.isEmpty()) View.GONE else View.VISIBLE
        progress.visibility = if (importing) View.VISIBLE else View.GONE
        add.isEnabled = !importing
        add.text = getString(if (guests.isEmpty()) R.string.import_firmware else R.string.add_system)
        phantom.visibility = if (phantomKillerActive()) View.VISIBLE else View.GONE
        ios6.visibility = if (ios6Installed()) View.VISIBLE else View.GONE
        val iosRunning = IosGuestHost.guestRunning
        ios6Detail.text = getString(R.string.ios6_detail) +
            if (iosRunning) "\n" + getString(R.string.state_running) else ""
        ios6Boot.text = getString(if (iosRunning) R.string.show_screen else R.string.boot)
        ios6Shutdown.visibility = if (iosRunning) View.VISIBLE else View.GONE

        // 卡片原地更新：匯入中每 250 ms 重建會吃掉點擊。
        val ids = guests.map { it.id }
        if (ids != cards.keys.toList()) {
            cards.keys.retainAll(ids.toSet())
            list.removeAllViews()
            val ordered = guests.map { g -> cards.getOrPut(g.id) { Card(g) } }
            cards.clear()
            ordered.forEach {
                cards[it.guest.id] = it
                list.addRow(it.view, 12)
            }
        }
        cards.values.forEach { it.update(importing) }

        if (importing) window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        else window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
    }

    private inner class Card(val guest: Guest) {
        val view = vertical().apply {
            val p = dp(14)
            setPadding(p, p, p, p)
            background = GradientDrawable().apply {
                cornerRadius = dp(10).toFloat()
                setColor(0x1affffff)
            }
        }
        private val title = view.addRow(TextView(this@MainActivity).apply {
            textSize = 18f
            setTypeface(typeface, Typeface.BOLD)
        }, 0)
        private val detail = view.addRow(TextView(this@MainActivity).apply { alpha = 0.75f }, 4)
        private val row = view.addRow(LinearLayout(this@MainActivity).apply { gravity = Gravity.CENTER_VERTICAL }, 8)
        private val boot = button(R.string.boot) { boot(guest) }
        private val shutdown = button(R.string.power_off) { GuestService.stop(this@MainActivity, guest.id) }
        private val more = Button(this@MainActivity).apply {
            setText(R.string.more)
            setOnClickListener { showMore(it, guest) }
        }

        init {
            row.addView(boot, LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f))
            row.addView(shutdown, LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f))
            row.addView(more, LinearLayout.LayoutParams(WRAP_CONTENT, WRAP_CONTENT))
        }

        fun update(importing: Boolean) {
            val info = guest.info ?: return
            val state = guest.state
            title.text = Guests.displayName(this@MainActivity, guest)
            val lines = arrayListOf(getString(R.string.firmware_status, info.model, info.release, info.build))
            if (!info.tested) lines.add(getString(R.string.untested_firmware))
            val busy = importing && ImportJob.target == guest.id
            when {
                busy -> Unit
                state == Guest.State.RUNNING -> lines.add(getString(R.string.state_running))
                state == Guest.State.STARTING -> lines.add(getString(R.string.state_booting))
                else -> guest.lastMessage?.let { lines.add(it) }
            }
            detail.text = lines.joinToString("\n")
            boot.isEnabled = !busy
            boot.text = getString(if (state == Guest.State.STOPPED) R.string.boot else R.string.show_screen)
            shutdown.visibility = if (state == Guest.State.STOPPED) View.GONE else View.VISIBLE
            more.isEnabled = !busy
        }
    }

    /** iOS 6 客體是否已匯入（PortQuarry 宿主把韌體放在 filesDir/firmware-<uuid>）。 */
    private fun ios6Installed(): Boolean {
        val name = getSharedPreferences("portquarry", MODE_PRIVATE).getString("firmware", "") ?: ""
        return name.matches(Regex("firmware-[0-9a-f-]{36}")) && java.io.File(filesDir, name).isDirectory
    }

    /** iOS 6 客體卡片：匯入 iOS 映像後才出現，與 Android 客體同列；開機進我們客體窗口。 */
    private fun ios6Card(): View {
        val card = vertical().apply {
            val p = dp(14)
            setPadding(p, p, p, p)
            background = GradientDrawable().apply {
                cornerRadius = dp(10).toFloat()
                setColor(0x1affffff)
            }
        }
        card.addRow(TextView(this).apply {
            text = getString(R.string.ios6_title)
            textSize = 18f
            setTypeface(typeface, Typeface.BOLD)
        }, 0)
        ios6Detail = card.addRow(TextView(this).apply {
            text = getString(R.string.ios6_detail)
            alpha = 0.75f
        }, 4)
        val row = card.addRow(LinearLayout(this).apply { gravity = Gravity.CENTER_VERTICAL }, 8)
        ios6Boot = button(R.string.boot) {
            startActivity(Intent(this, ScreenActivity::class.java)
                .putExtra(ScreenActivity.EXTRA_ID, ScreenActivity.IOS_ID)
                .addFlags(Intent.FLAG_ACTIVITY_REORDER_TO_FRONT))
        }
        row.addView(ios6Boot, LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f))
        ios6Shutdown = button(R.string.power_off) {
            IosGuestHost.stopGuest()
            refresh()
        }
        row.addView(ios6Shutdown, LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f))
        row.addView(Button(this).apply {
            setText(R.string.more)
            setOnClickListener { anchor ->
                val menu = PopupMenu(this@MainActivity, anchor)
                val stopped = !IosGuestHost.guestRunning
                menu.menu.add(0, ITEM_SETTINGS, 0, R.string.guest_settings)
                menu.menu.add(0, ITEM_REIMPORT, 1, R.string.reimport_firmware).isEnabled = stopped
                menu.menu.add(0, ITEM_DIAGNOSTICS, 2, R.string.export_diagnostics)
                menu.menu.add(0, ITEM_DELETE, 3, R.string.delete).isEnabled = stopped
                menu.setOnMenuItemClickListener { item ->
                    when (item.itemId) {
                        ITEM_SETTINGS -> startActivity(
                            Intent(this@MainActivity, GuestSettingsActivity::class.java)
                                .putExtra(GuestSettingsActivity.EXTRA_GUEST, ScreenActivity.IOS_ID))
                        ITEM_REIMPORT -> chooseFirmware(ScreenActivity.IOS_ID, false)
                        ITEM_DIAGNOSTICS -> chooseDiagnostics(ScreenActivity.IOS_ID)
                        ITEM_DELETE -> confirm(
                            getString(R.string.delete_warning, getString(R.string.ios6_title))) { deleteIos6() }
                    }
                    true
                }
                menu.show()
            }
        }, LinearLayout.LayoutParams(WRAP_CONTENT, WRAP_CONTENT))
        return card
    }

    private fun deleteIos6() {
        val prefs = getSharedPreferences("portquarry", MODE_PRIVATE)
        val name = prefs.getString("firmware", "") ?: ""
        thread(name = "delete-ios6") {
            if (name.matches(Regex("firmware-[0-9a-f-]{36}"))) {
                runCatching { AndroidSys.deleteTree(java.io.File(filesDir, name)) }
            }
            runCatching { AndroidSys.deleteTree(java.io.File(filesDir, "Documents")) }
            runCatching { AndroidSys.deleteTree(java.io.File(filesDir, "ios6-data")) }
            prefs.edit().remove("firmware").apply()
            runOnUiThread { refresh() }
        }
    }

    private fun showMore(anchor: View, guest: Guest) {
        val stopped = guest.state == Guest.State.STOPPED
        val menu = PopupMenu(this, anchor)
        menu.menu.add(0, ITEM_SETTINGS, 0, R.string.guest_settings)
        menu.menu.add(0, ITEM_RECOVERY, 1, R.string.recovery_section).isEnabled = stopped && !ImportJob.running
        menu.menu.add(0, ITEM_RENAME, 2, R.string.rename)
        menu.menu.add(0, ITEM_REIMPORT, 3, R.string.reimport_firmware).isEnabled = stopped && !ImportJob.running
        menu.menu.add(0, ITEM_DIAGNOSTICS, 4, R.string.export_diagnostics)
        menu.menu.add(0, ITEM_DELETE, 5, R.string.delete).isEnabled = stopped
        menu.setOnMenuItemClickListener { item ->
            when (item.itemId) {
                ITEM_SETTINGS -> startActivity(Intent(this, GuestSettingsActivity::class.java).putExtra(GuestSettingsActivity.EXTRA_GUEST, guest.id))
                ITEM_RECOVERY -> {
                    guest.start(recovery = true)
                    GuestService.start(this)
                    startActivity(Intent(this, ScreenActivity::class.java).putExtra(ScreenActivity.EXTRA_ID, guest.id))
                }
                ITEM_RENAME -> rename(guest)
                ITEM_REIMPORT -> confirm(getString(R.string.reimport_warning)) { chooseFirmware(guest.id, false) }
                ITEM_DIAGNOSTICS -> chooseDiagnostics(guest.id)
                ITEM_DELETE -> confirm(getString(R.string.delete_warning, Guests.displayName(this, guest))) {
                    cards.remove(guest.id)?.let { list.removeView(it.view) }
                    Guests.delete(this, guest)
                }
            }
            true
        }
        menu.show()
    }

    private fun rename(guest: Guest) {
        val edit = EditText(this).apply {
            setText(guest.customName.orEmpty())
            hint = getString(R.string.name_hint)
            setSingleLine(true)
        }
        AlertDialog.Builder(this)
            .setTitle(R.string.rename)
            .setView(edit)
            .setPositiveButton(android.R.string.ok) { _, _ ->
                guest.customName = edit.text.toString()
                Guests.notifyListeners()
            }
            .setNegativeButton(android.R.string.cancel, null)
            .show()
    }

    private fun confirm(message: String, action: () -> Unit) {
        AlertDialog.Builder(this)
            .setMessage(message)
            .setPositiveButton(android.R.string.ok) { _, _ -> action() }
            .setNegativeButton(android.R.string.cancel, null)
            .show()
    }

    /** Android 12 起系統會砍掉 app 的子行程；14+ 的開發人員選項可關閉（這裡讀得到）。 */
    private fun phantomKillerActive(): Boolean = Build.VERSION.SDK_INT >= 31 &&
        Settings.Global.getString(contentResolver, "settings_enable_monitor_phantom_procs") != "false"

    private fun boot(guest: Guest) {
        if (Build.VERSION.SDK_INT >= 33 &&
            checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED
        ) {
            requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), 0)
        }
        if (guest.state == Guest.State.STOPPED) {
            if (Guests.active().isNotEmpty()) {
                Toast.makeText(this, R.string.second_guest, Toast.LENGTH_LONG).show()
            }
            guest.start() // 先設成開機中，螢幕畫面才不會以為已經關機而離開
            GuestService.start(this)
        }
        startActivity(Intent(this, ScreenActivity::class.java).putExtra(ScreenActivity.EXTRA_ID, guest.id))
    }

    private fun chooseFirmware(id: String, fresh: Boolean) {
        importTarget = id
        importFresh = fresh
        val intent = Intent(Intent.ACTION_OPEN_DOCUMENT)
            .addCategory(Intent.CATEGORY_OPENABLE)
            .setType("*/*")
        startActivityForResult(intent, REQUEST_FIRMWARE)
    }

    private fun isIpsw(uri: android.net.Uri): Boolean {
        val name = runCatching {
            contentResolver.query(uri, arrayOf(android.provider.OpenableColumns.DISPLAY_NAME), null, null, null)
                ?.use { if (it.moveToFirst()) it.getString(0) else null }
        }.getOrNull() ?: uri.lastPathSegment
        return name?.lowercase(Locale.ROOT)?.endsWith(".ipsw") == true
    }

    private fun chooseDiagnostics(id: String) {
        diagnosticsTarget = id
        val stamp = SimpleDateFormat("yyyyMMdd-HHmm", Locale.ROOT).format(Date())
        val intent = Intent(Intent.ACTION_CREATE_DOCUMENT)
            .addCategory(Intent.CATEGORY_OPENABLE)
            .setType("application/zip")
            .putExtra(Intent.EXTRA_TITLE, "retrobox-diag-$stamp.zip")
        startActivityForResult(intent, REQUEST_DIAGNOSTICS)
    }

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        val uri = data?.data
        if (resultCode != RESULT_OK || uri == null) return
        when (requestCode) {
            REQUEST_FIRMWARE -> {
                if (isIpsw(uri)) {
                    // iOS 映像：在我們客體窗口安裝，裝好直接開機進 iOS 桌面。
                    startActivity(Intent(this, ScreenActivity::class.java)
                        .putExtra(ScreenActivity.EXTRA_ID, ScreenActivity.IOS_ID)
                        .setData(uri)
                        .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION))
                } else {
                    importTarget?.let { ImportJob.start(this, uri, it, importFresh) }
                }
            }
            REQUEST_DIAGNOSTICS -> {
                val target = diagnosticsTarget ?: return
                val app = applicationContext
                val base = "RetroBox ${packageManager.getPackageInfo(packageName, 0).versionName}\n" +
                    "${Build.MANUFACTURER} ${Build.MODEL}, Android ${Build.VERSION.RELEASE} (${Build.VERSION.SDK_INT})\n" +
                    "kernel ${System.getProperty("os.version")}, ${Build.SUPPORTED_ABIS.joinToString()}\n"
                if (target == ScreenActivity.IOS_ID) {
                    val prefs = getSharedPreferences("portquarry", MODE_PRIVATE)
                    val header = base +
                        "guest: iPhone 4, iOS 6.0 (PortQuarry), running: ${IosGuestHost.guestRunning}\n" +
                        "firmware: ${prefs.getString("firmware", "")}\n" +
                        "diagnostic log: ${if (prefs.getBoolean("diagnosticLog", false)) "on" else "off"}"
                    thread {
                        val message = try {
                            app.contentResolver.openOutputStream(uri)!!.use {
                                Diagnostics.writeIos(filesDir, header, it)
                            }
                            app.getString(R.string.diagnostics_saved)
                        } catch (e: Exception) {
                            e.message ?: e.javaClass.simpleName
                        }
                        runOnUiThread { Toast.makeText(app, message, Toast.LENGTH_LONG).show() }
                    }
                } else {
                    val guest = Guests.get(this, target)
                    val header = base +
                        "GPU: ${guest.gpuName ?: "software"}, running: ${Guests.active().size}\n" +
                        "last: ${guest.lastMessage}"
                    thread {
                        val message = try {
                            app.contentResolver.openOutputStream(uri)!!.use {
                                Diagnostics.write(guest.paths, header, it, AndroidSys)
                            }
                            app.getString(R.string.diagnostics_saved)
                        } catch (e: Exception) {
                            e.message ?: e.javaClass.simpleName
                        }
                        runOnUiThread { Toast.makeText(app, message, Toast.LENGTH_LONG).show() }
                    }
                }
            }
        }
    }

    private fun vertical() = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }

    private fun <T : View> LinearLayout.addRow(child: T, top: Int = 12): T {
        addView(child, LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT).apply { topMargin = dp(top) })
        return child
    }

    private fun button(label: Int, click: () -> Unit) = Button(this).apply {
        text = getString(label)
        setOnClickListener { click() }
    }

    private fun dp(v: Int) = (v * resources.displayMetrics.density).toInt()

    private companion object {
        const val REQUEST_FIRMWARE = 1
        const val REQUEST_DIAGNOSTICS = 2
        const val MENU_SETTINGS = 1
        const val MENU_IOS_PROBE = 2
        const val ITEM_RENAME = 1
        const val ITEM_REIMPORT = 2
        const val ITEM_DIAGNOSTICS = 3
        const val ITEM_DELETE = 4
        const val ITEM_SETTINGS = 5
        const val ITEM_RECOVERY = 6
        const val STATE_IMPORT = "importTarget"
        const val STATE_FRESH = "importFresh"
        const val STATE_DIAGNOSTICS = "diagnosticsTarget"
    }
}
