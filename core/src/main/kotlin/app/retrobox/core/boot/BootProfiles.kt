package app.retrobox.core.boot

/** 內建的啟動設定檔（resources/app/retrobox/profiles 裡的 .profile）。 */
object BootProfiles {
    /** 版本檔；共用片段由版本檔 include。新增版本時在這裡加上檔名。 */
    private val VERSIONS = listOf(
        "android-1.0-1.5", "android-1.x", "android-2.0-2.2", "android-2.3", "android-3.x", "android-4.0", "android-4.1",
        "android-4.2", "android-4.3-4.4", "android-5.x", "android-6.0", "android-7.x", "android-8.0",
    )

    val all: List<BootProfile> by lazy { VERSIONS.map { BootProfile.parse(it, ::read) } }

    /** 對應 `ro.build.version.sdk` 的設定；沒有任何設定檔涵蓋時回傳 null（不支援的版本）。 */
    fun forSdk(sdk: Int): BootProfile? = all.firstOrNull { sdk in it.sdk }

    private fun read(id: String): String {
        val path = "/app/retrobox/profiles/$id.profile"
        val stream = BootProfiles::class.java.getResourceAsStream(path) ?: throw ProfileException("缺少設定檔 $path")
        return stream.bufferedReader(Charsets.UTF_8).use { it.readText() }
    }
}
