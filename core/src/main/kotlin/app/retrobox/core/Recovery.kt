package app.retrobox.core

import java.io.File
import java.io.IOException

/**
 * 恢復模式（段 0）：recovery ramdisk 解到獨立的 recovery 樹，開機時換樹拉它的
 * /init（QEMU 路）。App 不內建 recovery／TWRP 映像（省體積）：來源是匯入韌體時
 * 保留的 recovery.img、老三星那種從客體 ramdisk 合成的原廠 recovery，
 * 或用戶在客體設定頁自己上載的 recovery.img（存客體目錄）。
 * 掛載映射（/system、/data 落回客體樹）是段 1，這裡只保證畫面與觸控通道。
 */
object Recovery {
    /** recovery 樹是否已備妥（有 /init）。 */
    fun present(paths: GuestPaths): Boolean = File(paths.recovery, "init").isFile

    /**
     * 把 recovery.img 的 ramdisk 解到 recovery 樹（先建 recovery.new 再取代）。
     * [guest64Bit] 非 null 時驗證 ramdisk /init 的 ELF 位元數與客體一致
     * （32 位元 ARM／64 位元 AArch64），不一致誠實報錯、不動舊樹。
     * 成功後映像本體存到客體目錄 recovery.img，供日後重建與辨識來源。
     */
    enum class Source { FIRMWARE, UPLOAD, UNKNOWN }

    /**
     * 識別 recovery 實際名稱與來源，供客體設定顯示（不只寫「已上載」、
     * 不填「第三方」泛稱）：解 ramdisk 特徵直接識別——twres/twrp.fstab/
     * ro.twrp.* 是 TWRP，OrangeFox/PitchBlack/CWM/SHRP/Lineage 各認
     * 自己的特徵與 prop，recovery.fstab＋res 且無上述特徵是原廠；
     * 判不出才「未知」，不冒充。來源靠 install 寫的 recovery.source。
     */
    fun classify(paths: GuestPaths): Pair<String, Source> {
        val tree = paths.recovery
        val source = when (runCatching {
            File(paths.root, "recovery.source").readText().trim()
        }.getOrNull()) {
            "firmware" -> Source.FIRMWARE
            "upload" -> Source.UPLOAD
            else -> Source.UNKNOWN
        }
        fun has(vararg rels: String) = rels.any { File(tree, it).exists() }
        val props = listOf("prop.default", "default.prop", "system/build.prop")
            .map { File(tree, it) }.filter { it.isFile }
            .joinToString("\n") { runCatching { it.readText() }.getOrDefault("") }
        fun propHas(s: String) = props.contains(s, ignoreCase = true)
        fun propValue(key: String): String? = props.lineSequence()
            .firstOrNull { it.startsWith("$key=") }
            ?.substringAfter('=')?.trim()?.takeIf { it.isNotEmpty() }
        // 映像裡寫了軟體名字就讀出來顯示：prop 版本鍵優先，
        // 其次掃 recovery 二進制字串裡的已知名字。
        val writtenName = listOf(
            "ro.orangefox.version" to "OrangeFox",
            "ro.pbrp.version" to "PitchBlack",
            "ro.shrp.version" to "SHRP",
            "ro.twrp.version" to "TWRP",
            "ro.cwm.version" to "CWM",
        ).firstOrNull { propValue(it.first) != null }
            ?.let { (key, label) -> "$label ${propValue(key)}" }
            ?: run {
                val bin = listOf("sbin/recovery", "system/bin/recovery")
                    .map { File(tree, it) }.firstOrNull { it.isFile }
                val text = bin?.let {
                    runCatching {
                        it.inputStream().use { ins ->
                            val buf = ByteArray(8 shl 20)
                            var n = 0
                            while (n < buf.size) {
                                val r = ins.read(buf, n, buf.size - n)
                                if (r < 0) break
                                n += r
                            }
                            String(buf, 0, n, Charsets.ISO_8859_1)
                        }
                    }.getOrNull()
                } ?: ""
                listOf("OrangeFox", "PitchBlack", "ClockworkMod", "SHRP", "TWRP")
                    .firstOrNull { text.contains(it, ignoreCase = true) }
                    ?.let { if (it == "ClockworkMod") "CWM" else it }
            }
        val name = writtenName ?: when {
            propHas("orangefox") || has("sbin/foxstart.sh", "etc/orangefox.fstab") -> "OrangeFox"
            propHas("pitchblack") || propHas("pbrp") -> "PitchBlack"
            propHas("shrp") || has("sbin/shrp") -> "SHRP"
            propHas("clockworkmod") || has("sbin/nandroid") -> "CWM"
            propHas("ro.lineage") || propHas("lineageos") -> "Lineage Recovery"
            has("twres", "etc/twrp.fstab", "system/twres") || propHas("ro.twrp.") -> "TWRP"
            has("etc/recovery.fstab") && has("res/images", "res") -> "原廠"
            source == Source.FIRMWARE -> "原廠"
            else -> "未知"
        }
        return name to source
    }

    fun install(paths: GuestPaths, sys: Sys, image: ByteArray, guest64Bit: Boolean? = null,
                source: Source = Source.UNKNOWN) {
        val ramdisk = Ramdisk.fromBootImage(image)
        val tmp = File(paths.root, "recovery.new")
        if (tmp.exists()) sys.deleteTree(tmp)
        tmp.mkdirs()
        try {
            Ramdisk.extract(ramdisk, tmp, sys)
            val init = File(tmp, "init")
            if (!init.isFile) throw IOException("recovery ramdisk 裡沒有 init")
            if (guest64Bit != null) checkInitAbi(init, guest64Bit)
            if (paths.recovery.exists()) sys.deleteTree(paths.recovery)
            if (!tmp.renameTo(paths.recovery)) throw IOException("無法啟用 recovery 樹")
            paths.recoveryImage.writeBytes(image)
            if (source != Source.UNKNOWN) {
                File(paths.root, "recovery.source").writeText(
                    if (source == Source.FIRMWARE) "firmware" else "upload")
            }
        } finally {
            if (tmp.exists()) sys.deleteTree(tmp)
        }
    }

    /**
     * 這份 ramdisk 能不能合成原廠 recovery：老三星 Odin 包沒有
     * recovery.img，原廠 recovery 住在 zImage initramfs 裡（同一份
     * ramdisk 含 recovery.rc 與 sbin/recovery，init 依開機模式選
     * rc）。兩件都在才算，缺一不合成、不假裝有。
     */
    fun synthesizable(ramdisk: ByteArray): Boolean {
        val names = Ramdisk.entryNames(ramdisk)
        return "recovery.rc" in names && "sbin/recovery" in names
    }

    /**
     * 從客體自己的 ramdisk 合成 recovery 樹：整份解到 recovery.new，
     * init.rc 換成 recovery.rc 的內容（客體 init 在我們這邊不保證
     * 會依 bootmode 自己選 rc，換內容讓它必走 recovery 腳本；
     * recovery.rc 本體保留不動）。成功才取代舊樹並標來源；
     * 沒有 recovery.img 本體可存，舊的 recovery.img 一併清掉，
     * 免得日後被當成這套客體的映像重建回來。
     * 不適用（缺 recovery.rc／sbin/recovery／init）回 false、
     * 不動舊樹；位元數不符丟例外、同樣不動舊樹。
     */
    fun installFromRamdisk(paths: GuestPaths, sys: Sys, ramdisk: ByteArray,
                           guest64Bit: Boolean? = null,
                           source: Source = Source.FIRMWARE): Boolean {
        if (!synthesizable(ramdisk)) return false
        val tmp = File(paths.root, "recovery.new")
        if (tmp.exists()) sys.deleteTree(tmp)
        tmp.mkdirs()
        try {
            Ramdisk.extract(ramdisk, tmp, sys)
            val init = File(tmp, "init")
            val recoveryRc = File(tmp, "recovery.rc")
            if (!init.isFile || !recoveryRc.isFile ||
                !resolveGuest(tmp, "sbin/recovery", sys).isFile) return false
            if (guest64Bit != null) checkInitAbi(init, guest64Bit)
            val initRc = File(tmp, "init.rc")
            if (sys.isSymlink(initRc) || initRc.isDirectory) sys.deleteTree(initRc)
            initRc.writeText(
                "# RetroBox: synthesized stock recovery; init.rc := recovery.rc\n" +
                    recoveryRc.readText())
            if (paths.recovery.exists()) sys.deleteTree(paths.recovery)
            if (!tmp.renameTo(paths.recovery)) throw IOException("無法啟用 recovery 樹")
            paths.recoveryImage.delete()
            if (source != Source.UNKNOWN) {
                File(paths.root, "recovery.source").writeText(
                    if (source == Source.FIRMWARE) "firmware" else "upload")
            }
            return true
        } finally {
            if (tmp.exists()) sys.deleteTree(tmp)
        }
    }

    /** 確保 recovery 樹存在；沒有就報錯指路上載入口，不假裝進得去。 */
    fun ensure(paths: GuestPaths) {
        if (present(paths)) return
        throw IOException(
            "這套客體沒有 recovery 映像：到客體設定頁「上載 recovery.img」" +
                "選一份與客體位元數一致的 recovery／TWRP 映像，或重新匯入含 recovery.img 的韌體。")
    }

    /**
     * TWRP 主題 XML（splash／ui）宣告的資源在 recovery 樹裡的相對路徑：
     * 字型在 twres/fonts/<filename>，圖片在 twres/images/<filename>.png
     * （filename 已帶副檔名時不重複加）。splash 的 resources 載入就是
     * 逐個開這批檔案（RobotoCondensed 字型、splashlogo／splashteamwin 圖），
     * 缺件或空檔就是 "Loading resources..." 後 abort 的首要嫌疑。
     * XML 不存在（原廠 recovery 沒有 twres）回空清單。
     */
    fun twresResourcePaths(
        tree: File,
        xmlNames: List<String> = listOf("splash.xml", "ui.xml"),
    ): List<String> {
        val out = LinkedHashSet<String>()
        val re = Regex("""<(font|image|animation)\b[^>]*\bfilename\s*=\s*["']([^"']+)["']""")
        for (xml in xmlNames) {
            // twres 可能是別名佈局（res/、system/twres/），依序找第一份。
            val f = listOf("twres/$xml", "res/$xml", "system/twres/$xml")
                .map { File(tree, it) }.firstOrNull { it.isFile } ?: continue
            val text = runCatching { f.readText() }.getOrNull() ?: continue
            for (m in re.findAll(text)) {
                val base = m.groupValues[2].trim().substringAfterLast('/')
                if (base.isEmpty()) continue
                out += when {
                    m.groupValues[1] == "font" -> "twres/fonts/$base"
                    base.contains('.') -> "twres/images/$base"
                    else -> "twres/images/$base.png"
                }
            }
        }
        return out.toList()
    }

    /**
     * 把客體相對路徑在 recovery 樹裡逐段解析符號連結（客體絕對連結
     * 指回樹根、相對連結以所在目錄為準，.. 不許逃出樹根）。
     * 宿主 File 直接跟隨絕對連結會指到主機的 /system 等路徑，
     * 判存在性必須走這裡，不能用 File(tree, rel).isFile。
     */
    fun resolveGuest(tree: File, rel: String, sys: Sys): File {
        var cur = tree
        var parts = rel.split('/').filter { it.isNotEmpty() && it != "." }
        var depth = 0
        while (parts.isNotEmpty() && depth++ < 40) {
            val head = parts.first()
            parts = parts.drop(1)
            if (head == "..") {
                if (cur != tree) cur = cur.parentFile ?: tree
                continue
            }
            val next = File(cur, head)
            val target = sys.readlink(next.path)
            if (target == null) {
                cur = next
            } else {
                if (target.startsWith("/")) cur = tree
                parts = target.split('/').filter { it.isNotEmpty() && it != "." } + parts
            }
        }
        return cur
    }

    /**
     * TWRP 主題宣告的解析度（splash.xml／ui.xml 的 <resolution>）。
     * 恢復模式的 fb 用這個尺寸、不用客體系統的 720x1280：主題
     * 1080x1920 對 fb 720 時 TWRP 把每件圖片都經 minuitwrp
     * res_scale_surface 縮 0.666667，真機同形狀能活、但我們這邊
     * splashlogo 第一件就 abort（2026-12-26 diag：字型開完、
     * splashlogo.png 開完、splashteamwin 沒開就 signal 6，函式庫
     * 全來自 /sbin、fb 32bpp 雙頁 flip 都正常）。fb 等於主題
     * 原生解析度時 scale=1.0、縮放路整條不走，宿主 GuestView
     * 本來就把 bitmap 等比例畫到螢幕、觸控座標跟著 fb 尺寸走。
     * 宣告缺件或尺寸不合理（原廠 recovery 沒有 twres）回 null，
     * 呼叫端退回客體系統尺寸。GuestRunner 與 GuestView 必須用
     * 同一份結果，所以解析只放這裡、兩邊都呼叫。
     */
    fun themeResolution(paths: GuestPaths): Pair<Int, Int>? {
        val tag = Regex("""<resolution\b[^>]*>""")
        val attr = { name: String ->
            Regex("""\b$name\s*=\s*["'](\d+)["']""")
        }
        for (xml in listOf("splash.xml", "ui.xml")) {
            val f = listOf("twres/$xml", "res/$xml", "system/twres/$xml")
                .map { File(paths.recovery, it) }.firstOrNull { it.isFile }
                ?: continue
            val text = runCatching { f.readText() }.getOrNull() ?: continue
            val m = tag.find(text) ?: continue
            val w = attr("width").find(m.value)?.groupValues?.get(1)?.toIntOrNull()
            val h = attr("height").find(m.value)?.groupValues?.get(1)?.toIntOrNull()
            if (w != null && h != null &&
                w in 240..2560 && h in 240..2560 && w.toLong() * h <= 4_194_304L) {
                return w to h
            }
        }
        return null
    }

    /** 主題宣告了、但樹裡不存在或為空檔的 twres 資源相對路徑。 */
    fun missingTwresResources(
        tree: File,
        sys: Sys,
        xmlNames: List<String> = listOf("splash.xml", "ui.xml"),
    ): List<String> = twresResourcePaths(tree, xmlNames).filter { rel ->
        val f = resolveGuest(tree, rel, sys)
        !f.isFile || f.length() == 0L
    }

    private fun checkInitAbi(init: File, guest64Bit: Boolean) {
        val head = ByteArray(20)
        val n = init.inputStream().use { it.read(head) }
        val elf = n >= 20 && head[0] == 0x7f.toByte() &&
            String(head, 1, 3, Charsets.US_ASCII) == "ELF"
        if (!elf) throw IOException("recovery ramdisk 的 init 不是 ELF 執行檔")
        val machine = (head[18].toInt() and 0xff) or ((head[19].toInt() and 0xff) shl 8)
        val image64Bit = when {
            machine == 183 && head[4] == 2.toByte() -> true
            machine == 40 && head[4] == 1.toByte() -> false
            else -> throw IOException("recovery init 不是 ARM／AArch64（e_machine=$machine）")
        }
        if (image64Bit != guest64Bit) throw IOException(
            "recovery 映像位元數不符：客體是 ${if (guest64Bit) "64" else "32"} 位元，" +
                "這份映像是 ${if (image64Bit) "64" else "32"} 位元。請選對應位元數的 recovery.img。")
    }
}
