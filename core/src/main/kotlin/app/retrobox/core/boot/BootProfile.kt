package app.retrobox.core.boot

/**
 * 一個 Android 版本（或版本區間）的啟動設定，由 `resources/app/retrobox/profiles/` 的
 * 設定檔解析而來。格式說明見同一個資料夾的 FORMAT.md。
 *
 * 所有與版本有關的行為都放在設定檔裡，程式碼只照著設定檔做，不寫版本判斷。
 */
class BootProfile private constructor(
    /** 設定檔名稱（不含副檔名），例如 `android-2.3`。 */
    val id: String,
    private val values: LinkedHashMap<String, String>,
) {
    val name: String get() = values["profile.name"] ?: id
    val sdk: IntRange get() = parseRange(values["profile.sdk"] ?: throw ProfileException("$id：缺少 [profile] sdk"))

    /** 廠商×版本檔的廠商（正規化）；版本檔為空。 */
    val vendor: String get() = values["profile.vendor"] ?: ""

    /** 實際開機到桌面驗證過。 */
    val tested: Boolean get() = flag("profile.tested")

    // ---- 螢幕（韌體沒有宣告 ro.sf.lcd_density 時使用） ----
    val width: Int get() = int("display.width") ?: 480
    val height: Int get() = int("display.height") ?: 800
    val density: Int get() = int("display.density") ?: 240
    val gpu: Boolean get() = flag("display.gpu")

    /** 一律用本設定的尺寸，不依韌體密度推算（平板版本）。 */
    val fixedSize: Boolean get() = flag("display.fixed-size")

    /**
     * 把 `/sys/power/wait_for_fb_sleep`、`wait_for_fb_wake` 建成具名管道，由主機在螢幕開關時寫入
     * （螢幕關掉後 SurfaceFlinger 要等這個節點才會恢復繪製）。預設開。
     *
     * 4.2 起改用 libsuspend：開機時**同步**讀 `wait_for_fb_wake`，實機在螢幕已亮時立刻回 `awake`，
     * 管道沒有資料就永遠不回來，`PowerManagerService.init()` 卡死、桌面永不啟動。這些版本設成
     * `false`，交給引擎內建的假節點（sleep 永眠、wake 立刻回 `awake`）。
     */
    val screenWait: Boolean get() = values["display.screen-wait"] != "false"

    // ---- 引擎 ----
    /** 傳給引擎的 `GUEST_*` 環境變數。 */
    val engineEnv: Map<String, String> get() = section("engine")

    /** 加到 default.prop 的系統屬性。 */
    val props: Map<String, String> get() = section("prop")

    // ---- system/ 與 ramdisk 的調整 ----
    val softwareEgl: Boolean get() = values["system.egl"] == "software"
    val keepHal: List<String> get() = list("system.keep-hal")

    /**
     * 要補進 `system/lib/hw`（64 位元 `system/lib64/hw`）的 HAL 前綴。
     * HAL 可能只住在 `system/vendor/lib/hw`：keep-hal 把它留在原地，
     * 但 libhardware 只搜尋 `/system/lib/hw` 與 `/vendor/lib/hw`，
     * 客體的 `/vendor` 連結不保證指到 `system/vendor`（ramdisk 已有
     * vendor 目錄／連結時 init 的 symlink 會失敗），框架眼裡 HAL
     * 還是缺的。列在這裡的前綴，Tweaks 會把 vendor 那份複製一份
     * 到 system 的 hw 目錄（那裡已有同前綴檔案時不動）。
     */
    val exposeHal: List<String> get() = list("system.expose-hal")

    /**
     * 裝自家軟體 keymaster（`keystore.retrobox.so`，keymaster 0.x 介面，
     * 4.2–4.4 的 keystore 守護行程用）並停用原廠 TEE 變體模組：
     * 平台變體（如 `keystore.msm8960.so`）開 `/dev/qseecom` 失敗，
     * 守護行程 exit 1 被 init 反覆重拉，`android.security.keystore`
     * 永遠不註冊。見 KeystoreHal。
     */
    val softwareKeystore: Boolean get() = flag("system.keystore-software")

    /**
     * 裝自家假 sensors HAL（`sensors.retrobox.so`，Donut 世代介面）。
     * HTC 1.6 原廠 sensors.bahamas.so 被 keep-hal 清掉，SensorService
     * 載不到模組、system_server signal 11 重拉（diag 20261227-1657）。
     * 見 SensorsHal。
     */
    val softwareSensors: Boolean get() = flag("system.sensors-software")
    val deletePaths: List<String> get() = list("system.delete")
    val launcher2d: Boolean get() = flag("system.launcher-2d")
    val staticWallpaper: Boolean get() = flag("system.static-wallpaper")
    val patches: List<String> get() = list("system.patch")

    // ---- init ----
    /** 要加上 `disabled` 的服務。 */
    val disableServices: List<String> get() = list("init.disable")

    /** 要從原廠 rc 移除的服務（本設定檔定義的同名服務會自動移除）。 */
    val removeServices: List<String> get() = list("init.remove") + definedServices()

    /** 原廠 rc 的指令改寫：整行相等時替換。 */
    val rewrites: Map<String, String>
        get() = lines("init.rewrite").associate { rule ->
            val (from, to) = rule.split("=>", limit = 2).also {
                if (it.size != 2) throw ProfileException("$id：rewrite 格式應為「原指令 => 新指令」：$rule")
            }
            from.trim() to to.trim()
        }

    /** 組成 `/init.retrobox.rc` 的片段：基本、Wi-Fi、行動網路、藍牙。 */
    val initRc: String
        get() = INIT_SECTIONS.mapNotNull { values["$it.init"]?.trim('\n') }
            .joinToString("\n\n", prefix = "# RetroBox 啟動設定：$id（$name）\n\n", postfix = "\n")

    // ---- Wi-Fi ----
    /** `wpa_supplicant`：由 radiod 扮演；`none`：不提供 Wi-Fi。 */
    val wifiMode: String get() = values["wifi.mode"] ?: "none"

    /** radiod 監聽的 `/dev/socket/<名稱>`（客體的 wpa_ctrl 連到這裡）。 */
    val wpaSocket: String get() = values["wifi.socket"] ?: "wpa_eth0"

    // ---- 行動網路 ----
    /** RIL 協定版本；null = 不扮演數據機。 */
    val rilVersion: Int? get() = int("telephony.ril")

    /** 測試 SIM 的 MCC+MNC。 */
    val plmn: String get() = (values["telephony.plmn"] ?: "00101").also {
        if (!it.matches(Regex("\\d{5,6}"))) throw ProfileException("$id：telephony.plmn 應為 5 或 6 位數字（寫的是 $it）")
    }

    /** QUERY_AVAILABLE_NETWORKS 每 operator 的字串欄數；AOSP 4、HTC 5。 */
    val availableNetworkFields: Int get() = (int("telephony.available-networks-fields") ?: 4).also {
        if (it != 4 && it != 5) throw ProfileException("$id：telephony.available-networks-fields 只能是 4 或 5（寫的是 $it）")
    }

    /** 加進 apns-conf.xml 的測試 APN；`@MCC@`、`@MNC@` 換成 [plmn] 的內容。 */
    val apn: String? get() = values["telephony.apn"]?.trim()?.takeIf { it.isNotEmpty() }
        ?.replace("@MCC@", plmn.take(3))?.replace("@MNC@", plmn.drop(3))

    // ---- 藍牙 ----
    /** `bluez`：由 radiod 扮演 BlueZ；`none`：不提供藍牙（4.2 起是 Bluedroid）。 */
    val bluetoothMode: String get() = values["bluetooth.mode"] ?: "none"

    /** 要寫進客體樹的檔案（相對路徑 → 內容）。 */
    val files: Map<String, String> get() = section("files")

    private fun definedServices(): List<String> = INIT_SECTIONS.flatMap { s ->
        (values["$s.init"] ?: "").lines().mapNotNull { line ->
            line.takeIf { it.startsWith("service ") }?.split(' ')?.getOrNull(1)
        }
    }

    private fun flag(key: String): Boolean = when (val v = values[key]) {
        null, "false" -> false
        "true" -> true
        else -> throw ProfileException("$id：$key 只能是 true 或 false（寫的是 $v）")
    }

    private fun int(key: String): Int? = values[key]?.let {
        it.toIntOrNull() ?: throw ProfileException("$id：$key 應為整數（寫的是 $it）")
    }

    private fun list(key: String): List<String> = (values[key] ?: "").split(' ', '\n').filter { it.isNotBlank() }

    private fun lines(key: String): List<String> = (values[key] ?: "").lines().filter { it.isNotBlank() }

    private fun section(name: String): Map<String, String> {
        val prefix = "$name."
        return values.entries.filter { it.key.startsWith(prefix) }
            .associate { it.key.removePrefix(prefix) to it.value }
    }

    override fun toString() = "$id（$name，API ${sdk.first}–${sdk.last}）"

    companion object {
        private val INIT_SECTIONS = listOf("init", "wifi", "telephony", "bluetooth")

        /** 允許的區段；其他一律視為打錯字。 */
        private val SECTIONS = setOf(
            "profile", "display", "engine", "prop", "system", "init", "wifi", "telephony", "bluetooth", "files",
        )

        /**
         * 解析設定檔。[read] 依名稱回傳另一個設定檔的內容（給 `include` 用）。
         */
        fun parse(id: String, read: (String) -> String): BootProfile {
            val values = LinkedHashMap<String, String>()
            parseInto(id, read, values, mutableSetOf())
            return BootProfile(id, values)
        }

        private fun parseInto(id: String, read: (String) -> String, out: LinkedHashMap<String, String>, seen: MutableSet<String>) {
            if (!seen.add(id)) throw ProfileException("$id：include 循環")
            val lines = read(id).lines()
            var section: String? = null
            var i = 0
            fun fail(message: String): Nothing = throw ProfileException("$id.profile 第 ${i + 1} 行：$message")
            while (i < lines.size) {
                val line = lines[i].trim()
                when {
                    line.isEmpty() || line.startsWith("#") -> Unit
                    line.startsWith("include ") -> parseInto(line.removePrefix("include ").trim(), read, out, seen)
                    line.startsWith("[") && line.endsWith("]") -> {
                        section = line.substring(1, line.length - 1).trim()
                        if (section !in SECTIONS) fail("未知的區段 [$section]")
                    }
                    else -> {
                        val name = section ?: fail("要先有 [區段]")
                        val heredoc = HEREDOC.matchEntire(line)
                        val assign = ASSIGN.matchEntire(line)
                        val key: String
                        val append: Boolean
                        val value: String
                        if (heredoc != null) {
                            key = heredoc.groupValues[1]
                            append = heredoc.groupValues[2] == "+"
                            val end = heredoc.groupValues[3]
                            val body = StringBuilder()
                            var j = i + 1
                            while (j < lines.size && lines[j].trimEnd() != end) body.append(lines[j++]).append('\n')
                            if (j >= lines.size) fail("找不到結束標記 $end")
                            i = j
                            value = body.toString()
                        } else if (assign != null) {
                            key = assign.groupValues[1]
                            append = assign.groupValues[2] == "+"
                            value = assign.groupValues[3].trim()
                        } else {
                            fail("看不懂：$line")
                        }
                        val full = "$name.$key"
                        val old = out[full]
                        out[full] = if (append && old != null) {
                            if (old.endsWith("\n") || value.contains('\n')) old.trimEnd('\n') + "\n" + value
                            else "$old\n$value"
                        } else {
                            value
                        }
                    }
                }
                i++
            }
        }

        /** `key <<END`、`key = <<END`、`key += <<END`。 */
        private val HEREDOC = Regex("""^([A-Za-z0-9_./-]+)\s*(?:(\+)?=)?\s*<<\s*([A-Z_]+)$""")
        private val ASSIGN = Regex("""^([A-Za-z0-9_./-]+)\s*(\+)?=(.*)$""")

        private fun parseRange(text: String): IntRange {
            val parts = text.split('-').map { it.trim().toIntOrNull() ?: throw ProfileException("sdk 範圍格式錯誤：$text") }
            return parts.first()..parts.last()
        }
    }
}

class ProfileException(message: String) : RuntimeException(message)
