package app.retrobox.core

import java.io.Closeable
import java.io.File
import java.io.RandomAccessFile

/**
 * 客體螢幕開關。
 *
 * Android 2.3 關螢幕時 SurfaceFlinger 會停止繪製，要等核心的
 * /sys/power/wait_for_fb_sleep、wait_for_fb_wake（讀取阻塞到事件發生）通知
 * 才會恢復。宿主沒有這兩個核心介面，所以用具名管道模擬（binderd --fifo 建立），
 * 依客體事件日誌的 power_screen_state 寫入。沒有這段，螢幕第一次關掉後就永遠全黑。
 *
 * 狀態追蹤本身全版本都要（宿主覆蓋層顯示「螢幕已關閉」、點一下喚醒靠它）：
 * 4.2 起 [fifo] 為 false（libsuspend 同步讀 wake、管道會卡開機，節點交給
 * 引擎假代答），但 events 日誌照讀，螢幕開關照樣追蹤。之前追蹤綁在
 * screen-wait 上，4.4 按電源關屏後宿主不知道、畫面全黑也點不醒。
 */
class ScreenPower(
    private val tree: File,
    private val fifo: Boolean = true,
    /** 1.1 以前 SF 用改名前的 /sys/android_power/wait_for_fb_*。 */
    private val legacy: Boolean = false,
    /** 量測入誌檔（run/input.log，diag 打包）；null 不寫。 */
    private val logFile: File? = null,
) : Closeable {
    private val events = File(tree, "dev/log/events")
    private var sleep: RandomAccessFile? = null
    private var wake: RandomAccessFile? = null
    private var legacySleep: RandomAccessFile? = null
    private var legacyWake: RandomAccessFile? = null

    // 從目前長度讀起：上一場結束時留下的 power_screen_state 不算這一場的。
    private var pos = events.length()
    // 1.1（legacy）SF 開 wait_for_fb_wake 期望核心語意：螢幕醒著時
    // read 立刻回 "awake"。fifo 初始是空的、delivered 又預設已送達，
    // 宿主永遠不寫 wake，客體那端就一直等在「還沒醒」——PMS/
    // preprocessEvent 認為螢幕關著，觸控與下巴鍵整批丟（diag
    // 20261227-1626：宿主送、引擎轉、EventHub 讀走，SetupWizard
    // 無分發；device id 0x10000 對 KeyInputQueue id=0 是該代
    // publicID 映射，1.6 同形狀觸控活，id 不是死因）。legacy
    // 初始 delivered=false，第一次 poll 就把 wake 寫進去同步
    // 「螢幕開著」；非 legacy 維持原形狀（2.3 SF 先讀 sleep，
    // 預寫 wake 會讓關屏後立刻誤醒）。
    private var delivered = !legacy
    // 1.1 wake 重寫（diag 20261227-1723：wake 只在 bootcomplete 前
    // 寫一次、客體 power_screen_state 全場 0 筆，分發仍全死）。
    // 第一次寫可能在 PMS/SF 還沒 ready 時被吃掉；legacy 且還沒
    // 看到客體事件前，每 2 秒重寫 wake、上限 120 秒。看到事件
    // （不論 on/off）就停，之後照狀態變化寫，不灌爆 fifo。
    private val startedAt = System.currentTimeMillis()
    private var lastLegacyWrite = 0L
    private var guestStateSeen = false
    private var lastGuestState: Boolean? = null

    @Volatile
    var on = true
        private set

    /** binderd 建好管道後呼叫。以讀寫方式開啟永遠不會阻塞，資料也不會遺失。 */
    fun open() {
        if (!fifo) return
        sleep = RandomAccessFile(File(tree, SLEEP), "rw")
        wake = RandomAccessFile(File(tree, WAKE), "rw")
        if (legacy) {
            legacySleep = RandomAccessFile(File(tree, LEGACY_SLEEP), "rw")
            legacyWake = RandomAccessFile(File(tree, LEGACY_WAKE), "rw")
        }
    }

    /** 讀新的事件並在狀態改變時通知 SurfaceFlinger。 */
    fun poll() {
        val len = events.length()
        if (len < pos) pos = 0 // 紀錄被清空過
        if (len > pos) {
            val start = maxOf(0L, pos - (RECORD - 1))
            val data = ByteArray((len - start).toInt())
            RandomAccessFile(events, "r").use {
                it.seek(start)
                it.readFully(data)
            }
            lastState(data)?.let {
                // 首筆與變化都入誌：舊寫法只在 it != on 時記，客體
                // 首筆回 on=true（與宿主預設相同）就被吞，diag 看起來
                // 像鉤子沒掛上（20261227-1723 全場 0 筆）。
                if (lastGuestState != it) log("power_screen_state on=$it")
                lastGuestState = it
                guestStateSeen = true
                // AE-Plus 形狀：legacy（sdk<=4）螢幕永不睡。
                // wait_for_fb_wake 恆 awake、sleep 永不送，客體
                // PMS 不會因認螢幕關著整批丟觸控/下巴鍵。客體
                // 回報 off 只入誌，宿主狀態維持 on。
                on = if (legacy) true else it
            }
            pos = len
        }
        val now = System.currentTimeMillis()
        // legacy 永不睡：wake 每 2 秒重寫全場（AE wait_for_fb_wake
        // 普通檔 awake 立刻回的等價形狀），SF 每次讀都立刻醒。
        val legacyRewrite = legacy && fifo && on &&
            now - lastLegacyWrite >= 2_000
        if (on != delivered || legacyRewrite) {
            (if (on) wake else sleep)?.write('0'.code)
            (if (on) legacyWake else legacySleep)?.write('0'.code)
            // 1.1 量測（diag 20261227-1656：wake 修法後仍全死，
            // diag 看不到 wake 有沒有寫、客體螢幕狀態是 on 還是
            // off）：寫入與客體事件都入誌，下一場直接判。
            log("write ${if (on) "wake" else "sleep"} legacy=$legacy fifo=$fifo" +
                if (legacyRewrite && on == delivered) " rewrite" else "")
            delivered = on
            if (legacy) lastLegacyWrite = now
        }
    }

    private fun log(msg: String) {
        val f = logFile ?: return
        runCatching { f.appendText("screen ${System.currentTimeMillis()} $msg\n") }
    }

    override fun close() {
        sleep?.close()
        wake?.close()
        legacySleep?.close()
        legacyWake?.close()
    }

    companion object {
        const val SLEEP = "sys/power/wait_for_fb_sleep"
        const val WAKE = "sys/power/wait_for_fb_wake"
        // 1.1 SF 先 access() 探測舊路徑、不存在就放棄，引擎的 open
        // 別名永遠觸發不到（diag 20261227-1318 queue=0 客體讀了
        // 觸控卻不反應、Couldn't open 還在）。真 fifo 種進樹，
        // access/stat/open 全通，形狀與 sys/power 同一套。
        const val LEGACY_SLEEP = "sys/android_power/wait_for_fb_sleep"
        const val LEGACY_WAKE = "sys/android_power/wait_for_fb_wake"
        private const val RECORD = 11

        /** events 紀錄：標籤 2728（小端）、清單 4 項、第一項是 int：1 開、0 關。 */
        fun lastState(data: ByteArray): Boolean? {
            val head = byteArrayOf(0xa8.toByte(), 0x0a, 0, 0, 3, 4, 0)
            for (i in data.size - RECORD downTo 0) {
                if (head.indices.all { data[i + it] == head[it] }) return data[i + head.size] != 0.toByte()
            }
            return null
        }
    }
}
