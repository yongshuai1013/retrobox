package app.retrobox

import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.provider.DocumentsContract
import android.view.MenuItem
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.ViewGroup.LayoutParams.WRAP_CONTENT
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Switch
import android.widget.TextView
import android.widget.Toast
import app.retrobox.core.GuestBackup
import app.retrobox.core.Recovery
import app.retrobox.core.deleteTree
import java.io.File
import dev.portquarry.android.IosGuestHost
import kotlin.concurrent.thread

/** 每套客體各自的設定（從系統清單的「更多」→「客體設定」進入）。 */
class GuestSettingsActivity : Activity() {
    private lateinit var guest: Guest
    private lateinit var includeData: Switch
    private lateinit var backupButton: Button
    private lateinit var restoreButton: Button
    private lateinit var uploadRecoveryButton: Button
    private lateinit var recoveryStatus: TextView
    private lateinit var status: TextView
    private var iosBackupButton: Button? = null
    private var iosRestoreButton: Button? = null
    private var iosIpswButton: Button? = null
    private var iosStatus: TextView? = null
    private var progressBar: InstallProgressBar? = null
    private var busy = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setTitle(R.string.guest_settings)
        actionBar?.setDisplayHomeAsUpEnabled(true)
        val id = intent.getStringExtra(EXTRA_GUEST) ?: run { finish(); return }
        if (id == ScreenActivity.IOS_ID) { iosSettings(); return }
        guest = Guests.get(this, id)
        val column = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            val p = dp(20)
            setPadding(p, p, p, p)
            isFocusableInTouchMode = true
        }
        column.addView(Switch(this).apply {
            setText(R.string.native_mode)
            textSize = 16f
            isChecked = Guests.nativeMode(guest)
            setOnCheckedChangeListener { _, on -> Guests.setNativeMode(guest, on) }
        }, row(0))
        column.addView(note(R.string.native_mode_note), row(4))
        column.addView(Switch(this).apply {
            setText(R.string.gpu_present)
            textSize = 16f
            isChecked = Guests.gpuPresent(this@GuestSettingsActivity, guest)
            setOnCheckedChangeListener { _, on ->
                Guests.setGpuPresent(this@GuestSettingsActivity, guest, on)
            }
        }, row(16))
        column.addView(note(R.string.gpu_present_note), row(4))
        column.addView(TextView(this).apply {
            setText(R.string.recovery_section)
            textSize = 16f
        }, row(24))
        column.addView(note(R.string.recovery_note), row(4))
        recoveryStatus = TextView(this).apply { textSize = 13f }
        column.addView(recoveryStatus, row(8))
        uploadRecoveryButton = Button(this).apply {
            setText(R.string.upload_recovery)
            setOnClickListener {
                if (guest.state != Guest.State.STOPPED || busy) { refreshEnabled(); return@setOnClickListener }
                startActivityForResult(
                    Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                        addCategory(Intent.CATEGORY_OPENABLE)
                        type = "*/*"
                    }, REQUEST_RECOVERY)
            }
        }
        column.addView(uploadRecoveryButton, row(12))
        column.addView(TextView(this).apply {
            setText(R.string.backup_section)
            textSize = 16f
        }, row(24))
        column.addView(note(R.string.backup_note), row(4))
        includeData = Switch(this).apply {
            setText(R.string.backup_include_data)
            textSize = 16f
            isChecked = true
        }
        column.addView(includeData, row(12))
        backupButton = Button(this).apply {
            setText(R.string.backup_guest)
            setOnClickListener { pickTree(REQUEST_BACKUP) }
        }
        column.addView(backupButton, row(12))
        restoreButton = Button(this).apply {
            setText(R.string.restore_guest)
            setOnClickListener { pickTree(REQUEST_RESTORE) }
        }
        column.addView(restoreButton, row(8))
        status = TextView(this).apply { textSize = 13f }
        column.addView(status, row(8))
        progressBar = InstallProgressBar(this)
        column.addView(progressBar, row(4))
        refreshEnabled()
        setContentView(ScrollView(this).apply { addView(column, MATCH_PARENT, WRAP_CONTENT) })
    }

    /** iOS 客體設定：與 Android 客體同一頁形狀，開關寫 portquarry 偏好並即時套到執行中客體。 */
    private fun iosSettings() {
        val prefs = getSharedPreferences("portquarry", MODE_PRIVATE)
        val column = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            val p = dp(20)
            setPadding(p, p, p, p)
        }
        fun toggle(label: String, key: String, top: Int) {
            column.addView(Switch(this).apply {
                text = label
                textSize = 16f
                isChecked = prefs.getBoolean(key, true)
                setOnCheckedChangeListener { _, on ->
                    prefs.edit().putBoolean(key, on).apply()
                    IosGuestHost.applyGuestSettings()
                }
            }, row(top))
        }
        toggle("Guest network access", "guestNetwork", 0)
        toggle("Bluetooth", "fakeBluetooth", 16)
        toggle("Cellular data (3G)", "fakeCellular", 16)
        toggle("Window server rendering", "uikitWindowServer", 16)
        column.addView(TextView(this).apply {
            setText(R.string.backup_section)
            textSize = 16f
        }, row(24))
        column.addView(note(R.string.ios_backup_note), row(4))
        iosBackupButton = Button(this).apply {
            setText(R.string.ios_backup_guest)
            setOnClickListener {
                if (IosGuestHost.guestRunning || busy) { refreshIosEnabled(); return@setOnClickListener }
                val stamp = java.text.SimpleDateFormat("yyyyMMdd-HHmm", java.util.Locale.US)
                    .format(java.util.Date())
                startActivityForResult(Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
                    addCategory(Intent.CATEGORY_OPENABLE)
                    type = "application/zip"
                    putExtra(Intent.EXTRA_TITLE, "RetroBox-iOS6-backup-$stamp.pqbackup")
                }, REQUEST_IOS_BACKUP)
            }
        }
        column.addView(iosBackupButton, row(12))
        iosRestoreButton = Button(this).apply {
            setText(R.string.ios_restore_guest)
            setOnClickListener {
                if (IosGuestHost.guestRunning || busy) { refreshIosEnabled(); return@setOnClickListener }
                AlertDialog.Builder(this@GuestSettingsActivity)
                    .setMessage(R.string.ios_restore_warning)
                    .setNegativeButton(android.R.string.cancel, null)
                    .setPositiveButton(R.string.ios_restore_guest) { _, _ ->
                        startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                            addCategory(Intent.CATEGORY_OPENABLE)
                            type = "*/*"
                        }, REQUEST_IOS_RESTORE)
                    }
                    .show()
            }
        }
        column.addView(iosRestoreButton, row(8))
        column.addView(note(R.string.ios_ipsw_note), row(16))
        iosIpswButton = Button(this).apply {
            setText(R.string.ios_ipsw_guest)
            setOnClickListener {
                if (IosGuestHost.guestRunning || busy) { refreshIosEnabled(); return@setOnClickListener }
                val stamp = java.text.SimpleDateFormat("yyyyMMdd-HHmm", java.util.Locale.US)
                    .format(java.util.Date())
                startActivityForResult(Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
                    addCategory(Intent.CATEGORY_OPENABLE)
                    type = "application/zip"
                    putExtra(Intent.EXTRA_TITLE, "RetroBox-iPhone3,1-6.0-10A403-$stamp.ipsw")
                }, REQUEST_IOS_IPSW)
            }
        }
        column.addView(iosIpswButton, row(12))
        iosStatus = TextView(this).apply { textSize = 13f }
        column.addView(iosStatus, row(8))
        progressBar = InstallProgressBar(this)
        column.addView(progressBar, row(4))
        refreshIosEnabled()
        setContentView(ScrollView(this).apply { addView(column, MATCH_PARENT, WRAP_CONTENT) })
    }

    private fun refreshIosEnabled() {
        val enabled = !IosGuestHost.guestRunning && !busy
        iosBackupButton?.isEnabled = enabled
        iosRestoreButton?.isEnabled = enabled
        iosIpswButton?.isEnabled = enabled
        val note = getString(R.string.backup_running_note)
        if (IosGuestHost.guestRunning && !busy) iosStatus?.text = note
        else if (!busy && iosStatus?.text == note) iosStatus?.text = ""
    }

    private fun runIosTransfer(uri: Uri, backup: Boolean) {
        busy = true
        refreshIosEnabled()
        iosStatus?.text = getString(
            if (backup) R.string.ios_backup_guest else R.string.ios_restore_guest)
        progressBar?.show(iosStatus?.text?.toString() ?: "", null)
        thread(name = if (backup) "ios-backup" else "ios-restore") {
            val progress = IosGuestHost.TransferProgress { label, pct ->
                progressBar?.show(label, pct)
            }
            var ok = false
            val message = try {
                val summary = if (backup) IosGuestHost.exportBackup(this, uri, progress)
                    else IosGuestHost.importBackup(this, uri, progress)
                ok = true
                getString(if (backup) R.string.ios_backup_done else R.string.ios_restore_done,
                    summary)
            } catch (e: Exception) {
                getString(if (backup) R.string.backup_failed else R.string.restore_failed,
                    e.message ?: e.javaClass.simpleName)
            }
            progressBar?.finish(ok, message)
            runOnUiThread {
                busy = false
                iosStatus?.text = message
                Toast.makeText(this, message, Toast.LENGTH_LONG).show()
                refreshIosEnabled()
                iosStatus?.text = message
            }
        }
    }

    private fun runIosIpswExport(uri: Uri) {
        busy = true
        refreshIosEnabled()
        iosStatus?.text = getString(R.string.ios_ipsw_guest)
        progressBar?.show(iosStatus?.text?.toString() ?: "", null)
        thread(name = "ios-ipsw-export") {
            var ok = false
            val message = try {
                val summary = IosGuestHost.exportIpsw(this, uri) { label, pct ->
                    progressBar?.show(label, pct)
                }
                ok = true
                getString(R.string.ios_ipsw_done, summary)
            } catch (e: Exception) {
                getString(R.string.backup_failed, e.message ?: e.javaClass.simpleName)
            }
            progressBar?.finish(ok, message)
            runOnUiThread {
                busy = false
                iosStatus?.text = message
                Toast.makeText(this, message, Toast.LENGTH_LONG).show()
                refreshIosEnabled()
                iosStatus?.text = message
            }
        }
    }

    override fun onResume() {
        super.onResume()
        if (::guest.isInitialized) refreshEnabled() else refreshIosEnabled()
    }

    private fun refreshEnabled() {
        val stopped = guest.state == Guest.State.STOPPED
        val enabled = stopped && !busy
        backupButton.isEnabled = enabled
        restoreButton.isEnabled = enabled
        uploadRecoveryButton.isEnabled = enabled
        recoveryStatus.text = if (Recovery.present(guest.paths) ||
            guest.paths.recoveryImage.isFile) {
            val (kindText, _) = Recovery.classify(guest.paths)
            getString(R.string.recovery_present_kind, kindText)
        } else {
            getString(R.string.recovery_absent)
        }
        includeData.isEnabled = enabled
        if (!stopped && !busy) status.setText(R.string.backup_running_note)
        else if (!busy && status.text == getString(R.string.backup_running_note)) status.text = ""
    }

    private fun pickTree(request: Int) {
        if (guest.state != Guest.State.STOPPED || busy) { refreshEnabled(); return }
        startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), request)
    }

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        val uri = data?.data
        if (resultCode != RESULT_OK || uri == null) return
        when (requestCode) {
            REQUEST_IOS_BACKUP -> runIosTransfer(uri, backup = true)
            REQUEST_IOS_RESTORE -> runIosTransfer(uri, backup = false)
            REQUEST_IOS_IPSW -> runIosIpswExport(uri)
            REQUEST_RECOVERY -> runUploadRecovery(uri)
            REQUEST_BACKUP -> runBackup(uri)
            REQUEST_RESTORE -> AlertDialog.Builder(this)
                .setMessage(R.string.restore_warning)
                .setNegativeButton(android.R.string.cancel, null)
                .setPositiveButton(R.string.restore_guest) { _, _ -> runRestore(uri) }
                .show()
        }
    }

    private fun runUploadRecovery(uri: Uri) {
        setBusy(true)
        setStatus(getString(R.string.recovery_uploading))
        progressBar?.show(getString(R.string.recovery_uploading), 0)
        val total = contentResolver.query(uri,
            arrayOf(android.provider.OpenableColumns.SIZE), null, null, null)
            ?.use { if (it.moveToFirst() && !it.isNull(0)) it.getLong(0) else -1L } ?: -1L
        thread(name = "guest-recovery-upload") {
            var ok = false
            val message = try {
                val bytes = contentResolver.openInputStream(uri)?.use { input ->
                    val out = java.io.ByteArrayOutputStream()
                    val buf = ByteArray(65536)
                    var lastPct = -1
                    while (true) {
                        val n = input.read(buf)
                        if (n < 0) break
                        out.write(buf, 0, n)
                        if (total > 0) {
                            val pct = (out.size() * 100L / total).toInt()
                            if (pct != lastPct) {
                                lastPct = pct
                                progressBar?.show(
                                    getString(R.string.recovery_uploading) + " " + pct + "%",
                                    pct * 90 / 100)
                            }
                        }
                        if (out.size() > (64 shl 20)) {
                            throw IllegalStateException("recovery.img 過大（上限 64 MB）")
                        }
                    }
                    out.toByteArray()
                } ?: throw IllegalStateException("cannot open recovery image")
                val info = guest.info ?: throw IllegalStateException(getString(R.string.no_firmware))
                progressBar?.show(getString(R.string.recovery_uploading), 95)
                Recovery.install(guest.paths, AndroidSys, bytes, info.is64Bit, app.retrobox.core.Recovery.Source.UPLOAD)
                ok = true
                getString(R.string.recovery_uploaded)
            } catch (e: Exception) {
                getString(R.string.recovery_upload_failed, e.message ?: e.javaClass.simpleName)
            }
            progressBar?.finish(ok, message)
            finishJob(message)
        }
    }

    private fun runBackup(tree: Uri) {
        val withData = includeData.isChecked
        setBusy(true)
        progressBar?.show(getString(R.string.backup_guest), 0)
        thread(name = "guest-backup") {
            val tmp = File(cacheDir, "backup-${guest.id}")
            var ok = false
            val message = try {
                if (tmp.exists()) AndroidSys.deleteTree(tmp)
                tmp.mkdirs()
                GuestBackup.backup(guest.paths, AndroidSys, tmp, withData) { label, pct ->
                    setStatus(getString(R.string.backup_progress, label, pct))
                    progressBar?.show(getString(R.string.backup_progress, label, pct),
                        pct * 70 / 100)
                }
                val files = tmp.listFiles()?.filter { it.isFile }?.sortedBy { it.name }
                    ?: throw IllegalStateException("no backup files")
                val totalBytes = files.sumOf { it.length() }.coerceAtLeast(1)
                var copied = 0L
                files.forEachIndexed { i, file ->
                    setStatus(getString(R.string.backup_copying, file.name, i + 1, files.size))
                    writeToTree(tree, file) { done ->
                        val pct = ((copied + done) * 100 / totalBytes).toInt()
                        progressBar?.show(
                            getString(R.string.backup_copying, file.name, i + 1, files.size) +
                                " " + pct + "%", 70 + pct * 30 / 100)
                    }
                    copied += file.length()
                }
                ok = true
                getString(R.string.backup_done, files.size)
            } catch (e: Exception) {
                getString(R.string.backup_failed, e.message ?: e.javaClass.simpleName)
            } finally {
                runCatching { if (tmp.exists()) AndroidSys.deleteTree(tmp) }
            }
            progressBar?.finish(ok, message)
            finishJob(message)
        }
    }

    private fun runRestore(tree: Uri) {
        setBusy(true)
        progressBar?.show(getString(R.string.restore_guest), null)
        thread(name = "guest-restore") {
            val tmp = File(cacheDir, "restore-${guest.id}")
            var ok = false
            val message = try {
                if (tmp.exists()) AndroidSys.deleteTree(tmp)
                tmp.mkdirs()
                val images = readFromTree(tree, tmp)
                if (images == 0) throw IllegalStateException(
                    getString(R.string.restore_no_images))
                GuestBackup.restore(guest.paths, AndroidSys, tmp) { label ->
                    setStatus(getString(R.string.restore_progress, label))
                    progressBar?.show(getString(R.string.restore_progress, label), null)
                }
                ok = true
                getString(R.string.restore_done)
            } catch (e: Exception) {
                getString(R.string.restore_failed, e.message ?: e.javaClass.simpleName)
            } finally {
                runCatching { if (tmp.exists()) AndroidSys.deleteTree(tmp) }
            }
            progressBar?.finish(ok, message)
            finishJob(message)
        }
    }

    /** 把一般檔案寫進 SAF 目錄；同名舊檔先刪，避免產生「(1)」副本。 */
    private fun writeToTree(tree: Uri, file: File, onBytes: (Long) -> Unit = {}) {
        val parent = DocumentsContract.buildDocumentUriUsingTree(
            tree, DocumentsContract.getTreeDocumentId(tree))
        for ((docId, name) in children(tree)) {
            if (name == file.name) {
                DocumentsContract.deleteDocument(
                    contentResolver,
                    DocumentsContract.buildDocumentUriUsingTree(tree, docId))
            }
        }
        val doc = DocumentsContract.createDocument(
            contentResolver, parent, "application/octet-stream", file.name)
            ?: throw IllegalStateException("cannot create ${file.name}")
        contentResolver.openOutputStream(doc)?.use { out ->
            file.inputStream().use { input ->
                val buf = ByteArray(1 shl 20)
                var done = 0L
                while (true) {
                    val n = input.read(buf)
                    if (n < 0) break
                    out.write(buf, 0, n)
                    done += n
                    onBytes(done)
                }
            }
        } ?: throw IllegalStateException("cannot open ${file.name}")
    }

    /** 把 SAF 目錄裡的 *.img 搬到一般目錄供核心還原，回傳檔案數。 */
    private fun readFromTree(tree: Uri, dest: File): Int {
        var count = 0
        for ((docId, name) in children(tree)) {
            if (!name.endsWith(".img")) continue
            setStatus(getString(R.string.restore_copying, name))
            val doc = DocumentsContract.buildDocumentUriUsingTree(tree, docId)
            val total = contentResolver.query(doc,
                arrayOf(android.provider.OpenableColumns.SIZE), null, null, null)
                ?.use { if (it.moveToFirst() && !it.isNull(0)) it.getLong(0) else -1L } ?: -1L
            contentResolver.openInputStream(doc)?.use { input ->
                File(dest, name).outputStream().use { out ->
                    val buf = ByteArray(1 shl 20)
                    var done = 0L
                    var lastPct = -1
                    while (true) {
                        val n = input.read(buf)
                        if (n < 0) break
                        out.write(buf, 0, n)
                        done += n
                        if (total > 0) {
                            val pct = (done * 100 / total).toInt()
                            if (pct != lastPct) {
                                lastPct = pct
                                progressBar?.show(
                                    getString(R.string.restore_copying, name) + " " + pct + "%",
                                    pct * 50 / 100)
                            }
                        }
                    }
                }
            } ?: throw IllegalStateException("cannot open $name")
            count++
        }
        return count
    }

    private fun children(tree: Uri): List<Pair<String, String>> {
        val uri = DocumentsContract.buildChildDocumentsUriUsingTree(
            tree, DocumentsContract.getTreeDocumentId(tree))
        val out = ArrayList<Pair<String, String>>()
        contentResolver.query(
            uri,
            arrayOf(
                DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME),
            null, null, null)?.use { c ->
            while (c.moveToNext()) out.add(c.getString(0) to c.getString(1))
        }
        return out
    }

    private fun setBusy(on: Boolean) {
        busy = on
        runOnUiThread { refreshEnabled() }
    }

    private fun setStatus(text: String) = runOnUiThread { status.text = text }

    private fun finishJob(message: String) {
        runOnUiThread {
            busy = false
            status.text = message
            Toast.makeText(this, message, Toast.LENGTH_LONG).show()
            refreshEnabled()
            status.text = message
        }
    }

    private fun note(res: Int) = TextView(this).apply {
        setText(res)
        textSize = 13f
        alpha = 0.7f
    }

    private fun row(top: Int) =
        LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT).apply { topMargin = dp(top) }

    override fun onOptionsItemSelected(item: MenuItem): Boolean {
        if (item.itemId != android.R.id.home) return super.onOptionsItemSelected(item)
        finish()
        return true
    }

    private fun dp(v: Int) = (v * resources.displayMetrics.density).toInt()

    companion object {
        const val EXTRA_GUEST = "guest"
        private const val REQUEST_BACKUP = 1
        private const val REQUEST_RESTORE = 2
        private const val REQUEST_RECOVERY = 3
        private const val REQUEST_IOS_BACKUP = 4
        private const val REQUEST_IOS_RESTORE = 5
        private const val REQUEST_IOS_IPSW = 6
    }
}
