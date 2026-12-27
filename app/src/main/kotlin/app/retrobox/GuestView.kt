package app.retrobox

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import app.retrobox.core.FrameSource
import app.retrobox.core.InputEvents
import app.retrobox.core.Recovery
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder

/** 把客體 framebuffer 等比例畫到螢幕上，並把觸控轉給客體。 */
class GuestView(context: Context, private val guest: Guest) : SurfaceView(context), SurfaceHolder.Callback {
    private val info = guest.info

    // fb 尺寸不是固定的：recovery 路用 TWRP 主題原生解析度
    // （GuestRunner 同一支 Recovery.themeResolution，scale=1.0
    // 不走 minui 圖片縮放），系統路用客體解析度。同一畫面可能
    // 跨兩輪開機（reboot 進 recovery），所以尺寸跟著 generation
    // 在 Renderer 裡重算，觸控映射讀同一組值。
    @Volatile
    private var guestW = info?.width ?: 480
    @Volatile
    private var guestH = info?.height ?: 800
    private var renderer: Renderer? = null

    @Volatile
    private var area = RectF()
    @Volatile
    private var surfaceW = 0
    @Volatile
    private var surfaceH = 0
    private var wakeGesture = false

    private fun updateArea() {
        val width = surfaceW
        val height = surfaceH
        if (width <= 0 || height <= 0) return
        val scale = minOf(width.toFloat() / guestW, height.toFloat() / guestH)
        val w = guestW * scale
        val h = guestH * scale
        area = RectF((width - w) / 2, (height - h) / 2, (width + w) / 2, (height + h) / 2)
    }

    init {
        holder.addCallback(this)
        isFocusable = true
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        renderer = Renderer(holder).also { it.start() }
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        surfaceW = width
        surfaceH = height
        updateArea()
        renderer?.dirty = true
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        renderer?.let {
            it.quit = true
            it.join()
        }
        renderer = null
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        val r = area
        val action = event.actionMasked
        // 1.1 觸控分流：DOWN 一行入 run/input.log（diag 打包），
        // 跟 GuestRunner 的 host send 行、引擎 input-engine.log
        // 對照。area 空（直接 return）、screenOn 誤判關閉走
        // wakeGesture 吞觸控、sdk 讀錯送 MT 幀，這行都看得出；
        // 只有 DOWN 記，MOVE 不洗誌。
        if (action == MotionEvent.ACTION_DOWN &&
            (guest.info?.sdk ?: 99) <= 4 && !guest.recoveryMode
        ) {
            runCatching {
                File(guest.paths.run, "input.log").appendText(
                    "${System.currentTimeMillis()} view DOWN x=${event.x.toInt()} " +
                        "y=${event.y.toInt()} area=$r guest=${guestW}x$guestH " +
                        "sdk=${guest.info?.sdk} screenOn=${guest.screenOn}\n"
                )
            }
        }
        if (r.isEmpty) return false
        // 客體螢幕關著時，點一下用電源鍵喚醒。2.3 的 qwerty.kl 裡 MENU 是
        // WAKE_DROPPED 本來也行，但 4.4 載的是 Generic.kl，MENU 沒有 WAKE
        // 旗標、點了不醒；POWER 在兩份配置裡都是 WAKE，短按只喚醒進鎖屏，
        // 不會再關回去。下巴那顆電源鍵送的也是同一個 KEY_POWER。
        if (action == MotionEvent.ACTION_DOWN) wakeGesture = !guest.screenOn
        if (wakeGesture) {
            if (action == MotionEvent.ACTION_UP) {
                guest.sendInput(InputEvents.key(InputEvents.KEY_POWER, true, System.nanoTime(), guest.inputEventBytes))
                guest.sendInput(InputEvents.key(InputEvents.KEY_POWER, false, System.nanoTime(), guest.inputEventBytes))
            }
            return true
        }
        val pointers = ArrayList<InputEvents.Pointer>()
        if (action != MotionEvent.ACTION_UP && action != MotionEvent.ACTION_CANCEL) {
            for (i in 0 until event.pointerCount) {
                if (action == MotionEvent.ACTION_POINTER_UP && i == event.actionIndex) continue
                val x = ((event.getX(i) - r.left) * guestW / r.width()).toInt().coerceIn(0, guestW - 1)
                val y = ((event.getY(i) - r.top) * guestH / r.height()).toInt().coerceIn(0, guestH - 1)
                pointers.add(InputEvents.Pointer(event.getPointerId(i), x, y))
            }
        }
        // sdk 每次觸控即時讀，不用建構時快取的 info：引擎端宣告
        // （GuestRunner 以開機當下 info.sdk 切 GUEST_INPUT_ST）與
        // 這裡送的事件形狀必須一致，快取若是匯入前／換客體前的
        // 舊值（或 null→99），1.1 就會收到 MT 幀——ABS_MT_* 被
        // 那代 KeyInputQueue 全忽略、只剩 BTN_TOUCH 在 (0,0)
        // 生成 DOWN/UP，畫面看起來就是觸控全死（20261227-1156）。
        // 1.1 RawEvent 閘門（diag 20261227-1855：幀/keylayout/螢幕
        // SF 狀態都排除，剩 PMS preprocessEvent——PMS 認螢幕關著時
        // 非 WAKE 事件整批丟，觸控永遠不是 WAKE）。sdk<=4 每次
        // DOWN 先送一支 WAKE 假鍵（143，keylayout WAKEUP WAKE）
        // 把 PMS 喚醒，緊接的觸控幀才過得了 preprocess。
        if (action == MotionEvent.ACTION_DOWN &&
            (guest.info?.sdk ?: 99) <= 4 && !guest.recoveryMode
        ) {
            guest.sendInput(InputEvents.key(InputEvents.KEY_WAKEUP, true, System.nanoTime(), guest.inputEventBytes))
            guest.sendInput(InputEvents.key(InputEvents.KEY_WAKEUP, false, System.nanoTime(), guest.inputEventBytes))
        }
        guest.sendInput(InputEvents.touchFrame(pointers, System.nanoTime(), guest.inputEventBytes,
            singleTouch = (guest.info?.sdk ?: 99) <= 4 && !guest.recoveryMode))
        return true
    }

    private inner class Renderer(private val surface: SurfaceHolder) : Thread("guest-render") {
        @Volatile
        var quit = false

        @Volatile
        var dirty = true

        private var bitmap = Bitmap.createBitmap(guestW, guestH, Bitmap.Config.RGB_565)
        private var pixels = ByteBuffer.allocateDirect(guestW * guestH * 2).order(ByteOrder.nativeOrder())
        private val paint = Paint(Paint.FILTER_BITMAP_FLAG)
        private val text = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.LTGRAY
            textAlign = Paint.Align.CENTER
            textSize = 16 * resources.displayMetrics.scaledDensity
        }

        override fun run() {
            var source: FrameSource? = null
            var generation = -1
            var haveFrame = false
            var lastState = guest.state
            var lastScreenOn = true
            try {
                while (!quit) {
                    val state = guest.state
                    val screenOn = guest.screenOn
                    if (state != lastState || screenOn != lastScreenOn) {
                        lastState = state
                        lastScreenOn = screenOn
                        dirty = true
                    }
                    if (state == Guest.State.RUNNING && guest.generation != generation) {
                        source?.close()
                        val paths = guest.paths
                        // 與 GuestRunner.fbSize 同一份判準：recovery 用
                        // 主題原生解析度、系統用客體解析度。
                        val size = if (guest.recoveryMode)
                            Recovery.themeResolution(paths)
                                ?: ((info?.width ?: 480) to (info?.height ?: 800))
                        else (info?.width ?: 480) to (info?.height ?: 800)
                        guestW = size.first
                        guestH = size.second
                        updateArea()
                        // TWRP minui 只在 32bpp 真機證明能活（AE 形狀）；系統路維持 565。
                        val bpp = if (guest.recoveryMode) 4 else 2
                        bitmap = Bitmap.createBitmap(guestW, guestH,
                            if (bpp == 4) Bitmap.Config.ARGB_8888 else Bitmap.Config.RGB_565)
                        pixels = ByteBuffer.allocateDirect(guestW * guestH * bpp).order(ByteOrder.nativeOrder())
                        source = FrameSource(paths.framebuffer, paths.flip, guestW, guestH, bpp)
                        generation = guest.generation
                        haveFrame = false
                    }
                    var draw = dirty
                    dirty = false
                    if (state == Guest.State.RUNNING && source != null && source.poll(pixels, force = draw)) {
                        bitmap.copyPixelsFromBuffer(pixels)
                        haveFrame = true
                        draw = true
                    }
                    if (draw) render(haveFrame && state == Guest.State.RUNNING, screenOn)
                    sleep(16)
                }
            } finally {
                source?.close()
            }
        }

        private fun render(frame: Boolean, screenOn: Boolean) {
            // SurfaceHolder.lockHardwareCanvas() 要 API 26；Surface 的版本 API 23 就有。
            val canvas: Canvas = surface.surface.lockHardwareCanvas() ?: return
            try {
                canvas.drawColor(Color.BLACK)
                if (frame && screenOn) {
                    canvas.drawBitmap(bitmap, null, area, paint)
                } else {
                    val message = context.getString(
                        when {
                            guest.state == Guest.State.STOPPED -> R.string.not_running
                            !screenOn -> R.string.screen_off
                            else -> R.string.booting
                        }
                    )
                    var y = canvas.height / 2f
                    for (line in message.split('\n')) {
                        canvas.drawText(line, canvas.width / 2f, y, text)
                        y += text.fontSpacing
                    }
                }
            } finally {
                surface.surface.unlockCanvasAndPost(canvas)
            }
        }
    }
}
