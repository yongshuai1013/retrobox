package app.retrobox

import android.app.Activity
import android.os.Bundle
import android.view.MenuItem
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.ViewGroup.LayoutParams.WRAP_CONTENT
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Switch
import android.widget.TextView

/** 每套客體各自的設定（從系統清單的「更多」→「客體設定」進入）。 */
class GuestSettingsActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setTitle(R.string.guest_settings)
        actionBar?.setDisplayHomeAsUpEnabled(true)
        val id = intent.getStringExtra(EXTRA_GUEST) ?: run { finish(); return }
        val guest = Guests.get(this, id)
        val column = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            val p = dp(20)
            setPadding(p, p, p, p)
            isFocusableInTouchMode = true
        }
        column.addView(
            Switch(this).apply {
                setText(R.string.native_mode)
                textSize = 16f
                isChecked = Guests.nativeMode(guest)
                setOnCheckedChangeListener { _, on -> Guests.setNativeMode(guest, on) }
            },
            LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT),
        )
        column.addView(
            TextView(this).apply {
                setText(R.string.native_mode_note)
                textSize = 13f
                alpha = 0.7f
            },
            LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT).apply { topMargin = dp(4) },
        )
        setContentView(ScrollView(this).apply { addView(column, MATCH_PARENT, WRAP_CONTENT) })
    }

    override fun onOptionsItemSelected(item: MenuItem): Boolean {
        if (item.itemId != android.R.id.home) return super.onOptionsItemSelected(item)
        finish()
        return true
    }

    private fun dp(v: Int) = (v * resources.displayMetrics.density).toInt()

    companion object {
        const val EXTRA_GUEST = "guest"
    }
}
