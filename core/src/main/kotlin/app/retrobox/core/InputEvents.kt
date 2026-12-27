package app.retrobox.core

/**
 * Linux input_event 的佈局依客體位元數不同：32 位元是 i32 秒、i32 微秒、
 * u16 型別、u16 代碼、i32 值（共 16 位元組）；64 位元（arm64）時間是兩個
 * i64（共 24 位元組）。[eventBytes] 必須照韌體 ABI 給（見 FirmwareInfo.is64Bit），
 * 引擎的輸入幫手（guest_input_pump）只認得整筆事件，會原樣轉給客體。
 * 觸控用多點協定 A（Android 2.3 的 InputReader 支援；8.0 也還吃）。
 */
object InputEvents {
    const val KEY_BACK = 158
    const val KEY_HOME = 102
    const val KEY_MENU = 139
    const val KEY_SEARCH = 217
    const val KEY_VOLUMEDOWN = 114
    const val KEY_VOLUMEUP = 115
    const val KEY_POWER = 116

    private const val EV_SYN = 0
    private const val EV_KEY = 1
    private const val EV_ABS = 3
    private const val SYN_REPORT = 0
    private const val SYN_MT_REPORT = 2
    private const val BTN_TOUCH = 0x14a
    private const val ABS_MT_TOUCH_MAJOR = 0x30
    private const val ABS_MT_POSITION_X = 0x35
    private const val ABS_MT_POSITION_Y = 0x36
    private const val ABS_MT_TRACKING_ID = 0x39
    private const val ABS_MT_PRESSURE = 0x3a
    private const val ABS_X = 0x00
    private const val ABS_Y = 0x01
    private const val ABS_PRESSURE = 0x18
    private const val ABS_TOOL_WIDTH = 0x1c

    data class Pointer(val id: Int, val x: Int, val y: Int)

    /** 單指模式最後座標：放開幀要帶它，UP 才落在按下的位置。 */
    @Volatile private var lastSingle: Pointer? = null
    /** BTN_TOUCH 只在變化時送（AE-Plus 形狀）。 */
    @Volatile private var lastBtn = false
    /** api<=4 限 30Hz（AE-Plus 第五格）：Cupcake/Donut EventHub
     *  只接受單指 ABS_X/Y/PRESSURE 64、放開 pressure 0、30Hz。 */
    @Volatile private var lastSingleNanos = 0L

    /**
     * 目前所有按著的手指；空清單代表全部放開。[timeNanos] 為單調時鐘。
     * [singleTouch] 給 Android 1.6 以前（sdk<=4）：那代 EventHub 不認
     * ABS_MT_*，裝置會被判成鍵盤（classes=0x1），觸控全死（1.1 diag
     * 20261227-1128）。單指形狀 ABS_X/ABS_Y+BTN_TOUCH，引擎端靠
     * GUEST_INPUT_ST=1 宣告同一形狀，兩邊必須一起切。
     */
    fun touchFrame(pointers: List<Pointer>, timeNanos: Long, eventBytes: Int = 16,
                   singleTouch: Boolean = false): ByteArray {
        val ev = ArrayList<Triple<Int, Int, Int>>()
        if (singleTouch) {
            // 照 1.x 真驅動（G1 Synaptics RMI）的完整形狀：每幀都報
            // ABS_PRESSURE 與 ABS_TOOL_WIDTH，放開時兩者歸零。舊版放開
            // 只送 BTN_TOUCH=0、pressure 留在 50：cupcake 的
            // KeyInputQueue 靠 BTN_TOUCH 判 down/up 不受影響，但
            // 1.1（sdk2）若 down 狀態另看 pressure，UP 就永遠不生成、
            // 按鈕 click 不成立（20261227-1156 diag：classes=0x3、
            // X/Y/Pressure 軸齊、Size unknown、觸控無反應）。
            // TOOL_WIDTH 引擎端 ST 宣告同步補上（guest_input.c，
            // 範圍 0..15 照 Synaptics w），Size 不再 unknown。
            // 1.1 KeyInputQueue 幀形狀（diag 20261227-1440：宿主有送、
            // 引擎有轉、客體有讀但不分發）：BTN_TOUCH 先行宣告 down/up，
            // 放開幀帶最後座標（舊版放開缺 X/Y，UP 落在 (0,0) 或被丟），
            // pressure 給滿 255、tool width 給滿 15，不讓低 pressure
            // 被當未觸及。照真 Synaptics 每幀完整報欄位。
            // AE-Plus 形狀：ABS 先行、pressure 64、BTN_TOUCH 在
            // ABS 之後且只送變化（每幀重送 BTN_TOUCH=1 會讓舊
            // KeyInputQueue 把 move 當重複 down 丟掉嫌疑）。
            val p = pointers.firstOrNull()
            // 30Hz 節流只擋 move（btn 已 down 且仍 down）；down/up
            // 變化永遠送，不然 click 會被節流吃掉。
            if (p != null && lastBtn &&
                timeNanos - lastSingleNanos < 33_333_333L
            ) return ByteArray(0)
            lastSingleNanos = timeNanos
            if (p != null) lastSingle = p
            val at = p ?: lastSingle
            // AE-Plus 單指幀形狀逐字對齊（InputService.send mtMode=4）：
            // 按下/移動 ABS_X/Y/PRESSURE 64，BTN_TOUCH 只送變化；
            // 放開 BTN_TOUCH 0 之後再送 ABS_PRESSURE 0——1.5/1.6
            // 單指 reader 靠 pressure 0 結束觸控，#87 漏這格，
            // 1.1 客體讀走不分發。能力宣告逐項比 AE-Plus 相同
            // （EV_SYN/KEY/ABS、BTN_TOUCH+導航鍵、ABS_X/Y/PRESSURE、
            // BUS_VIRTUAL、無 BTN_TOOL_FINGER/TOOL_WIDTH）。
            if (p != null) {
                ev.add(Triple(EV_ABS, ABS_X, p.x))
                ev.add(Triple(EV_ABS, ABS_Y, p.y))
                ev.add(Triple(EV_ABS, ABS_PRESSURE, 64))
            }
            val btn = p != null
            val wasBtn = lastBtn
            if (btn != lastBtn) {
                ev.add(Triple(EV_KEY, BTN_TOUCH, if (btn) 1 else 0))
                lastBtn = btn
            }
            if (!btn && wasBtn) ev.add(Triple(EV_ABS, ABS_PRESSURE, 0))
            ev.add(Triple(EV_SYN, SYN_REPORT, 0))
            return encode(ev, timeNanos, eventBytes)
        }
        for (p in pointers) {
            ev.add(Triple(EV_ABS, ABS_MT_TRACKING_ID, p.id and 31))
            ev.add(Triple(EV_ABS, ABS_MT_POSITION_X, p.x))
            ev.add(Triple(EV_ABS, ABS_MT_POSITION_Y, p.y))
            ev.add(Triple(EV_ABS, ABS_MT_PRESSURE, 50))
            ev.add(Triple(EV_ABS, ABS_MT_TOUCH_MAJOR, 5))
            ev.add(Triple(EV_SYN, SYN_MT_REPORT, 0))
        }
        if (pointers.isEmpty()) ev.add(Triple(EV_SYN, SYN_MT_REPORT, 0))
        ev.add(Triple(EV_KEY, BTN_TOUCH, if (pointers.isEmpty()) 0 else 1))
        ev.add(Triple(EV_SYN, SYN_REPORT, 0))
        return encode(ev, timeNanos, eventBytes)
    }

    fun key(code: Int, down: Boolean, timeNanos: Long, eventBytes: Int = 16): ByteArray =
        encode(listOf(Triple(EV_KEY, code, if (down) 1 else 0), Triple(EV_SYN, SYN_REPORT, 0)), timeNanos, eventBytes)

    private fun encode(events: List<Triple<Int, Int, Int>>, timeNanos: Long, eventBytes: Int): ByteArray {
        require(eventBytes == 16 || eventBytes == 24) { "input_event 大小只能是 16 或 24，給的是 $eventBytes" }
        val out = ByteArray(events.size * eventBytes)
        val sec = Math.floorDiv(timeNanos, 1_000_000_000L).coerceIn(0, Int.MAX_VALUE.toLong())
        val usec = Math.floorMod(timeNanos, 1_000_000_000L) / 1000
        events.forEachIndexed { i, (type, code, value) ->
            val o = i * eventBytes
            if (eventBytes == 16) {
                out.putU32(o, sec)
                out.putU32(o + 4, usec)
                out.putU16(o + 8, type)
                out.putU16(o + 10, code)
                out.putU32(o + 12, value.toLong())
            } else {
                out.putU64(o, sec)
                out.putU64(o + 8, usec)
                out.putU16(o + 16, type)
                out.putU16(o + 18, code)
                out.putU32(o + 20, value.toLong())
            }
        }
        return out
    }
}
