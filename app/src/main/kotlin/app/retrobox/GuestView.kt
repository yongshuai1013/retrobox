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
import java.nio.ByteBuffer
import java.nio.ByteOrder

/** 把客體 framebuffer 等比例畫到螢幕上，並把觸控轉給客體。 */
class GuestView(context: Context, private val guest: Guest) : SurfaceView(context), SurfaceHolder.Callback {
    private val info = guest.info
    private val evBytes = if (info?.is64Bit == true) 24 else 16
    private val guestW = info?.width ?: 480
    private val guestH = info?.height ?: 800
    private var renderer: Renderer? = null

    @Volatile
    private var area = RectF()
    private var wakeGesture = false

    init {
        holder.addCallback(this)
        isFocusable = true
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        renderer = Renderer(holder).also { it.start() }
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        val scale = minOf(width.toFloat() / guestW, height.toFloat() / guestH)
        val w = guestW * scale
        val h = guestH * scale
        area = RectF((width - w) / 2, (height - h) / 2, (width + w) / 2, (height + h) / 2)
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
        if (r.isEmpty) return false
        val action = event.actionMasked
        // 客體螢幕關著時，點一下用 MENU 喚醒（鍵盤配置是 WAKE_DROPPED：只喚醒，不觸發動作）。
        if (action == MotionEvent.ACTION_DOWN) wakeGesture = !guest.screenOn
        if (wakeGesture) {
            if (action == MotionEvent.ACTION_UP) {
                guest.sendInput(InputEvents.key(InputEvents.KEY_MENU, true, System.nanoTime(), evBytes))
                guest.sendInput(InputEvents.key(InputEvents.KEY_MENU, false, System.nanoTime(), evBytes))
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
        guest.sendInput(InputEvents.touchFrame(pointers, System.nanoTime(), evBytes))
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
