package app.retrobox.core.boot

/** 內建的啟動設定檔（resources/app/retrobox/profiles 裡的 .profile）。 */
object BootProfiles {
    /** 版本檔；共用片段由版本檔 include。新增版本時在這裡加上檔名。 */
    private val VERSIONS = listOf(
        "android-1.0-1.5", "android-1.x", "android-2.0-2.2", "android-2.3", "android-3.x", "android-4.0", "android-4.1",
        "android-4.2", "android-4.3-4.4", "android-5.x", "android-6.0", "android-7.x", "android-8.0",
    )

    /**
     * 廠商×版本分檔（永帥 2026-12-27 定版）：各廠映像處理不一樣就
     * 分別建檔，版本也分開，不跨廠跨版共用修補。檔名
     * `<vendor>-android-<版本>`，內容先 include 對應版本檔再寫該廠
     * 該版差異；[profile] vendor 寫正規化廠商名、sdk 寫涵蓋範圍。
     * 匯入挑檔順序：廠商×版本檔 → 版本檔；挑不到廠商檔就用版本檔，
     * 不硬套別家修補。新增廠商版本檔時把檔名加進這裡。
     */
    private val VENDOR_VERSIONS = listOf(
        "google-android-1.1", "htc-android-1.6", "samsung-android-2.3",
    )

    val all: List<BootProfile> by lazy { VERSIONS.map { BootProfile.parse(it, ::read) } }
    private val vendorAll: List<BootProfile> by lazy {
        VENDOR_VERSIONS.map { BootProfile.parse(it, ::read) }
    }

    /** 對應 sdk 的設定；有廠商×版本檔就用它，沒有退回版本檔。 */
    fun forSdk(sdk: Int, vendor: String = "", brand: String = ""): BootProfile? {
        // manufacturer 與 brand 都試：ADP1 是 HTC 代工、google 品牌，
        // 只試 manufacturer 挑不到 google-android-1.1。
        for (v in listOf(vendor, brand)) {
            if (v.isNotEmpty()) {
                vendorAll.firstOrNull { it.vendor == v && sdk in it.sdk }?.let { return it }
            }
        }
        return all.firstOrNull { sdk in it.sdk }
    }

    private fun read(id: String): String {
        val path = "/app/retrobox/profiles/$id.profile"
        val stream = BootProfiles::class.java.getResourceAsStream(path) ?: throw ProfileException("缺少設定檔 $path")
        return stream.bufferedReader(Charsets.UTF_8).use { it.readText() }
    }
}
