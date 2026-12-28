package app.retrobox

import android.content.Context
import android.content.res.ColorStateList
import android.graphics.Color
import android.view.Gravity
import android.view.View
import android.view.ViewGroup.LayoutParams.MATCH_PARENT
import android.view.ViewGroup.LayoutParams.WRAP_CONTENT
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.TextView

/**
 * 全 App 統一的安裝／匯入進度條（永帥定形狀）：狀態文字一列，
 * 底下淺藍細線貼著操作列，進度走線長。Android 客體、iOS 客體、
 * 系統清單匯入、客體設定備份還原共用同一支，不各做各的。
 *
 * [show] 的 pct 有真總量才給（複製位元組、原生階段 fraction）；
 * 不知總量的階段（pm install、原生解包）給 null 走不定進度，
 * 狀態文字講清已處理量／已等秒數，不假造百分比。
 * 完成線直接消失；失敗線轉紅留著講原因，8 秒後自己收。
 * 所有方法可從背景執行緒呼叫。
 */
class InstallProgressBar(context: Context) : LinearLayout(context) {
    private val status = TextView(context).apply {
        setTextColor(Color.LTGRAY)
        textSize = 12f
        maxLines = 1
    }
    private val cancel = TextView(context).apply {
        text = "✕"
        textSize = 14f
        setTextColor(Color.LTGRAY)
        gravity = Gravity.CENTER
        contentDescription = context.getString(android.R.string.cancel)
        setPadding(dp(10), dp(2), dp(4), dp(2))
        visibility = View.GONE
    }
    private val bar = ProgressBar(context, null, android.R.attr.progressBarStyleHorizontal).apply {
        max = 100
        progressTintList = LIGHT_BLUE
        indeterminateTintList = LIGHT_BLUE
        progressBackgroundTintList = ColorStateList.valueOf(Color.rgb(40, 40, 40))
    }
    @Volatile private var generation = 0
    @Volatile var showing = false
        private set
    private var onCancel: (() -> Unit)? = null

    init {
        orientation = VERTICAL
        visibility = View.GONE
        val row = LinearLayout(context).apply {
            orientation = HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(12), dp(2), dp(12), dp(2))
        }
        row.addView(status, LayoutParams(0, WRAP_CONTENT, 1f))
        row.addView(cancel, LayoutParams(WRAP_CONTENT, WRAP_CONTENT))
        addView(row, LayoutParams(MATCH_PARENT, WRAP_CONTENT))
        addView(bar, LayoutParams(MATCH_PARENT, dp(3)))
        cancel.setOnClickListener { onCancel?.invoke() }
    }

    @JvmOverloads
    fun show(text: String, pct: Int?, cancellable: Boolean = false,
             onCancel: Runnable? = null) {
        val gen = ++generation
        showing = true
        post {
            if (gen != generation) return@post
            visibility = View.VISIBLE
            status.text = text
            bar.progressTintList = LIGHT_BLUE
            bar.indeterminateTintList = LIGHT_BLUE
            if (pct == null) {
                bar.isIndeterminate = true
            } else {
                bar.isIndeterminate = false
                bar.progress = pct.coerceIn(0, 100)
            }
            this.onCancel = onCancel?.let { r -> { r.run() } }
            cancel.visibility = if (cancellable) View.VISIBLE else View.GONE
        }
    }

    /** 成功直接收線；失敗轉紅留訊息，8 秒後收（期間有新進度就不收）。 */
    fun finish(ok: Boolean, message: String) {
        val gen = ++generation
        showing = false
        post {
            if (gen != generation) return@post
            if (ok) {
                visibility = View.GONE
            } else {
                visibility = View.VISIBLE
                status.text = message
                bar.isIndeterminate = false
                bar.progress = 100
                bar.progressTintList = RED
                cancel.visibility = View.GONE
                postDelayed({ if (gen == generation && !showing) visibility = View.GONE }, 8000)
            }
        }
    }

    fun hide() {
        generation++
        showing = false
        post { visibility = View.GONE }
    }

    private fun dp(v: Int) = (v * resources.displayMetrics.density).toInt()

    companion object {
        private val LIGHT_BLUE = ColorStateList.valueOf(Color.rgb(100, 181, 246))
        private val RED = ColorStateList.valueOf(Color.rgb(229, 115, 115))
    }
}
