package app.retrobox.core

import app.retrobox.core.boot.BootProfile
import app.retrobox.core.boot.BootProfiles
import java.io.File
import java.util.Properties

data class FirmwareInfo(
    val model: String,
    val release: String,
    val sdk: Int,
    val build: String,
    val abi: String,
    /** 0 = 韌體沒有宣告，匯入時由啟動設定決定。 */
    val density: Int,
    /** 虛擬螢幕解析度。 */
    val width: Int = defaultWidth(density),
    val height: Int = defaultHeight(density),
    /** 原生模式（arm64 主機原生執行，不經 QEMU 翻譯）。每套客體各自的設定。 */
    val nativeMode: Boolean = false,
    val proxy: Boolean = false,
    /** 廠商（ro.product.brand/manufacturer 正規化）；廠商×版本分檔挑檔用。 */
    val vendor: String = "",
    /** 品牌（ro.product.brand 正規化）；ADP1 manufacturer=HTC、brand=google，
     *  只看 manufacturer 會挑不到 google 檔（diag 20261227-1537 guest-touch.kl 沒載入）。 */
    val brand: String = "",
) {
    /** 64 位元 ARM 客體（Android 8.0 起的原廠／SDK 映像）。 */
    val is64Bit: Boolean get() = abi == "arm64-v8a"

    /** 這個版本的啟動設定；null = 不支援的版本。 */
    val profile: BootProfile? get() = BootProfiles.forSdk(sdk, vendor, brand)

    /** 這個版本系列實際開機到桌面驗證過。 */
    val tested: Boolean get() = profile?.tested == true

    /** 依啟動設定決定螢幕：韌體有宣告密度就依密度推算尺寸（平板版本除外）。 */
    fun withDisplay(profile: BootProfile): FirmwareInfo {
        val dpi = if (density > 0) density else profile.density
        return if (density > 0 && !profile.fixedSize) {
            copy(density = dpi, width = defaultWidth(dpi), height = defaultHeight(dpi))
        } else {
            copy(density = dpi, width = profile.width, height = profile.height)
        }
    }

    fun save(file: File) {
        val p = Properties()
        p.setProperty("model", model)
        p.setProperty("release", release)
        p.setProperty("sdk", sdk.toString())
        p.setProperty("build", build)
        p.setProperty("abi", abi)
        p.setProperty("density", density.toString())
        p.setProperty("width", width.toString())
        p.setProperty("height", height.toString())
        p.setProperty("native", nativeMode.toString())
        p.setProperty("proxy", proxy.toString())
        p.setProperty("vendor", vendor)
        p.setProperty("brand", brand)
        file.outputStream().use { p.store(it, "RetroBox firmware") }
    }

    companion object {
        /** 我們能跑的客體 ABI：32 位元 armeabi 與 64 位元 arm64-v8a。 */
        val SUPPORTED_ABIS = setOf("armeabi", "armeabi-v7a", "arm64-v8a")

        // ldpi（120）是 QVGA 世代（HTC Tattoo 240x320）：給 HVGA
        // 尺寸 Sense 版面與固定寬鍵盤全溢出（20261227 截圖底欄
        // 被擠、鍵盤右邊白塊正好 80px）。
        private fun defaultWidth(density: Int) =
            if (density in 1..120) 240 else if (density <= 160) 320 else if (density <= 240) 480 else 720
        private fun defaultHeight(density: Int) =
            if (density in 1..120) 320 else if (density <= 160) 480 else if (density <= 240) 800 else 1280

        fun load(file: File): FirmwareInfo? {
            if (!file.isFile) return null
            val p = Properties()
            file.inputStream().use { p.load(it) }
            val density = p.getProperty("density", "240").toIntOrNull() ?: 240
            return FirmwareInfo(
                p.getProperty("model", "?"),
                p.getProperty("release", "?"),
                p.getProperty("sdk", "0").toIntOrNull() ?: 0,
                p.getProperty("build", "?"),
                p.getProperty("abi", "?"),
                density,
                p.getProperty("width")?.toIntOrNull() ?: defaultWidth(density),
                p.getProperty("height")?.toIntOrNull() ?: defaultHeight(density),
                p.getProperty("native", "false").toBoolean(),
                p.getProperty("proxy", "false").toBoolean(),
                p.getProperty("vendor", ""),
                p.getProperty("brand", ""),
            )
        }

        /**
         * 廠商名正規化：小寫、取第一段英數。
         * HTC Tattoo brand=htc_wwe，舊寫法把底線刪掉變 htcwwe，
         * 跟 htc 檔對不上、廠商檔整份沒套（diag 20261227-1518）。
         */
        fun normalizeVendor(raw: String): String =
            raw.lowercase().split(Regex("[^a-z0-9]+")).firstOrNull { it.isNotEmpty() } ?: ""

        fun parseBuildProp(text: String): FirmwareInfo {
            val map = text.lineSequence()
                .map { it.trim() }
                .filter { !it.startsWith("#") && it.contains('=') }
                // HTC Tattoo 的 build.prop 寫「ro.sf.lcd_density = 120」
                // （等號兩邊有空格）：鍵不 trim 就對不上、密度被當未
                // 宣告退回 profile 的 160，QVGA 客體被開成 HVGA。
                .associate { it.substringBefore('=').trim() to it.substringAfter('=').trim() }
            return FirmwareInfo(
                model = map["ro.product.model"] ?: "?",
                release = map["ro.build.version.release"] ?: "?",
                sdk = map["ro.build.version.sdk"]?.toIntOrNull() ?: 0,
                build = map["ro.build.id"] ?: map["ro.build.display.id"] ?: "?",
                abi = map["ro.product.cpu.abi"] ?: "?",
                density = map["ro.sf.lcd_density"]?.toIntOrNull() ?: 0,
                // manufacturer 優先：HTC 的 manufacturer=HTC，
                // brand 是 htc_wwe 這種地區形狀。
                vendor = normalizeVendor(map["ro.product.manufacturer"] ?: map["ro.product.brand"] ?: ""),
                // ADP1（Android Dev Phone 1）是 HTC 代工、Google 品牌，
                // build.prop 的 brand 不保證寫 google（diag
                // 20261227-1557 guest-touch.kl 仍沒載入）；機型明寫
                // Dev Phone 就認 google 品牌，廠商×版本檔才挑得到。
                brand = if ((map["ro.product.model"] ?: "").contains("Dev Phone", ignoreCase = true)) {
                    "google"
                } else {
                    normalizeVendor(map["ro.product.brand"] ?: "")
                },
            )
        }
    }
}
