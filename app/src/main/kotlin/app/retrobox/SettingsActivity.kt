package app.retrobox

import android.app.Activity
import android.graphics.Typeface
import android.os.Bundle
import android.view.MenuItem
import android.view.View
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.ViewGroup.LayoutParams.WRAP_CONTENT
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Switch
import android.widget.TextView

/** 主畫面右上角選單的「設定」。全部系統共用。 */
class SettingsActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setTitle(R.string.settings)
        actionBar?.setDisplayHomeAsUpEnabled(true)
        val column = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            val p = dp(20)
            setPadding(p, p, p, p)
            isFocusableInTouchMode = true // 否則可選取的說明文字會搶走焦點，畫面自己捲下去
        }
        fun <T : View> add(view: T, top: Int): T {
            column.addView(view, LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT).apply { topMargin = dp(top) })
            return view
        }
        fun note(text: Int, top: Int = 4) = add(TextView(this).apply {
            setText(text)
            alpha = 0.6f
            textSize = 13f
        }, top)
        fun toggle(label: Int, description: Int, checked: Boolean, top: Int, change: (Boolean) -> Unit) {
            add(Switch(this).apply {
                setText(label)
                textSize = 16f
                isChecked = checked
                setOnCheckedChangeListener { _, on -> change(on) }
            }, top)
            note(description)
        }
        fun section(label: Int) = add(TextView(this).apply {
            setText(label)
            textSize = 16f
            setTypeface(typeface, Typeface.BOLD)
        }, 32)

        toggle(R.string.allow_network, R.string.network_note, Guests.networkAllowed(this), 0) {
            Guests.setNetworkAllowed(this, it)
        }
        toggle(R.string.gpu, R.string.gpu_note, Guests.gpuEnabled(this), 24) { Guests.setGpuEnabled(this, it) }
        toggle(R.string.verbose_logging, R.string.verbose_note, Guests.verboseLogging(this), 24) {
            Guests.setVerboseLogging(this, it)
        }
        section(R.string.section_background)
        add(TextView(this).apply {
            setText(R.string.phantom_note)
            setTextIsSelectable(true)
            textSize = 13f
        }, 8)
        section(R.string.section_about)
        note(R.string.about_note, 8)
        setContentView(ScrollView(this).apply { addView(column, MATCH_PARENT, WRAP_CONTENT) })
    }

    override fun onOptionsItemSelected(item: MenuItem): Boolean {
        if (item.itemId != android.R.id.home) return super.onOptionsItemSelected(item)
        finish()
        return true
    }

    private fun dp(v: Int) = (v * resources.displayMetrics.density).toInt()
}
