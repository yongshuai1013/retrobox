package app.retrobox.core

import java.io.File
import java.io.IOException
import java.io.InputStream
import java.io.RandomAccessFile
import java.security.SecureRandom
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicReference
import java.util.zip.CRC32
import kotlin.concurrent.thread

data class RunConfig(
    /** 32 位元客體的引擎（libqemu.so）。 */
    val qemu: File,
    /** 64 位元客體的引擎（libqemu64.so，Android 8.0+）；null 表示此建置沒有。 */
    val qemu64: File? = null,
    val binderd: File,
    /** WiFi／行動數據／藍牙的主機端（null = 客體沒有網路）。 */
    val radiod: File? = null,
    val timeZone: String? = null,
    val language: String? = null,
    val country: String? = null,
    val cpus: Int = 2,
    val fps: Int = 30,
    /** 開啟 binder、init 等除錯紀錄。 */
    val verbose: Boolean = false,
    /** 額外傳給引擎的環境變數（除錯用）。 */
    val extraEnv: Map<String, String> = emptyMap(),
    /** GPU 加速（null = 軟體繪圖）。只用在支援的韌體版本。 */
    val gpu: GpuConfig? = null,
    /** 放進客體的函式庫目錄（assets 解出來的，與 GPU 客體函式庫同一包）。 */
    val guestLibs: File? = null,
    /** 原生模式執行檔（librbself.so）；null 表示此建置沒有。 */
    val nativeRunner: File? = null,
    /** 原生模式（arm64 客體在 arm64 主機直接執行，不經 QEMU）。實驗功能。 */
    val nativeMode: Boolean = false,
    /** 恢復模式：換 recovery 樹拉它的 /init，一律走 QEMU（原生路缺假 fb）。 */
    val recoveryMode: Boolean = false,
    /** GPU 直接呈現（4.x 客體）：rbgl blit 到宿主 HardwareBuffer，
     *  跳過 readback/RGB565/framebuffer/Bitmap；關閉走舊路。 */
    val gpuPresent: Boolean = true,
)

enum class StopReason { REQUESTED, GUEST_POWER_OFF, GUEST_REBOOT, CRASHED }

/**
 * 啟動並看守一套客體系統：binderd、輸入 socket、qemu 執行的原廠 /init。
 * 客體的所有行程都是同一個執行檔（execve 由引擎改成重新執行 qemu）。
 */
class GuestRunner(
    private val sys: Sys,
    private val paths: GuestPaths,
    private val config: RunConfig,
    private val info: FirmwareInfo,
) {
    @Volatile
    private var stopping = false
    private var input: InputServer? = null
    private var binderd: Process? = null
    private var init: Process? = null
    private var radiod: Process? = null
    private var renderer: Process? = null

    /** 這個版本的啟動設定；版本相關的行為都由它決定。 */
    /** 這一輪開機的客體根目錄：一般模式是 tree，恢復模式是 recovery 樹。 */
    private val guestTree: File get() = if (config.recoveryMode) paths.recovery else paths.tree

    private val profile = info.profile
        ?: throw IOException("不支援 Android ${info.release}（API ${info.sdk}）：沒有對應的啟動設定")

    @Volatile
    private var dnsPort = 0

    /** 啟用中的 GPU 名稱；null = 軟體繪圖。開機後才有值。 */
    @Volatile
    var gpuName: String? = null
        private set

    /** radiod 對主機的要求（藍牙搜尋、配對、狀態），在背景執行緒上呼叫。 */
    @Volatile
    var radioListener: ((String) -> Unit)? = null

    /** 傳給 radiod 的主機訊息，例如 "net online=1 dns=…"。radiod 啟動前的訊息會在啟動後補送。 */
    private val radioLatest = LinkedHashMap<String, String>()

    @Volatile
    private var screen: ScreenPower? = null

    /** 客體螢幕是否開著（客體逾時或按電源鍵會關閉）。 */
    val screenOn: Boolean get() = screen?.on ?: true

    val running: Boolean get() = !stopping && init?.let { alive(it) } == true

    /** 開機。[onStopped] 只會呼叫一次，在看守執行緒上。 */
    fun start(onStopped: (StopReason, String) -> Unit) {
        killAll()
        prepareRuntime()
        stopping = false
        input = sys.inputServer(paths.inputSocket)

        // 螢幕等待節點：只有需要具名管道的版本才建（見 BootProfile.screenWait）。
        val cmd = mutableListOf(config.binderd.path)
        if (info.is64Bit) cmd += "--binder64" // 交易資料裡的 flat_binder_object 是 64 位元佈局
        if (profile.screenWait && !config.recoveryMode) {
            // fifo 父目錄先建好：sys/android_power/ 樹裡本來沒有，
            // binderd mkfifo 會 ENOENT 開機就退（1.1 Build #48 回歸）。
            // binderd 那邊也逐段 mkdir，兩層都擋。
            File(paths.tree, "sys/power").mkdirs()
            if (info.sdk <= 3) File(paths.tree, "sys/android_power").mkdirs()
            cmd += listOf(
                "--fifo", File(paths.tree, ScreenPower.SLEEP).path,
                "--fifo", File(paths.tree, ScreenPower.WAKE).path,
            )
            if (info.sdk <= 3) {
                cmd += listOf(
                    "--fifo", File(paths.tree, ScreenPower.LEGACY_SLEEP).path,
                    "--fifo", File(paths.tree, ScreenPower.LEGACY_WAKE).path,
                )
            }
        }
        cmd += paths.binderSocket.path
        val b = ProcessBuilder(cmd)
            .redirectErrorStream(true)
            .start()
        binderd = b
        pump(b.inputStream, File(paths.run, "binderd.log"))
        var waited = 0
        while (!paths.binderSocket.exists()) {
            if (!alive(b) || waited > 5000) throw IOException("binderd 啟動失敗")
            Thread.sleep(50)
            waited += 50
        }

        // 螢幕狀態追蹤全版本都開（覆蓋層與點按喚醒靠它）；具名管道只有
        // screenWait 的版本建，4.2+ 只追蹤、不寫管道（見 ScreenPower）。
        if (!config.recoveryMode) screen =
            ScreenPower(
                paths.tree, profile.screenWait, legacy = info.sdk <= 3,
                // 1.1 量測入誌：wake/sleep 寫入與客體 power_screen_state
                // 進 run/input.log（diag 打包），判螢幕狀態同步那格。
                logFile = if (info.sdk <= 4) File(paths.run, "input.log") else null,
            ).also { it.open() }
        if (!config.recoveryMode) {
            startGpu()
            Gpu.install(File(paths.tree, "system"), if (gpuName != null) config.gpu?.guestLibs else null, info.is64Bit, info.sdk)
            if (profile.softwareKeystore) {
                KeystoreHal.install(paths.tree, sys, config.guestLibs, info.abi)
            }
            if (profile.softwareSensors) {
                SensorsHal.install(paths.tree, sys, config.guestLibs, info.abi)
            }
            startRadio()
        }

        val pb: ProcessBuilder = if (config.nativeMode && !config.recoveryMode) {
            if (!info.is64Bit) throw IOException("原生模式目前只支援 arm64 客體（Android 8.0+）")
            val runner = config.nativeRunner?.takeIf { it.isFile }
                ?: throw IOException("原生模式：APK 裡沒有 librbself.so（先建置 native/runner/build.sh），或到客體設定關閉原生模式")
            // librbself <tree> -- /init …（runner 自行載入 guest linker 與 init，見 native/runner/rbself.c）
            ProcessBuilder(runner.path, paths.tree.path, "--", "/init")
        } else {
            val engine = engine() ?: throw IOException(
                if (info.is64Bit) "這套是 64 位元客體（${info.abi}），但 APK 裡沒有 libqemu64.so" else "找不到 32 位元客體引擎")
            // -0 /init：客體 argv[0] 必須是 guest 形式。Android 8.0 第一階段 init 直接
            // execv(argv[0]) 進第二階段，用主機路徑會在手機上被 path() 加前綴而 ENOENT
            // （engine rb/0007 亦讓 path() 冪等，雙保險）。
            // 注意：linux-user 的 QEMU 不吃 -smp（實測 "unknown option 'smp'"，
            // 那是 softmmu 選項）。客體的多執行緒本來就由 TCG 各自的主機執行緒
            // 平行執行；QEMU 模式的速度上限就是翻譯本身，要更快用原生模式。
            // TWRP 直 exec /sbin/recovery（AE 形狀）：經 ramdisk /init 拉
            // recovery service 時，TWRP 每約 5.3 秒 abort 被 init 重拉、
            // 死在 Loading resources 第一幀前，32bpp/twres/fstab 全齊仍
            // 同形。AE 證明不需 ueventd/adbd/logd/property_service 也能
            // 出第一幀。閘門：有 twres（TWRP）且 sbin/recovery 存在才
            // 直 exec；原廠 recovery（需 ANDROID_SOCKET_recovery/BCB）
            // 與缺件時退回 /init。extraEnv GUEST_RECOVERY_INIT=1 可強制
            // /init 做 A/B（GUEST_ 前綴被引擎剔除、不漏給客體）。
            // 不做「快速退出自動退回」：會吞掉 exit code 與死因。
            val twrpBin = if (config.recoveryMode &&
                    config.extraEnv["GUEST_RECOVERY_INIT"] != "1" &&
                    File(guestTree, "twres").exists())
                Recovery.resolveGuest(guestTree, "sbin/recovery", sys)
                    .takeIf { it.isFile }
            else null
            if (twrpBin != null) {
                ProcessBuilder(engine.path, "-L", guestTree.path,
                    "-0", "/sbin/recovery", twrpBin.path)
            } else {
                ProcessBuilder(engine.path, "-L", guestTree.path, "-0", "/init", File(guestTree, "init").path)
            }
        }
        pb.directory(guestTree)
        pb.redirectErrorStream(true)
        pb.environment().clear()
        pb.environment().putAll(environment())
        if (config.nativeMode && !config.recoveryMode && info.sdk in 26..27) {
            // Android 8.0/8.1 init 的階段分流看環境變數、不是 argv：
            // is_first_stage = (getenv("INIT_SECOND_STAGE") == nullptr)。
            // 第一階段做完 mount/early_mount 後 setenv 再 execv(argv[0])
            // 自我重執行進第二階段（--second-stage 是後來版本的形狀，
            // 傳了 8.0 也不認）。原生路不給這個變數的話，init 會在被
            // 看守的那個行程裡跑第一階段：early_mount 失敗走 panic()
            // -> reboot syscall -> rbself exit_group(0)，或自我 execve
            // 被 rbself fork-on-exec 換成子行程、父行程 exit(0)——兩種
            // 死法在外面看都是「init 結束（0）」、服務零拉起（2026-12-27
            // diag 0037）。第一階段的實事原生路都已模擬好：prepareRuntime
            // 種 dev/socket 與 proc、rbself 假 mount/kmsg/selinuxfs 並種
            // property area、/system 與 /vendor 本來就在樹裡，所以直接
            // 以第二階段形狀啟動就是原生路的第一階段等價物；第二階段
            // 自己會 unsetenv，不漏給服務。第一階段另交接的
            // INIT_STARTED_AT／INIT_SELINUX_TOOK 由 rbself 在 guest
            // entry 補齊（缺了第二階段 property_set getenv 結果
            // 直接 null 解引用）。QEMU 路第一階段跑得通，不動。
            pb.environment()["INIT_SECOND_STAGE"] = "true"
        }
        val p = pb.start()
        p.outputStream.close()
        init = p
        pump(p.inputStream, File(paths.run, "init.out"), MAX_INIT_LOG)

        thread(name = "guest-monitor", isDaemon = true) { monitor(onStopped) }
    }

    fun stop() {
        stopping = true
        input?.close()
        input = null
        binderd?.destroy()
        synchronized(radioLatest) {
            radiod?.destroy()
            radiod = null
        }
        init?.destroy()
        renderer?.destroy()
        renderer = null
        killAll()
        // screen 由看守執行緒收尾（它可能正在寫管道）。
    }

    // 1.1 觸控分流入誌（sdk<=4 非 recovery 才寫，run/input.log 會被
    // diag 打包）：20261227-1220 那場 classes=0x3、軸齊、SetupWizard
    // 已 Displayed，但 diag 裡沒有任何觸控到達證據，分不出宿主沒送
    // 單指幀、wakeGesture 把觸控吞成 KEY_POWER、還是客體
    // KeyInputQueue 忽略。宿主這行記 sdk/screenOn/幀內容，引擎
    // guest_input_pump 以 GUEST_INPUT_LOG 記轉發到客體的那一端，
    // 兩邊對照一刀分流。MOVE 會連發，封頂行數免得洗掉 diag。
    private var inputLogLines = 0

    fun sendInput(data: ByteArray) {
        if (info.sdk <= 4 && !config.recoveryMode && inputLogLines < 400) {
            inputLogLines++
            val evBytes = if (info.is64Bit) 24 else 16
            val sb = StringBuilder()
            var o = 0
            while (o + evBytes <= data.size) {
                val tOff = if (evBytes == 24) 16 else 8
                val type = (data[o + tOff].toInt() and 0xff) or
                    ((data[o + tOff + 1].toInt() and 0xff) shl 8)
                val code = (data[o + tOff + 2].toInt() and 0xff) or
                    ((data[o + tOff + 3].toInt() and 0xff) shl 8)
                val vOff = o + tOff + 4
                val value = (data[vOff].toInt() and 0xff) or
                    ((data[vOff + 1].toInt() and 0xff) shl 8) or
                    ((data[vOff + 2].toInt() and 0xff) shl 16) or
                    ((data[vOff + 3].toInt() and 0xff) shl 24)
                if (sb.isNotEmpty()) sb.append(' ')
                sb.append(type).append('/').append(code).append('=').append(value)
                o += evBytes
            }
            runCatching {
                File(paths.run, "input.log").appendText(
                    "${System.currentTimeMillis()} host send sdk=${info.sdk} " +
                        "screenOn=$screenOn bytes=${data.size} ev=$sb\n"
                )
            }
        }
        input?.send(data)
    }

    /** 客體命令的結果（exit code 與合併輸出）。 */
    data class GuestCommandResult(val exitCode: Int, val output: String)

    private val commandLock = Any()

    /** 客體開機是否完成（PackageManager 就緒的判準）。先讀本場
     *  run/prop.log（引擎攔 init property_service 寫入的紀錄，
     *  每場 prepareRuntime 整目錄重建、不會拿舊場冒充）：見
     *  sys.boot_completed=1 或 dev.bootcomplete=1 即就緒。
     *  sdk 10–16（2.3–4.1）屬性區是 init 的匿名共享記憶體、靠
     *  ANDROID_PROPERTY_WORKSPACE fd 繼承，宿主新起的 getprop
     *  沒這個 fd 永遠讀 0（diag 1856：客體 87 秒就 boot_completed，
     *  安裝卻誤報 PackageManager 未就緒）；4.2+ 屬性區是檔案
     *  /dev/__properties__、原生路 rbself 不寫 prop.log，兩者
     *  靠下面的 getprop 路。問不到一律當未完成，不冒充就緒。 */
    fun bootCompleted(): Boolean {
        if (stopping || config.recoveryMode || !running) return false
        val propLog = File(paths.run, "prop.log")
        val logged = runCatching {
            propLog.isFile && propLog.readLines().any { line ->
                line.endsWith(" sys.boot_completed=1") ||
                    line.endsWith(" dev.bootcomplete=1")
            }
        }.getOrDefault(false)
        if (logged) return true
        for (prop in listOf("sys.boot_completed", "dev.bootcomplete")) {
            val r = runCatching {
                runGuestCommand(listOf("/system/bin/getprop", prop), 20)
            }.getOrNull() ?: continue
            if (r.output.trim() == "1") return true
        }
        return false
    }

    /** 即時安裝：叫客體自己的 pm install -r，結果照 pm 輸出判
     *  （Success／Failure [INSTALL_FAILED_...]），不用重啟客體。
     *  [guestPath] 是客體路徑（如 /data/local/tmp/rb-install.apk）。
     *  讀到 Success／Failure 行即算完成、不等 pm 自行退出：
     *  2.3 的 pm 收到 IPackageInstallObserver 回呼、印出 Success
     *  後主執行緒沒被喚醒退出（diag 1924：客體 1 秒裝完 ReteGet，
     *  宿主等滿 90 秒逾時誤報安裝失敗）。 */
    fun installApk(guestPath: String, onLine: ((String) -> Unit)? = null): GuestCommandResult =
        runGuestCommand(
            listOf("/system/bin/sh", "/system/bin/pm", "install", "-r", guestPath), 90, onLine,
        ) { line ->
            val t = line.trim()
            t == "Success" || t.startsWith("Failure [")
        }

    /**
     * 在執行中的客體裡跑一支命令：同環境（GUEST_BINDER 等）新起一個
     * 引擎行程執行客體程式，與 init 拉起的服務同形狀（客體行程本來
     * 就是各自一個 qemu）。身分 GUEST_UID/GID=0，pm 才有安裝權限；
     * BOOTCLASSPATH 照客體 init.rc 的 export 補上（繞過 init 啟動，
     * 沒有這行 app_process 起不來）。輸出入 run/pm-install.log 供 diag。
     */
    private fun runGuestCommand(
        argv: List<String>, timeoutSec: Int,
        onLine: ((String) -> Unit)? = null,
        doneWhen: ((String) -> Boolean)? = null,
    ): GuestCommandResult {
        synchronized(commandLock) {
            if (stopping || config.recoveryMode || !running)
                throw IOException("客體未在執行")
            val guestBin = argv.first()
            val hostBin = File(paths.tree, guestBin.removePrefix("/"))
            if (!hostBin.exists()) throw IOException("客體裡沒有 $guestBin")
            val cmd: List<String> = if (config.nativeMode) {
                val runner = config.nativeRunner?.takeIf { it.isFile }
                    ?: throw IOException("原生模式：APK 裡沒有 librbself.so")
                listOf(runner.path, paths.tree.path, "--") + argv
            } else {
                val engine = engine() ?: throw IOException("找不到客體引擎")
                listOf(engine.path, "-L", paths.tree.path, "-0", guestBin, hostBin.path) + argv.drop(1)
            }
            val pb = ProcessBuilder(cmd)
            pb.directory(paths.tree)
            pb.redirectErrorStream(true)
            pb.environment().clear()
            pb.environment().putAll(environment())
            pb.environment()["GUEST_UID"] = "0"
            pb.environment()["GUEST_GID"] = "0"
            pb.environment()["EXTERNAL_STORAGE"] = "/sdcard"
            pb.environment()["HOME"] = "/data"
            pb.environment()["TMPDIR"] = "/data/local/tmp"
            bootClassPath()?.let { pb.environment()["BOOTCLASSPATH"] = it }
            // pm 卡住時 diag 要看得到卡在哪：起跑先入誌，每行輸出
            // 即時 append pm-install.log（舊形狀等命令結束才寫，
            // 卡住期間日誌全空，判不了 PackageManager/installd/
            // 驗證器哪一格）。
            logCommand(argv, "start", "")
            val p = pb.start()
            p.outputStream.close()
            val out = StringBuilder()
            val t0 = System.currentTimeMillis()
            val doneLine = AtomicReference<String?>(null)
            val reader = thread(name = "guest-command", isDaemon = true) {
                runCatching {
                    p.inputStream.bufferedReader().forEachLine { line ->
                        synchronized(out) { if (out.length < 65536) out.append(line).append('\n') }
                        runCatching {
                            File(paths.run, "pm-install.log").appendText(
                                "[+${(System.currentTimeMillis() - t0) / 1000}s] $line\n")
                        }
                        if (doneLine.get() == null && doneWhen?.invoke(line) == true) doneLine.set(line)
                        onLine?.invoke(line)
                    }
                }
            }
            val deadline = System.currentTimeMillis() + timeoutSec * 1000L
            while (alive(p) && doneLine.get() == null && System.currentTimeMillis() < deadline)
                Thread.sleep(100)
            if (alive(p) && doneLine.get() == null) {
                p.destroy()
                reader.join(2000)
                logCommand(argv, "timeout", out.toString())
                throw IOException("客體命令逾時（${timeoutSec} 秒）：${out.toString().trim().takeLast(200)}")
            }
            // 已讀到完成行但行程還活著（2.3 pm 不自行退出）：
            // 給短寬限讓它自己收尾，逾時就收掉，成敗照完成行判。
            val graceDeadline = System.currentTimeMillis() + 2000
            while (alive(p) && System.currentTimeMillis() < graceDeadline) Thread.sleep(100)
            val killedAfterDone = alive(p)
            if (killedAfterDone) p.destroy()
            reader.join(2000)
            val exitCode = if (killedAfterDone) {
                if (doneLine.get()?.trim() == "Success") 0 else 1
            } else p.exitValue()
            val result = GuestCommandResult(exitCode, out.toString())
            logCommand(argv, result.exitCode.toString(), result.output)
            return result
        }
    }

    private fun logCommand(argv: List<String>, code: String, output: String) {
        runCatching {
            File(paths.run, "pm-install.log").appendText(
                "$ ${argv.joinToString(" ")} -> $code\n$output\n")
        }
    }

    /** 客體 init.rc 裡 export 的 BOOTCLASSPATH（app_process 靠它找框架 jar）。 */
    private fun bootClassPath(): String? {
        val candidates = mutableListOf<File>()
        paths.tree.listFiles()?.filter {
            it.name == "init.rc" || (it.name.startsWith("init.") && it.name.endsWith(".rc"))
        }?.let { candidates += it }
        File(paths.tree, "system/etc/init").listFiles()
            ?.filter { it.name.endsWith(".rc") }?.let { candidates += it }
        val re = Regex("""^\s*export\s+BOOTCLASSPATH\s+(\S+)""")
        for (f in candidates) {
            val hit = runCatching {
                f.readLines().firstNotNullOfOrNull { re.find(it)?.groupValues?.get(1) }
            }.getOrNull()
            if (hit != null) return hit
        }
        return null
    }

    /** 主機事件（網路、藍牙）。"net …" 只保留最新一筆供 radiod 啟動時補送。 */
    fun radioSend(line: String) {
        synchronized(radioLatest) {
            if (line.startsWith("net ")) radioLatest["net"] = line
            if (line.startsWith("bt name ")) radioLatest["bt name"] = line
            write(radiod ?: return, line)
        }
    }

    private fun write(p: Process, line: String) {
        runCatching {
            p.outputStream.write((line + "\n").toByteArray())
            p.outputStream.flush()
        }
    }

    /** 啟動主機渲染器；失敗時（手機 GPU 缺少需要的擴充等）退回軟體繪圖。 */
    private fun startGpu() {
        gpuName = null
        val gpu = config.gpu ?: return
        if (!Gpu.supported(info)) return
        val args = mutableListOf(
            gpu.renderer.path, "--socket", Gpu.socket(paths).path, "--fb", paths.framebuffer.path,
            "--flip", paths.flip.path, "--width", info.width.toString(), "--height", info.height.toString(),
            "--fps", config.fps.toString(), "--dpi", info.density.toString(),
        )
        if (config.gpuPresent && info.sdk in 14..19) {
            args.add("--present"); args.add(File(paths.run, "present.sock").path)
            args.add("--present-state"); args.add(File(paths.run, "present.state").path)
        }
        if (config.verbose) args.add("-v")
        val p = try {
            ProcessBuilder(args).start()
        } catch (e: IOException) {
            File(paths.run, "rbgl.log").writeText("無法啟動渲染器：${e.message}\n")
            return
        }
        pump(p.errorStream, File(paths.run, "rbgl.log"))
        val ready = CountDownLatch(1)
        var name: String? = null
        thread(name = "rbgl", isDaemon = true) {
            runCatching {
                p.inputStream.bufferedReader().forEachLine { line ->
                    if (line.startsWith("ready ")) {
                        name = line.removePrefix("ready ").trim()
                        ready.countDown()
                    }
                }
            }
            ready.countDown()
        }
        if (!ready.await(10, TimeUnit.SECONDS) || name == null) {
            p.destroy()
            return
        }
        renderer = p
        gpuName = name
    }

    private fun startRadio() {
        val exe = config.radiod ?: return
        val args = mutableListOf(
            exe.path, "--tree", paths.tree.path, "--run", paths.run.path, "--bdaddr", bluetoothAddress(),
            "--wpa", profile.wpaSocket,
        )
        profile.rilVersion?.let { args.addAll(listOf("--ril", it.toString(), "--plmn", profile.plmn, "--operator-fields", profile.availableNetworkFields.toString())) }
        if (config.verbose) args.add("-v")
        val p = ProcessBuilder(args).start()
        pump(p.errorStream, File(paths.run, "radiod.log"))
        val ready = CountDownLatch(1)
        thread(name = "radiod", isDaemon = true) {
            runCatching {
                p.inputStream.bufferedReader().forEachLine { line ->
                    if (line.startsWith("ready dns=")) {
                        dnsPort = line.removePrefix("ready dns=").trim().toIntOrNull() ?: 0
                        ready.countDown()
                    } else {
                        radioListener?.invoke(line)
                    }
                }
            }
            ready.countDown()
        }
        if (!ready.await(5, TimeUnit.SECONDS) || dnsPort == 0) {
            p.destroy()
            throw IOException("radiod 啟動失敗")
        }
        synchronized(radioLatest) {
            radiod = p
            radioLatest.values.forEach { write(p, it) }
        }
    }

    /** 客體的藍牙位址：第一次開機時隨機產生（本機管理位址），之後固定。 */
    private fun bluetoothAddress(): String {
        val f = File(paths.root, "bdaddr")
        if (f.isFile) f.readText().trim().takeIf { it.length == 17 }?.let { return it }
        val random = ByteArray(5).also { SecureRandom().nextBytes(it) }
        val address = "02:" + random.joinToString(":") { "%02X".format(it.toInt() and 0xff) }
        f.writeText(address)
        return address
    }

    fun environment(): Map<String, String> {
        val r = paths.run
        val env = linkedMapOf(
            "ANDROID_ROOT" to "/system",
            "ANDROID_DATA" to "/data",
            "PATH" to "/sbin:/vendor/bin:/system/sbin:/system/bin:/system/xbin",
            "GUEST_FWINIT" to "1",
            "GUEST_CMDLINE" to "qemu=1 androidboot.hardware=retrobox androidboot.console=null",
            "GUEST_BINDER" to paths.binderSocket.path,
            "GUEST_INPUT" to paths.inputSocket.path,
            "GUEST_FB_W" to info.width.toString(),
            "GUEST_FB_H" to info.height.toString(),
            // fb 物理尺寸照客體 density 算，不給引擎用寫死的
            // 217dpi 預設：1.6（320x480@160dpi）因此被報成
            // 37x56mm/219dpi，Sense 版面照 xdpi 放大、底欄被擠出
            // 畫面下緣（20261227 截圖聯絡人底欄只剩上半）。
            "GUEST_FB_MM_W" to fbMm(info.width).toString(),
            "GUEST_FB_MM_H" to fbMm(info.height).toString(),
            "GUEST_FB_HZ" to config.fps.toString(),
            "GUEST_FB_FLIP" to paths.flip.path,
            "GUEST_FB_BPP" to if (config.recoveryMode) "32" else "16",
            "GUEST_CREDS" to paths.creds.path,
            "GUEST_OWNERS" to paths.owners.path,
            "GUEST_SDCARD" to paths.sdcard.path,
            "GUEST_CPUS" to config.cpus.toString(),
            // 抽象命名空間的 socket 全機共用：加上這套客體專屬的前綴。
            "GUEST_ABSTRACT" to "rb%08x:".format(CRC32().apply { update(paths.root.absolutePath.toByteArray()) }.value),
            "GUEST_TMPDIR" to File(r, "tmp").path,
            "GUEST_KMSG" to File(r, "kmsg.log").path,
            "GUEST_REBOOT_LOG" to File(r, "reboot.log").path,
            "GUEST_EXIT_LOG" to File(r, "exit.log").path,
        )
        // security.capability из образа прошивки (права файлом: logd, surfaceflinger…):
        // импортер пишет таблицу, движок применяет её при execve (guest_ids.c).
        File(paths.root, "filecaps.txt").takeIf { it.isFile }?.let {
            env["GUEST_FILECAPS"] = it.path
        }
        if (config.radiod != null) {
            env["GUEST_NETGATE"] = File(r, "netgate").path
            env["GUEST_DNS53"] = dnsPort.toString()
            env["GUEST_VPN"] = File(r, "vpn").path
            env["GUEST_HCI"] = "1"
            env["GUEST_BDADDR"] = bluetoothAddress()
            env["GUEST_MODULES"] = File(paths.tree, "proc/modules").path
            env["GUEST_WIFI_MODULE"] = wifiModule()
        }
        // prop.log 常開、不綁 verbose：bootCompleted() 靠它判
        // sdk 10–16 的開機完成（見該函式說明）。成本低（全程
        // 數百行），run/ 每場重建也不會冒充舊場。
        env["GUEST_PROP_LOG"] = File(r, "prop.log").path
        if (config.verbose) {
            env["GUEST_BINDER_LOG"] = File(r, "shim.log").path
            env["GUEST_START_LOG"] = File(r, "start.log").path
            env["GUEST_KILL_LOG"] = File(r, "kill.log").path
        }
        if (config.recoveryMode) {
            env["GUEST_CMDLINE"] = env["GUEST_CMDLINE"] + " androidboot.mode=recovery"
        }
        if (gpuName != null) {
            // qemu.gles=1 → ro.kernel.qemu.gles：4.x 據此改用 GPU 並開啟硬體加速介面。
            env["GUEST_CMDLINE"] = env["GUEST_CMDLINE"] + " qemu.gles=1"
        }
        if (Magisk.present(paths.tree)) {
            // 客體裝了 Magisk（本體或模組）：mount 走引擎虛擬掛載表，
            // 模組腳本與 magiskd 的 bind/overlay 呼叫才有實際效果。
            env["GUEST_MOUNT_VIRTUAL"] = "1"
            env["GUEST_MOUNT_TABLE"] = File(r, "rb-mounts.tsv").path
            // 有模組時同時開引擎的 zygisk 注入（rb patch 0006）：guest execve
            // zygote 時由引擎把 shim 加進 LD_PRELOAD，不走 ptrace。
            env["GUEST_ZYGISK"] = "1"
        }
        env.putAll(profile.engineEnv)
        if (config.nativeMode && !config.recoveryMode) {
            // 原生路不是 qemu：cmdline 帶 qemu=1 會讓 8.0 init 的
            // process_kernel_cmdline 跑第二遍 for_emulator，把每個鍵
            // 再 property_set 成 ro.kernel.<key>（含
            // ro.kernel.androidboot.hardware 這種形狀），實機形狀
            // 不該有。Build #32/#33 cmdline 讀完後 null 解引用
            // （guest-pc 0x4d5520、x0=0）後來定讞不是 cmdline 解析：
            // 是第二階段 property_set("ro.boottime.init",
            // getenv("INIT_STARTED_AT")) 缺第一階段交接變數、null
            // 餵 std::string，rbself 已補齊交接變數。
            // 原生 cmdline 改實機形狀：只給 androidboot.*，補齊
            // export_kernel_boot_props 要的 serialno/mode/baseband/
            // bootloader/hardware/revision 與 bootdevice，值用
            // retrobox 自家名字不冒充原廠；verifiedbootstate=orange
            // 是解鎖機的誠實形狀。ro.hardware 仍是 retrobox，
            // init.retrobox.rc 與 fstab.retrobox 不受影響。
            env["GUEST_CMDLINE"] =
                "androidboot.hardware=retrobox androidboot.console=null" +
                " androidboot.serialno=retrobox androidboot.mode=normal" +
                " androidboot.baseband=retrobox androidboot.bootloader=retrobox" +
                " androidboot.revision=0 androidboot.bootdevice=retrobox" +
                " androidboot.verifiedbootstate=orange"
        }
        if (config.recoveryMode) {
            // 直 exec /sbin/recovery 時沒有 init 段 export 這些；
            // LD_LIBRARY_PATH 是 /sbin 私有庫的找法（AE 形狀）。
            // 不給 ANDROID_SOCKET_*/ANDROID_PROPERTY_WORKSPACE：
            // 沒有對應 fd，給了是假成功。
            // 逐件日誌（引擎 guest_fs/guest_fb/guest_input）：recovery 每場
            // 都開、不綁 verbose，diag 的 run/* 打包會帶上 twrp-open.log；
            // 最後一行就是 abort 當下在載的那件字型／PNG／函式庫。
            env["GUEST_TWRP_LOG"] = File(r, "twrp-open.log").path
            // ashmem 攔截層自己的日誌（引擎 guest_ashmem.c 的 alog）：
            // splash 死點幀鏈 libminuitwrp -> libcutils -> abort，
            // libcutils 的 ashmem_create_region 是候選路之一，開了
            // 才看得到它有沒有被走到、ioctl 有沒有被拒。run/* 會
            // 被 diag 打包，跟 twrp-open.log 對照。
            env["GUEST_ASHMEM_LOG"] = File(r, "ashmem.log").path
            env["PATH"] = "/sbin:/system/bin"
            // /system 只在它是 recovery ramdisk 自帶的真目錄時才進
            // LD_LIBRARY_PATH：prepareRuntime 把空的 recovery/system 連到
            // 客體樹時，/system/lib64 是客體 Android 的函式庫，TWRP 缺在
            // /sbin 的 DT_NEEDED（libpng／libfreetype／libz／libc++ 一類）
            // 會靜默載到客體那份、跟 TWRP 自己的 libc 混在一起——twres
            // 齊全卻死在 Loading resources 後的字型／PNG 解碼正是這形狀。
            // "." 也拿掉：cwd 是客體根，相對搜尋路徑只會多一個不可控來源。
            val sysLib = if (info.is64Bit) "system/lib64" else "system/lib"
            val ownSystemLibs = !sys.isSymlink(File(guestTree, "system")) &&
                File(guestTree, sysLib).isDirectory
            env["LD_LIBRARY_PATH"] = when {
                ownSystemLibs && info.is64Bit -> "/sbin:/system/lib64:/system/lib"
                ownSystemLibs -> "/sbin:/system/lib"
                else -> "/sbin"
            }
            env["EXTERNAL_STORAGE"] = "/sdcard"
            env["TMPDIR"] = "/tmp"
            env["HOME"] = "/"
        }
        env.putAll(config.extraEnv)
        // Android 1.6 以前 EventHub 不認 ABS_MT_*（裝置判成鍵盤、
        // classes=0x1，1.1 diag 20261227-1128）：引擎宣告單指
        // ABS_X/ABS_Y，宿主 InputEvents 同步送單指形狀（GuestView
        // 以 sdk<=4 切換）。recovery 的 TWRP 吃 MT 形狀，不切。
        // 放在 extraEnv 之後強制寫回，宣告與事件形狀必須一致。
        env["GUEST_INPUT_ST"] = if (info.sdk <= 4 && !config.recoveryMode) "1" else "0"
        // 引擎輸入泵的轉發入誌只開給同一批舊客體（見 sendInput）：
        // 宿主 input.log 有幀、引擎 input-engine.log 沒轉發＝socket/
        // session 那段斷；兩邊都有、客體沒反應＝框架忽略幀形狀。
        if (info.sdk <= 4 && !config.recoveryMode) {
            env["GUEST_INPUT_LOG"] = File(r, "input-engine.log").path
        }
        // fb 格式必須與畫面端（GuestView）與 fb0 檔案大小（prepareRuntime）
        // 三邊一致：recovery 的 TWRP/minui 只在 32bpp 活（AE 形狀），系統路
        // 固定 RGB565。profile／extraEnv 若帶了 GUEST_FB_BPP 會把這格蓋掉、
        // 三邊對不上，所以最後強制寫回，不接受覆蓋。
        env["GUEST_FB_BPP"] = if (config.recoveryMode) "32" else "16"
        // recovery 的 fb 尺寸同理強制：主題原生解析度（見
        // Recovery.themeResolution，scale=1.0 不走圖片縮放路），
        // guest_input 的觸控幾何讀同一組 GUEST_FB_W/H、自動跟上。
        if (config.recoveryMode) {
            val (w, h) = fbSize()
            env["GUEST_FB_W"] = w.toString()
            env["GUEST_FB_H"] = h.toString()
            env["GUEST_FB_MM_W"] = fbMm(w).toString()
            env["GUEST_FB_MM_H"] = fbMm(h).toString()
        }
        return env
    }

    /** px 換 mm（照客體 density；density 未宣告時退 240）。 */
    private fun fbMm(px: Int): Int {
        val dpi = if (info.density > 0) info.density else 240
        return maxOf(1, (px * 254 + dpi * 5) / (dpi * 10))
    }

    /**
     * 這一輪 fb 的尺寸：系統路是客體解析度；recovery 路是 TWRP
     * 主題原生解析度（宣告缺件／不合理才退回客體解析度）。
     * environment、prepareRuntime 的 fb0 檔案大小、GuestView
     * 三邊必須一致，GuestView 用同一支 Recovery.themeResolution。
     */
    private fun fbSize(): Pair<Int, Int> =
        if (config.recoveryMode) Recovery.themeResolution(paths)
            ?: (info.width to info.height)
        else info.width to info.height

    /** 清掉上一輪的裝置節點與 socket，保留 /data。 */
    fun prepareRuntime() {
        if (paths.run.exists()) sys.deleteTree(paths.run)
        paths.creds.mkdirs()
        paths.sdcard.mkdirs()
        File(paths.run, "tmp").mkdirs()
        if (config.recoveryMode) rebuildRecoveryTreeIfTwresBroken()
        val tree = guestTree
        val dev = File(tree, "dev")
        if (dev.exists()) sys.deleteTree(dev)
        for (d in listOf("graphics", "input", "log")) File(dev, d).mkdirs()
        for (f in listOf("main", "events", "radio", "system")) File(dev, "log/$f").createNewFile()
        File(dev, "input/event0").createNewFile()
        // sdk<=4 照 AE-Plus：一支 event0 合併觸控+按鍵，不種 event1。
        File(dev, "rb").mkdirs()
        File(dev, "socket").mkdirs()
        // 8.0 起 init early-init 等 ueventd 寫 /dev/.coldboot_done、
        // 逾時 panic reboot bootloader；ueventd 已由 8.0 profile 拿掉
        // （掃假 /sys 永不完成，diag 1044），裝置節點宿主種齊，
        // 冷開機完成標記直接預種，wait 直接越過。dev 每場重建。
        if (!config.recoveryMode && info.sdk >= 26) {
            File(dev, ".coldboot_done").createNewFile()
        }
        File(tree, "proc").mkdirs()
        File(tree, "proc/modules").writeText("")
        // Android 1.x 藍牙開機要解析 /proc/cpuinfo 的 Hardware 行
        // 拼 board_<hw> 電源節點（libandroid_runtime 的
        // BluetoothDeviceService：找 "\nHardware" 再取冒號後的
        // token 小寫化，diag0950 宿主 cpuinfo 沒有這行 →
        // 路徑變空字串、"Can't open  for write"、藍牙開不起來）。
        // trout = ADP1/G1；電源節點本體在 Tweaks.writeSysNodes 種。
        // 只種 1.x（sdk<=3）：1.6 起 HTC 走 BTIPS 不讀這條。
        if (info.sdk <= 3) {
            File(tree, "proc/cpuinfo").writeText(
                "Processor\t: ARM926EJ-S rev 5 (v5l)\n" +
                "BogoMIPS\t: 128.00\n" +
                "Features\t: swp half thumb fastmult vfp edsp java\n" +
                "CPU implementer\t: 0x41\n" +
                "CPU architecture: 5TEJ\n" +
                "Hardware\t: trout\n"
            )
        }
        // gapps 的 gservices.db 檔頭壞掉（或零長度殘檔）時，
        // ServicesWatcher 查 GoogleSettingsProvider 直接
        // SQLiteDiskIOException 崩掉 com.google.process.gapps
        // （diag 20261227-1321）。檔頭不是 SQLite 格式就刪掉
        // db+journal，provider 下次開啟會重建；好檔不動。
        if (!config.recoveryMode) {
            val db = File(tree, "data/data/com.google.android.providers.settings/databases/gservices.db")
            if (db.isFile) {
                val head = ByteArray(16)
                val n = runCatching { db.inputStream().use { it.read(head) } }.getOrDefault(0)
                if (n < 16 || !String(head, Charsets.US_ASCII).startsWith("SQLite format 3")) {
                    db.delete()
                    File(db.path + "-journal").delete()
                }
            }
        }
        File(paths.run, "netgate").writeText("0")
        val (fbW, fbH) = fbSize()
        RandomAccessFile(paths.framebuffer, "rw").use { it.setLength(fbW.toLong() * fbH * if (config.recoveryMode) 8L else 4L) }
        if (config.recoveryMode) {
            // 畫面端固定對映 tree 的 fb0；recovery 樹的 fb0 連過去同一份，
            // TWRP 的 minui 畫進來、宿主畫面讀同一份。
            File(paths.tree, "dev/graphics").mkdirs()
            val fb = File(dev, "graphics/fb0")
            if (fb.exists() || sys.isSymlink(fb)) sys.deleteTree(fb)
            sys.symlink("../../../tree/dev/graphics/fb0", fb)
            // 部分 minui 先開 /dev/graphics/fb0、失敗再試 /dev/fb0：
            // 兩名指向同一份，免得第二名落到主機 /dev 或 ENOENT 被判無螢幕。
            val fbAlt = File(dev, "fb0")
            if (fbAlt.exists() || sys.isSymlink(fbAlt)) sys.deleteTree(fbAlt)
            sys.symlink("graphics/fb0", fbAlt)
            // minui 若開得到 /dev/tty0 卻 KDSETMODE 失敗會放棄 graphics；
            // 沒有 tty0 它就跳過這步（AE 對照形狀）。dev 每場重建本來就
            // 沒有，這裡明刪防 ramdisk／fwinit 日後種回來。
            File(dev, "tty0").delete()
            // 分區掛載點連回客體樹的真分區（AE 形狀）：引擎的假
            // /proc/mounts 已宣稱 /system、/data、/cache 掛著，目錄卻是
            // 空的話 TWRP 找 /data/media 的主題／設定、/sdcard 的檔案
            // 全落空。只換「空的真目錄」：ramdisk 自帶檔案的（如
            // system/lib64 的 recovery 函式庫）與既有連結（如
            // sdcard -> /data/media/0）一律不動。相對連結宿主／客體
            // 兩邊都通（同 fb0 的形狀）。
            File(paths.tree, "data").mkdirs()
            File(paths.tree, "cache").mkdirs()
            paths.sdcard.mkdirs()
            for ((name, target) in listOf(
                "system" to "../tree/system",
                "data" to "../tree/data",
                "cache" to "../tree/cache",
                "sdcard" to "../sdcard",
                "external_sd" to "../sdcard",
            )) {
                val link = File(tree, name)
                val targetFile = File(tree, target).canonicalFile
                if (!targetFile.isDirectory) {
                    link.mkdirs()
                } else if (!sys.isSymlink(link) && link.isDirectory && !hasFiles(link)) {
                    sys.deleteTree(link)
                    sys.symlink(target, link)
                } else if (!link.exists() && !sys.isSymlink(link)) {
                    sys.symlink(target, link)
                }
            }
            File(tree, "recovery").mkdirs()
            // fstab 指的 block 節點先種空檔：沒有節點時 init 報
            // "error opening block device .../recovery"、TWRP 分區掃描
            // 對每個分區 wait_for_file 輪詢（AE stubBlockDevices 形狀）。
            // by-name 與 bootdevice/by-name 兩種寫法都種（原廠
            // recovery.fstab 多半用後者、我們種的表用前者）。
            for (dir in listOf("block/by-name", "block/bootdevice/by-name")) {
                val d = File(dev, dir).apply { mkdirs() }
                for (part in listOf("system", "userdata", "cache", "recovery", "boot")) {
                    File(d, part).createNewFile()
                }
            }
            // TWRP 主題密度與 recovery 旗標（AE 形狀）：ramdisk 的
            // default.prop 缺 ro.sf.lcd_density 時主題／字型縮放拿到
            // 0；只補缺的鍵、不覆蓋 ramdisk 自帶值，連結檔不穿過去寫。
            val defProp = File(tree, "default.prop")
            if (!sys.isSymlink(defProp)) {
                val existing = if (defProp.isFile) defProp.readText() else ""
                val sb = StringBuilder(existing)
                if (existing.isNotEmpty() && !existing.endsWith("\n")) sb.append('\n')
                if (!existing.contains("ro.sf.lcd_density=")) {
                    val density = if (info.density > 0) info.density else profile.density
                    sb.append("ro.sf.lcd_density=").append(density).append('\n')
                }
                if (!existing.contains("ro.twrp.boot=")) sb.append("ro.twrp.boot=1\n")
                if (!existing.contains("ro.boot.recovery=")) sb.append("ro.boot.recovery=1\n")
                if (sb.toString() != existing) defProp.writeText(sb.toString())
            }
            // ro.hardware=retrobox 使 init import init.recovery.retrobox.rc、
            // 讀 fstab.retrobox，TWRP 的 set_permissive 服務跑 /sbin/permissive.sh；
            // 原廠 ramdisk 沒有這批，缺件時 TWRP 起來約 0.3 秒就 abort 重拉。
            // fstab.retrobox 與 permissive.sh 是我們種的（retrobox 是自家
            // hardware 名，ramdisk 不會有同名真檔）：內容跟現行版本不符就是
            // 舊版種的陳舊檔，一律強制更新，不做「存在就不覆蓋」。
            // import 的 rc（logd/ldconfig/mksh/vold_decrypt）可能是 ramdisk
            // 真檔，只在缺件時補空檔、不覆蓋。
            for (rc in listOf("init.recovery.retrobox.rc", "init.recovery.logd.rc",
                    "init.recovery.ldconfig.rc", "init.recovery.mksh.rc",
                    "init.recovery.vold_decrypt.rc")) {
                val f = File(tree, rc)
                if (!f.exists()) {
                    if (sys.isSymlink(f)) sys.deleteTree(f)
                    f.writeText("# seeded by RetroBox: ro.hardware=retrobox\n")
                }
            }
            val fstabText =
                "/dev/block/by-name/system /system ext4 ro wait\n" +
                "/dev/block/by-name/userdata /data ext4 nosuid,nodev,noatime wait,check\n" +
                "/dev/block/by-name/cache /cache ext4 nosuid,nodev,noatime wait,check\n" +
                "/dev/block/by-name/recovery /recovery emmc defaults defaults\n"
            val fstab = File(tree, "fstab.retrobox")
            if (sys.isSymlink(fstab) || !fstab.isFile || fstab.readText() != fstabText) {
                if (sys.isSymlink(fstab) || fstab.isDirectory) sys.deleteTree(fstab)
                fstab.writeText(fstabText)
            }
            val sbin = File(tree, "sbin").apply { mkdirs() }
            // permissive.sh 的 interpreter 是 /sbin/sh，但這份 TWRP ramdisk
            // 沒有它，init 拉 set_permissive 就因 interpreter 不存在失敗。
            // 找 ramdisk 裡實際存在的 shell 補 /sbin/sh 相對連結（相對路徑
            // 宿主／客體兩邊都通；busybox/toybox 靠 argv0=sh 分派 applet）。
            // 已有真檔或指向存在目標的連結不動；斷鏈刪掉重種。
            val sh = File(sbin, "sh")
            if (!sh.isFile) {
                if (sys.isSymlink(sh) || sh.exists()) sys.deleteTree(sh)
                val shell = listOf(
                    "mksh" to "sbin/mksh",
                    "busybox" to "sbin/busybox",
                    "toybox" to "sbin/toybox",
                    "ash" to "sbin/ash",
                    "bash" to "sbin/bash",
                    "../system/bin/sh" to "system/bin/sh",
                    "../system/bin/mksh" to "system/bin/mksh",
                    "../bin/sh" to "bin/sh",
                ).firstOrNull { (_, guest) -> File(tree, guest).isFile }
                if (shell != null) sys.symlink(shell.first, sh)
            }
            val permissive = File(sbin, "permissive.sh")
            val permissiveText = "#!/sbin/sh\nexit 0\n"
            fun seedPermissiveScript() {
                if (sys.isSymlink(permissive) || !permissive.isFile ||
                        permissive.readText() != permissiveText) {
                    if (sys.isSymlink(permissive) || permissive.isDirectory) {
                        sys.deleteTree(permissive)
                    }
                    permissive.writeText(permissiveText)
                }
            }
            if (sh.isFile) {
                seedPermissiveScript()
            } else {
                // 連一個 shell 都找不到：permissive.sh 改連 true 本體，
                // init 直接 exec 它就 exit 0，不經 interpreter；
                // 連 true 都沒有才退回種腳本（diag 的 sbin/sh: missing 會現形）。
                val trueBin = listOf(
                    "true" to "sbin/true",
                    "../system/bin/true" to "system/bin/true",
                    "../bin/true" to "bin/true",
                ).firstOrNull { (_, guest) -> File(tree, guest).isFile }
                if (trueBin == null) {
                    seedPermissiveScript()
                } else if (sys.readlink(permissive.path) != trueBin.first) {
                    if (sys.isSymlink(permissive) || permissive.exists()) {
                        sys.deleteTree(permissive)
                    }
                    sys.symlink(trueBin.first, permissive)
                }
            }
            if (permissive.isFile) permissive.setExecutable(true, false)
            // etc/twrp.fstab 缺件時 TWRP 分區表為空；種最小表對映樹目錄。
            val etc = File(tree, "etc").apply { mkdirs() }
            val twrpFstab = File(etc, "twrp.fstab")
            if (!twrpFstab.isFile) {
                twrpFstab.writeText(
                    "/system ext4 /dev/block/by-name/system\n" +
                    "/data ext4 /dev/block/by-name/userdata\n" +
                    "/cache ext4 /dev/block/by-name/cache\n" +
                    "/recovery emmc /dev/block/by-name/recovery\n"
                )
            }
            // etc/twrp.flags 缺件時種一份與上面 fstab 對齊的最小表：
            // TWRP 讀 flags 決定各分區的 display／backup／storage 屬性，
            // 缺檔時 /data 不被當儲存空間、主題與設定路徑跟著落空。
            // 只在缺件時種，不覆蓋 ramdisk 自帶的 flags。
            val twrpFlags = File(etc, "twrp.flags")
            if (!twrpFlags.isFile && !sys.isSymlink(twrpFlags)) {
                twrpFlags.writeText(
                    "/system ext4 /dev/block/by-name/system flags=display=\"System\";backup=1\n" +
                    "/data ext4 /dev/block/by-name/userdata flags=display=\"Data\";backup=1;storage;wipeingui\n" +
                    "/cache ext4 /dev/block/by-name/cache flags=display=\"Cache\";wipeingui\n" +
                    "/recovery emmc /dev/block/by-name/recovery flags=display=\"Recovery\";backup=1\n"
                )
            }
            // 直 exec 時沒有 init 種節點：補 null/zero/full/random/
            // urandom（bionic arc4random 要 urandom）、kmsg 連回
            // GUEST_KMSG（fwinit append 判定要目標等於該路徑）、
            // fd/stdin/out/err 連結、tmp/sideload/mnt/pts 目錄。
            // dev 每場重建，不怕陳舊。tty0 繼續不種（見上）。
            for (node in listOf("null", "zero", "full", "random", "urandom")) {
                val link = File(dev, node)
                if (!link.exists() && !sys.isSymlink(link)) {
                    runCatching { sys.symlink("/dev/$node", link) }
                }
            }
            val kmsgLink = File(dev, "kmsg")
            if (!kmsgLink.exists() && !sys.isSymlink(kmsgLink)) {
                runCatching { sys.symlink(File(paths.run, "kmsg.log").path, kmsgLink) }
            }
            for ((name, target) in listOf(
                "fd" to "/proc/self/fd",
                "stdin" to "fd/0", "stdout" to "fd/1", "stderr" to "fd/2",
            )) {
                val link = File(dev, name)
                if (!link.exists() && !sys.isSymlink(link)) {
                    runCatching { sys.symlink(target, link) }
                }
            }
            File(dev, "pts").mkdirs()
            // /dev/ashmem 節點本身也要在：引擎在 open 層攔截
            // /dev/ashmem 換成 memfd（guest_ashmem.c），但以名字
            // stat/access 的檢查（libcutils 或 minui 先探節點在不在）
            // 走的是樹，節點缺席就 ENOENT，跟「裝置不存在」同形。
            // 種空檔只供 stat/access，真正的 open 不會落到這個檔
            // （攔截排在路徑翻譯之前）；攔截若失效，開到空檔 ioctl
            // ENOTTY，跟缺節點一樣是誠實失敗、不假裝成功。
            // dev 每場重建，不怕陳舊。/dev/ion、/dev/__properties__
            // 不種：前者種了會讓 overlay 後端誤判裝置存在、後者
            // 種空檔會讓 bionic 對空 property area 做 mmap，兩者
            // 都比 ENOENT 更糟，維持缺席的誠實形狀。
            File(dev, "ashmem").createNewFile()
            for (d in listOf("tmp", "sideload", "mnt")) File(tree, d).mkdirs()
            // 舊 recovery.log 不冒充本場（AE 同形）。
            runCatching {
                RandomAccessFile(File(tree, "tmp/recovery.log"), "rw")
                    .use { it.setLength(0) }
            }
            seedTwresResources(tree)
        }
        paths.flip.writeBytes(ByteArray(16))
        paths.owners.createNewFile()

        if (!config.recoveryMode) {
            // 原生 8.0（sdk>=26）：客體 init／libc 開根目錄
            // /property_contexts，Treble 樹只有 plat/vendor 分拆檔、
            // 根目錄那份缺件時 openat ENOENT 直接 abort（Build 24
            // pc 0x4e9b4c）。QEMU 路不種：引擎那邊沒撞過，維持原樣。
            if (config.nativeMode && info.sdk >= 26) seedNativePropertyContexts()
            Tweaks.apply(paths.tree, sys, info, profile)
            Tweaks.writeSysNodes(paths.tree, config.cpus)
            writeDefaultProps()
        }
    }

    /** 目錄裡有沒有真檔案（連結也算內容）；不跟隨連結，防連結環。 */
    private fun hasFiles(dir: File, depth: Int = 0): Boolean {
        if (depth > 8) return true
        return dir.listFiles().orEmpty().any { f ->
            sys.isSymlink(f) || !f.isDirectory || hasFiles(f, depth + 1)
        }
    }

    /**
     * 舊版解包可能漏掉 twres 資源（cpio hardlink 只剩空檔、symlink 父目錄
     * 下的條目被跳過），splash.xml 在、字型／圖片不在，TWRP 就在
     * "Loading resources..." 後 abort。樹裡有 twres 但 splash 資源缺件時，
     * 用保存的 recovery.img 以現行解包器重建一次（install 先解到
     * recovery.new、成功才取代，失敗保留舊樹）。同一份映像只重建一次：
     * 映像本身就缺資源時不每場重解、也不洗掉 recovery.log 現場；
     * 用戶換上載新映像（長度／mtime 變）才再試。原廠 recovery 沒有
     * twres，不觸發。
     */
    private fun rebuildRecoveryTreeIfTwresBroken() {
        val image = paths.recoveryImage
        val twres = File(paths.recovery, "twres")
        if (!image.isFile || (!twres.exists() && !sys.isSymlink(twres))) return
        val splash = Recovery.resolveGuest(paths.recovery, "twres/splash.xml", sys)
        val broken = !splash.isFile ||
            Recovery.missingTwresResources(paths.recovery, sys, listOf("splash.xml")).isNotEmpty()
        if (!broken) return
        val marker = File(paths.root, "recovery-twres-rebuilt")
        val stamp = "${image.length()}:${image.lastModified()}"
        if (runCatching { marker.readText() }.getOrNull() == stamp) return
        runCatching { marker.writeText(stamp) }
        runCatching { Recovery.install(paths, sys, image.readBytes(), info.is64Bit) }
    }

    /**
     * 種齊 TWRP 主題缺的 twres 資源：splash／ui 宣告的字型與圖片若在
     * twres/fonts、twres/images 缺件或為空檔，從 recovery 樹其他位置
     * （res/、system/twres/ 等別名佈局）找同名檔複製進來；字型再找不到
     * 就用客體 system/fonts 的同名或 Roboto 字型頂上（FreeType 只認
     * TTF 本體，檔名照主題宣告）。到處都沒有的不捏造，留給 diag 清單
     * 明說缺哪件。另補 res -> twres 別名：舊 minui 路徑讀 /res，
     * ramdisk 只有 twres 時讓兩邊指向同一份。
     */
    private fun seedTwresResources(tree: File) {
        val twres = File(tree, "twres")
        val res = File(tree, "res")
        if (twres.isDirectory && !sys.isSymlink(twres) && !res.exists() && !sys.isSymlink(res)) {
            runCatching { sys.symlink("twres", res) }
        }
        for (rel in Recovery.missingTwresResources(tree, sys)) {
            val donor = findTwresDonor(tree, rel) ?: continue
            // 目的地父目錄先以客體語意解析連結（twres -> res 之類的
            // 別名佈局寫回它指的真目錄），不穿過連結寫到主機路徑，
            // 也不拆掉別名本身。
            val parent = Recovery.resolveGuest(tree, rel.substringBeforeLast('/'), sys)
            if (sys.isSymlink(parent)) continue
            parent.mkdirs()
            val dest = File(parent, rel.substringAfterLast('/'))
            if (sys.isSymlink(dest) || dest.exists()) sys.deleteTree(dest)
            runCatching { donor.copyTo(dest) }
        }
    }

    /** 在 recovery 樹（及客體 system 字型）找同名非空檔當 twres 缺件的來源。 */
    private fun findTwresDonor(tree: File, rel: String): File? {
        val base = rel.substringAfterLast('/')
        val candidates = listOf(
            "twres/fonts/$base", "twres/images/$base",
            "res/fonts/$base", "res/images/$base",
            "system/twres/fonts/$base", "system/twres/images/$base",
            "system/res/fonts/$base", "system/res/images/$base",
            "fonts/$base", "images/$base",
        )
        for (candidate in candidates) {
            if (candidate == rel) continue
            val f = Recovery.resolveGuest(tree, candidate, sys)
            if (f.isFile && f.length() > 0) return f
        }
        val skip = setOf("dev", "proc", "sys", "tmp", "data", "cache", "sdcard", "external_sd")
        tree.walkTopDown()
            .onEnter { dir -> dir == tree || (dir.name !in skip && !sys.isSymlink(dir)) }
            .forEach { f ->
                if (f.isFile && f.name == base && f.length() > 0 && !sys.isSymlink(f)) return f
            }
        if (rel.startsWith("twres/fonts/")) {
            val fonts = File(paths.tree, "system/fonts")
            val exact = File(fonts, base)
            if (exact.isFile && exact.length() > 0) return exact
            fonts.listFiles()
                ?.filter { it.isFile && it.length() > 0 && it.name.endsWith(".ttf") }
                ?.sortedBy { it.name }
                ?.firstOrNull { it.name.startsWith("Roboto") }
                ?.let { return it }
        }
        return null
    }

    /** 依韌體 ABI 選引擎：64 位元客體用 libqemu64.so，其餘用 libqemu.so。 */
    private fun engine(): File? = if (info.is64Bit) config.qemu64 else config.qemu

    /** 韌體 WiFi 驅動模組的名稱（libhardware_legacy 會在 /proc/modules 找它）。 */
    private fun wifiModule(): String {
        val modules = listOf(
            "system/lib/modules", "system/lib64/modules",
            "vendor/lib/modules", "vendor/lib64/modules",
        ).flatMap { d -> File(paths.tree, d).list()?.filter { it.endsWith(".ko") } ?: emptyList() }
        // 挑名字像 WiFi 的，不要隨便拿第一個 .ko：Tattoo 的模組
        // 目錄裡第一個未必是 tiwlan，名字對不上 libhardware_legacy
        // 在 /proc/modules 找不到就判 Failed to load Wi-Fi driver。
        val wifi = modules.firstOrNull { name ->
            listOf("wlan", "wifi", "bcm43", "ath", "ar6", "sd8", "dhd")
                .any { name.contains(it, ignoreCase = true) }
        }
        return (wifi ?: modules.firstOrNull())?.removeSuffix(".ko") ?: "bcm4329"
    }

    /**
     * 原生模式 sdk>=26 補根目錄 /property_contexts：Treble 樹把內容拆在
     * plat_property_contexts 與 vendor_property_contexts，根目錄那份
     * 不存在時客體 openat ENOENT abort。樹自帶非空真檔（或指向非空檔
     * 的連結）一律不動；缺件／空檔才從 plat 候選找第一份非空的種，
     * vendor 候選有就接在後面（補換行分隔）。種出來的檔首行帶
     * seeded by RetroBox 標記，之後每場只刷新帶標記的檔（plat/vendor
     * 內容更新跟得上），真檔永遠不覆蓋。候選全缺就留缺、不捏造內容：
     * 捏一份假 contexts 只會把 abort 換成更難查的 selabel 錯配。
     */
    private fun seedNativePropertyContexts() {
        val tree = paths.tree
        val dest = File(tree, "property_contexts")
        if (sys.isSymlink(dest)) {
            // 連結指向樹內非空檔：客體開得到，不動連結也不動目標。
            // 斷鏈／指向空檔等於缺件：拆連結、下面種真檔（不穿連結
            // 寫，絕對連結在宿主眼裡指主機路徑）。
            val resolved = Recovery.resolveGuest(tree, "property_contexts", sys)
            if (resolved.isFile && resolved.length() > 0) return
            sys.deleteTree(dest)
        } else if (dest.isDirectory) {
            // 空目錄佔位拆掉種檔；裡面有東西的不碰（不是我們種的形狀）。
            if (!dest.list().isNullOrEmpty()) return
            sys.deleteTree(dest)
        } else if (dest.isFile && dest.length() > 0) {
            // 非空真檔不動；只有我們種的（首行標記）才往下刷新。
            val first = runCatching {
                dest.bufferedReader().use { it.readLine() }
            }.getOrNull()
            if (first == null || !first.startsWith(PROPERTY_CONTEXTS_MARKER)) return
        }
        val destCanon = dest.canonicalFile
        val used = HashSet<File>()
        fun candidate(rel: String): File? {
            // 逐段以客體語意解析連結（/system/vendor -> /vendor 這類
            // 絕對連結指回樹根），再以 canonical 確認沒逃出樹外：
            // 解析完還掛著連結（連結環）或指到樹外的候選一律不用。
            val f = Recovery.resolveGuest(tree, rel, sys)
            if (sys.isSymlink(f) || !f.isFile || f.length() == 0L) return null
            val canon = f.canonicalFile
            val treeCanon = tree.canonicalFile
            if (canon.path != treeCanon.path &&
                !canon.path.startsWith(treeCanon.path + File.separator)) return null
            // 候選解析回目的地本身（plat 連到 /property_contexts）或
            // 與已用來源同一份（vendor 兩處佈局同檔）：跳過，免得
            // 刷新時把種檔內容再疊一層、或 vendor 條目重複兩遍。
            if (canon == destCanon || !used.add(canon)) return null
            return f
        }
        val plat = listOf(
            "plat_property_contexts",
            "system/etc/selinux/plat_property_contexts",
            "system/etc/selinux/property_contexts",
        ).firstNotNullOfOrNull { candidate(it) } ?: return
        val out = StringBuilder()
        out.append(PROPERTY_CONTEXTS_MARKER)
            .append(": /property_contexts from plat+vendor (native sdk>=26)\n")
        out.append(plat.readText())
        for (rel in listOf(
            "vendor_property_contexts",
            "vendor/etc/selinux/vendor_property_contexts",
            "vendor/etc/selinux/property_contexts",
            "system/vendor/etc/selinux/vendor_property_contexts",
            "system/vendor/etc/selinux/property_contexts",
        )) {
            val vendor = candidate(rel) ?: continue
            if (!out.endsWith("\n")) out.append('\n')
            out.append(vendor.readText())
        }
        if (!out.endsWith("\n")) out.append('\n')
        val text = out.toString()
        // 內容沒變不重寫（免每場動 mtime）；刷新找不到 plat 時上面
        // 已 return，舊種檔原樣留著，總比退回 ENOENT 好。
        if (!dest.isFile || dest.readText() != text) dest.writeText(text)
    }

    /**
     * 螢幕密度、啟動設定的屬性，以及主機的時區與語言（客體第一次開機時採用，
     * 之後以客體自己的設定為準）。default.prop 最先載入，蓋過 build.prop。
     */
    private fun writeDefaultProps() {
        val f = File(paths.tree, "default.prop")
        val extra = LinkedHashMap<String, String>()
        extra["ro.sf.lcd_density"] = info.density.toString()
        extra.putAll(profile.props)
        config.timeZone?.let { extra["persist.sys.timezone"] = it }
        config.language?.let { extra["persist.sys.language"] = it }
        config.country?.let { extra["persist.sys.country"] = it }
        val lines = if (f.isFile) f.readLines().filterNot { it.substringBefore('=') in extra } else emptyList()
        f.writeText((lines + extra.map { "${it.key}=${it.value}" }).joinToString("\n", postfix = "\n"))
    }

    private fun monitor(onStopped: (StopReason, String) -> Unit) {
        var ticks = 0
        val reboot = File(paths.run, "reboot.log")
        var result: Pair<StopReason, String>? = null
        val screenPower = screen
        while (result == null) {
            Thread.sleep(200)
            if (stopping) {
                result = StopReason.REQUESTED to ""
                break
            }
            val b = binderd
            val p = init
            val g = renderer
            if (g != null && !alive(g)) result = StopReason.CRASHED to "GPU 渲染器結束（${g.exitValue()}），可到設定關閉 GPU 加速"
            else if (b != null && !alive(b)) result = StopReason.CRASHED to "binderd 結束（${b.exitValue()}）"
            else if (p != null && !alive(p)) {
                // init 本體死亡入誌：exitValue>128 是 128+signal
                // （159=SIGSYS），寫進 init.out 尾巴，diag 不用靠
                // info.txt 的一句話猜死因；pc 在 rbself FAULT/
                // SIGSYS host-pc death 行（native/runner/rbself.c）。
                val code = p.exitValue()
                runCatching {
                    File(paths.run, "init.out").appendText(
                        "retrobox: init process exited code=$code" +
                            if (code > 128) " signal=${code - 128}\n" else "\n"
                    )
                }
                result = StopReason.CRASHED to
                    (if (config.recoveryMode) "recovery 結束（$code）"
                     else "init 結束（$code）")
            }
            else if (reboot.length() > 0) result = parseReboot(reboot.readText())
            runCatching { screenPower?.poll() }
            if (++ticks % 50 == 0) trimLogs()
        }
        runCatching { screenPower?.close() }
        if (result!!.first != StopReason.REQUESTED) stop()
        onStopped(result!!.first, result!!.second)
    }

    /** reboot.log 每行：「毫秒 pid 程式名 cmd(十六進位) 原因」。 */
    private fun parseReboot(text: String): Pair<StopReason, String>? {
        for (line in text.lines()) {
            val f = line.split(' ')
            if (f.size < 5) continue
            val why = f.drop(4).joinToString(" ").removePrefix("-")
            when (f[3].toLongOrNull(16)) {
                0x4321fedcL, 0xcdef0123L -> return StopReason.GUEST_POWER_OFF to why
                0x01234567L, 0xa1b2c3d4L -> return StopReason.GUEST_REBOOT to why
            }
        }
        return null
    }

    /** 客體的 /dev/log 在這裡是一般檔案（不是環狀緩衝區），定期清掉避免無限長大。 */
    private fun trimLogs() {
        val files = listOf(File(paths.tree, "dev/log"), paths.run).flatMap { it.listFiles()?.toList() ?: emptyList() }
        for (f in files) {
            if (f.isFile && f.length() > MAX_LOG && f.name != "reboot.log" && f.name != "init.out") {
                runCatching { RandomAccessFile(f, "rw").use { it.setLength(0) } }
            }
        }
    }

    /** 把子行程輸出寫進檔案（Android 7.1 沒有 ProcessBuilder.redirectOutput）。 */
    private fun pump(input: InputStream, file: File, limit: Long = MAX_LOG) {
        thread(isDaemon = true) {
            runCatching {
                file.outputStream().use { out ->
                    var total = 0L
                    val buf = ByteArray(4096)
                    while (true) {
                        val n = input.read(buf)
                        if (n < 0) break
                        if (total < limit) {
                            out.write(buf, 0, n)
                            total += n
                        }
                    }
                }
            }
        }
    }

    private fun alive(p: Process): Boolean = try {
        p.exitValue()
        false
    } catch (e: IllegalThreadStateException) {
        true
    }

    /** 結束這套客體的所有行程（其他正在執行的客體不受影響）。 */
    fun killAll() {
        // nativeRunner 也要列：原生客體行程全是 librbself.so，漏了它
        // stop()/monitor 收尾時原生行程成孤兒繼續跑（還握著 init.out 管道）。
        val names = setOfNotNull(config.qemu.name, config.qemu64?.name, config.binderd.name, config.radiod?.name, config.gpu?.renderer?.name, config.nativeRunner?.name)
        GuestProcesses.kill(sys, names, listOf(paths))
    }

    private companion object {
        const val MAX_LOG = 4L shl 20
        // init.out 全文保留進 diag：8.0 死因在全文裡，trimLogs
        // 清零與 pump 4MB 封頂曾讓 diag 只剩 exit 一行。
        const val MAX_INIT_LOG = 16L shl 20
        const val PROPERTY_CONTEXTS_MARKER = "# seeded by RetroBox"
    }
}
