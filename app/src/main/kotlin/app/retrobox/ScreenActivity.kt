package app.retrobox

import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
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
import android.widget.TextView
import android.widget.Toast
import app.retrobox.core.InputEvents

/** 一套系統的螢幕與實體按鍵列。離開這個畫面客體仍在背景執行。 */
class ScreenActivity : Activity() {
    private var asking: HostLink? = null
    private lateinit var guest: Guest
    private var switchKey: View? = null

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

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val id = intent.getStringExtra(EXTRA_ID) ?: Guests.active().firstOrNull()?.id
        guest = Guests.get(this, id ?: "g")
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(Color.BLACK)
        }
        root.addView(GuestView(this, guest), LinearLayout.LayoutParams(MATCH_PARENT, 0, 1f))
        root.addView(keyBar(), LinearLayout.LayoutParams(MATCH_PARENT, dp(52)))
        setContentView(root)
    }

    /** singleTop：從通知或清單要看另一套系統時換過去。 */
    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        val id = intent.getStringExtra(EXTRA_ID) ?: return
        if (id != guest.id) show(id)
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
        Guests.addListener(onGuestChange)
        onGuestChange()
    }

    override fun onStop() {
        Guests.removeListener(onGuestChange)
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

    private fun keyBar(): LinearLayout {
        val bar = LinearLayout(this).apply { gravity = Gravity.CENTER }
        fun button(label: String, description: Int, touch: (MotionEvent) -> Unit): View {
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
        fun key(label: String, description: Int, code: Int) = button(label, description) { e ->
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
        switchKey = button("⇄", R.string.key_switch) { if (it.actionMasked == MotionEvent.ACTION_UP) showNext() }
        button("⋮", R.string.key_host_menu) { if (it.actionMasked == MotionEvent.ACTION_UP) showHostMenu() }
        button("✕", R.string.key_leave) { if (it.actionMasked == MotionEvent.ACTION_UP) finish() }
        bar.layoutParams = LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT)
        return bar
    }


    /** 下巴列 ✕ 旁邊 ⋮ 的宿主選單（照 App 現有深色對話框形狀）：
     *  簡訊模擬、切換系統。✕ 本身維持離開畫面。 */
    private fun showHostMenu() {
        val items = arrayOf(
            getString(R.string.host_menu_sms),
            getString(R.string.key_switch),
        )
        AlertDialog.Builder(this)
            .setTitle(R.string.host_menu_title)
            .setItems(items) { _, which ->
                when (which) {
                    0 -> showSmsDialog()
                    1 -> showNext()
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

    /** 系統的返回手勢／返回鍵轉給客體。 */
    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean = forwardKey(keyCode, event, true)
        || super.onKeyDown(keyCode, event)

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean = forwardKey(keyCode, event, false)
        || super.onKeyUp(keyCode, event)

    private fun forwardKey(keyCode: Int, event: KeyEvent, down: Boolean): Boolean {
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
        const val EXTRA_ID = "guest"
        private const val REQUEST_BLUETOOTH = 1
    }
}
