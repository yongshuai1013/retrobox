package app.retrobox

import android.content.Context
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import app.retrobox.core.FirmwareInfo
import app.retrobox.core.Gpu
import app.retrobox.core.GpuConfig
import app.retrobox.core.GuestPaths
import app.retrobox.core.GuestProcesses
import app.retrobox.core.GuestRunner
import app.retrobox.core.Recovery
import app.retrobox.core.RunConfig
import app.retrobox.core.StopReason
import java.io.File
import java.util.Locale
import java.util.TimeZone
import kotlin.concurrent.thread

/** 一套客體系統與它目前的執行狀態（服務、清單、螢幕畫面都看這裡）。由 [Guests] 建立。 */
class Guest internal constructor(private val app: Context, val id: String) {
    enum class State { STOPPED, STARTING, RUNNING }

    val paths = GuestPaths(File(app.filesDir, id))

    @Volatile
    var state = State.STOPPED
        private set

    /** 每次開機遞增；畫面端據此重新對映 framebuffer。 */
    @Volatile
    var generation = 0
        private set

    /** 上次停止的原因（顯示給使用者）。 */
    @Volatile
    var lastMessage: String? = null
        private set

    @Volatile
    private var runner: GuestRunner? = null

    /** 只在主執行緒上使用。 */
    private var link: HostLink? = null
    private val lock = Any()
    private var rebootTimes = ArrayList<Long>()

    /** 這一輪是不是恢復模式開機（reboot 分流要用）。 */
    @Volatile
    var recoveryMode = false
        private set
    private val main = Handler(Looper.getMainLooper())

    private var infoCache: Pair<Long, FirmwareInfo?>? = null

    /**
     * 韌體資訊。舊版匯入時 build.prop 的密度鍵帶空格沒解析到
     * （HTC Tattoo「ro.sf.lcd_density = 120」），存檔密度退回
     * profile 的 160、QVGA 被開成 HVGA；這裡照樹裡的 build.prop
     * 重讀一次對版自癒，不必重新匯入。快取以兩檔 mtime 為鍵。
     */
    val info: FirmwareInfo?
        get() {
            val prop = File(paths.tree, "system/build.prop")
            val stamp = paths.info.lastModified() * 31 + prop.lastModified()
            infoCache?.let { if (it.first == stamp) return it.second }
            var loaded = FirmwareInfo.load(paths.info)
            if (loaded != null && prop.isFile) {
                val parsed = runCatching {
                    FirmwareInfo.parseBuildProp(prop.readText())
                }.getOrNull()
                val declared = parsed?.density ?: 0
                // 舊存檔沒有 vendor：照樹裡 build.prop 重讀自癒，
                // 廠商×版本分檔才挑得到 HTC 1.6 那份，不必重匯。
                if (parsed != null && (parsed.vendor != loaded.vendor || parsed.brand != loaded.brand)) {
                    loaded = loaded.copy(vendor = parsed.vendor, brand = parsed.brand)
                }
                val profile = loaded.profile
                if (declared > 0 && declared != loaded.density && profile != null) {
                    loaded = loaded.copy(density = declared).withDisplay(profile)
                        .copy(nativeMode = loaded.nativeMode, proxy = loaded.proxy, vendor = loaded.vendor, brand = loaded.brand)
                }
                // 自癒結果落盤：只在記憶體改，diag 的 info.txt 永遠
                // 看不到 vendor/brand、下一場還要重判（diag
                // 20261227-1557）。存檔失敗不擋開機。
                if (loaded != FirmwareInfo.load(paths.info)) {
                    runCatching { loaded.save(paths.info) }
                }
            }
            infoCache = stamp to loaded
            return loaded
        }

    private val nameFile get() = File(paths.root, "name")

    /** 使用者取的名字（null = 用版本號）。 */
    var customName: String?
        get() = nameFile.takeIf { it.isFile }?.readText()?.trim()?.ifEmpty { null }
        set(value) {
            if (value.isNullOrBlank()) nameFile.delete() else nameFile.writeText(value.trim())
        }

    /** 客體螢幕是否開著。 */
    val screenOn: Boolean get() = runner?.screenOn ?: true

    /** 啟用中的 GPU 名稱；null = 軟體繪圖或未開機。 */
    val gpuName: String? get() = runner?.gpuName

    /** 客體 input_event 的大小：64 位元客體是 24 位元組，32 位元是 16。 */
    val inputEventBytes: Int get() = if (info?.is64Bit == true) 24 else 16

    fun sendInput(data: ByteArray) {
        runner?.sendInput(data)
    }

    /** 客體開機完成（PackageManager 就緒）才 true。 */
    fun bootCompleted(): Boolean = runner?.bootCompleted() ?: false

    /** 叫客體 pm 即時安裝（客體路徑），回傳 pm 結果；未執行回 null。 */
    fun installApkNow(guestPath: String, onLine: ((String) -> Unit)? = null) =
        runner?.installApk(guestPath, onLine)

    /** 傳一行給 radiod（簡訊模擬等宿主選單用）。 */
    fun sendRadio(line: String) {
        runner?.radioSend(line)
    }

    fun start(recovery: Boolean = false) {
        synchronized(lock) {
            if (state != State.STOPPED) return
            state = State.STARTING
            lastMessage = null
            rebootTimes = ArrayList()
            recoveryMode = recovery
        }
        Guests.notifyListeners()
        thread(name = "guest-start-$id") { boot(recovery) }
    }

    private fun boot(recovery: Boolean = false) {
        try {
            val info = info ?: throw IllegalStateException(app.getString(R.string.no_firmware))
            // App 不內建 recovery 映像：用匯入保留或用戶在客體設定上載的那份。
            if (recovery) Recovery.ensure(paths)
            val lib = File(app.applicationInfo.nativeLibraryDir)
            val locale = if (Build.VERSION.SDK_INT >= 24) app.resources.configuration.locales.get(0)
            else Locale.getDefault()
            val gpu = if (Guests.gpuEnabled(app) && Gpu.supported(info)) {
                GpuConfig(File(lib, "librbgl.so"), GpuAssets.directory(app))
            } else {
                null
            }
            val config = RunConfig(
                qemu = File(lib, "libqemu.so"),
                qemu64 = File(lib, "libqemu64.so").takeIf { it.isFile },
                binderd = File(lib, "libbinderd.so"),
                radiod = File(lib, "libradiod.so"),
                timeZone = TimeZone.getDefault().id,
                language = locale.language.ifEmpty { null },
                country = guestCountry(locale),
                // 假造 /proc 的 CPU 數：放寬到主機核心數，讓客體的平行工作
                // （如 dexopt）願意用多執行緒；QEMU 本身不吃 -smp，見 GuestRunner。
                cpus = Runtime.getRuntime().availableProcessors().coerceIn(1, 8),
                verbose = Guests.verboseLogging(app),
                gpu = gpu,
                // 軟體 keymaster 也在這包裡，GPU 關著也要給（4.2–4.4 用）。
                guestLibs = GpuAssets.directory(app),
                nativeRunner = File(lib, "librbself.so").takeIf { it.isFile },
                nativeMode = info.nativeMode && Build.SUPPORTED_64_BIT_ABIS.contains("arm64-v8a"),
                recoveryMode = recovery,
                gpuPresent = Guests.gpuPresent(app, this),
            )
            val r = GuestRunner(AndroidSys, paths, config, info)
            synchronized(lock) {
                if (state != State.STARTING) return
                runner = r
            }
            attach(r)
            r.start { reason, detail -> onStopped(r, reason, detail) }
            synchronized(lock) {
                if (runner !== r) {
                    r.stop()
                    return
                }
                generation++
                state = State.RUNNING
            }
            Guests.notifyListeners()
        } catch (e: Exception) {
            finish(app.getString(R.string.boot_failed, e.message ?: e.javaClass.simpleName))
        }
    }

    /** 換上新一輪開機的手機端連線（網路與藍牙）。null = 拆掉。 */
    private fun attach(r: GuestRunner?) {
        main.post {
            link?.close()
            link = r?.let { HostLink(app, it).also { l -> l.start() } }
        }
    }

    fun refreshNetwork() {
        main.post { link?.refresh() }
    }

    /** Android 2.3 只有 zh_TW 與 zh_CN 兩種中文資源。 */
    private fun guestCountry(locale: Locale): String? {
        if (locale.language != "zh") return locale.country.ifEmpty { null }
        val traditional = locale.script == "Hant" || locale.country in setOf("TW", "HK", "MO")
        return if (traditional) "TW" else "CN"
    }

    private fun onStopped(r: GuestRunner, reason: StopReason, detail: String) {
        if (reason == StopReason.REQUESTED) return
        synchronized(lock) { if (runner !== r) return }
        if (reason == StopReason.GUEST_REBOOT && detail != "bootloader") {
            val now = SystemClock.elapsedRealtime()
            val again = synchronized(lock) {
                rebootTimes.removeAll { now - it > 5 * 60_000 }
                rebootTimes.add(now)
                // 客體在短時間內一直要求重開（多半是系統服務反覆崩潰）就停手。
                rebootTimes.size <= 3
            }
            if (again) {
                // reboot("recovery") 進恢復模式；恢復模式裡 reboot() 回系統。
                val nextRecovery = detail == "recovery"
                synchronized(lock) {
                    runner = null
                    state = State.STARTING
                    recoveryMode = nextRecovery
                }
                Guests.notifyListeners()
                boot(nextRecovery)
                return
            }
        }
        val message = when (reason) {
            StopReason.GUEST_POWER_OFF -> app.getString(R.string.guest_powered_off)
            StopReason.GUEST_REBOOT -> app.getString(R.string.guest_reboot_loop, detail)
            else -> app.getString(R.string.guest_crashed, detail)
        }
        finish(message)
    }

    private fun finish(message: String?) {
        val r: GuestRunner?
        synchronized(lock) {
            r = runner
            runner = null
            state = State.STOPPED
            lastMessage = message
        }
        attach(null)
        r?.stop()
        Guests.notifyListeners()
    }

    /** 可在任何執行緒呼叫；實際的結束行程在背景做。 */
    fun stop() {
        if (state == State.STOPPED) return
        thread(name = "guest-stop-$id") { finish(null) }
    }

    /** 結束這套系統殘留的行程（app 上次被系統強制結束時可能留下）。 */
    fun killProcesses() = GuestProcesses.kill(
        AndroidSys, setOf("libqemu.so", "libqemu64.so", "libbinderd.so", "libradiod.so", "librbgl.so", "librbself.so"), listOf(paths),
    )
}
