package app.retrobox.core

import java.io.File
import java.io.OutputStream
import java.security.MessageDigest
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

/** 把開機紀錄打包成 zip，方便在實機上回報問題。 */
object Diagnostics {
    private const val PRIORITIES = "??VDIWEF"

    /** 客體 /dev/log 的格式：[優先權][標籤\0][訊息\0]。 */
    fun decodeLog(data: ByteArray, out: StringBuilder) {
        var i = 0
        while (i < data.size) {
            val p = data[i].toInt()
            if (p !in 2..7) {
                i++
                continue
            }
            val j = data.indexOf0(i + 1)
            if (j < 0) break
            val k = data.indexOf0(j + 1)
            if (k < 0) break
            val tag = String(data, i + 1, j - i - 1, Charsets.UTF_8)
            for (line in String(data, j + 1, k - j - 1, Charsets.UTF_8).trimEnd('\n').split('\n')) {
                out.append(PRIORITIES[p]).append('/').append(tag).append(": ").append(line).append('\n')
            }
            i = k + 1
        }
    }

    private fun ByteArray.indexOf0(from: Int): Int {
        for (i in from until size) if (this[i] == 0.toByte()) return i
        return -1
    }

    fun write(paths: GuestPaths, header: String, out: OutputStream, sys: Sys? = null) {
        ZipOutputStream(out).use { zip ->
            fun put(name: String, data: ByteArray) {
                zip.putNextEntry(ZipEntry(name))
                zip.write(data)
                zip.closeEntry()
            }
            val info = if (paths.info.isFile) paths.info.readText() else "（尚未匯入韌體）\n"
            put("info.txt", "$header\n$info".toByteArray())
            paths.run.listFiles()?.filter { it.isFile && it.name != "flip" }?.forEach {
                put("run/${it.name}", tail(it, if (it.name == "init.out") 16 shl 20 else 2 shl 20))
            }
            for (name in listOf("main", "system", "radio")) {
                val f = File(paths.tree, "dev/log/$name")
                if (!f.isFile) continue
                val text = StringBuilder()
                decodeLog(tail(f), text)
                put("logcat-$name.txt", text.toString().toByteArray())
            }
            // native 崩潰現場：哪個 .so、pc 與 backtrace 都在這裡（壁紙 engine 閃退就靠它定位）。
            File(paths.tree, "data/tombstones").listFiles()
                ?.filter { it.isFile }?.sortedBy { it.name }
                ?.forEach { put("tombstones/${it.name}", tail(it)) }
            // recovery（TWRP）現場：/tmp/recovery.log 是 TWRP 自己的紀錄，
            // /etc/twrp.fstab 在不在決定它認不認得各分區。存在性清單一律寫
            // （連同我們種的 fstab.retrobox、/sbin/sh、permissive.sh），
            // 缺件也明說，免得「檔案不存在」跟「舊版 diag 沒收」分不清；
            // 檔案在的話本體一併打包。
            val recoveryLog = File(paths.recovery, "tmp/recovery.log")
            val twrpFstab = File(paths.recovery, "etc/twrp.fstab")
            // 連結判讀不用 java.nio.file（minSdk 25 沒有）：父目錄先 canonical
            // 化，葉子路徑跟 canonical 路徑不同就是葉子本身是連結。
            fun describe(f: File): String {
                val target = runCatching {
                    val parent = f.absoluteFile.parentFile?.canonicalFile
                    val leaf = if (parent != null) File(parent, f.name) else f.absoluteFile
                    if (leaf.absolutePath != f.canonicalPath) f.canonicalPath else null
                }.getOrNull()
                return when {
                    target != null -> "symlink -> $target" +
                        if (f.isFile) " (${f.length()} bytes)" else " (dangling)"
                    f.isFile -> "present (${f.length()} bytes)"
                    f.exists() -> "present (not a regular file)"
                    else -> "missing"
                }
            }
            // Samsung dbdata 與舊版輸入裝置現場：種子目錄在不在、
            // 是不是 symlink、可不可寫，diag 直接判（20261227-1743
            // dbdata 種了仍 FATAL、1.1 輸入分發全死）。
            put("guest-info.txt", buildString {
                for (rel in listOf(
                    "dbdata", "dbdata/databases",
                    "dbdata/databases/com.android.providers.settings",
                    "dbdata/databases/com.android.providers.settings/.keep",
                    "dbdata/databases/com.android.providers.settings/settings.db",
                    "dbdata/system", "dbdata/system/packages.xml",
                    "dev/input/event0", "dev/input/event1",
                    "system/usr/keylayout/guest-touch.kl",
                    "system/usr/keylayout/guest-keys.kl",
                    "system/usr/keylayout/qwerty.kl",
                    "system/etc/firmware/TIInit_6.2.31.bts",
                    "data/rb-sensors.log",
                )) {
                    val f = File(paths.tree, rel)
                    append(rel).append(": ").append(describe(f))
                        .append(" writable=").append(f.canWrite())
                    // mode/owner 是宿主值：客體 system uid 與宿主
                    // app uid 映射不一致時，other 位元決定寫不寫得進
                    // （diag 20261227-1804 只看得到 writable=true，
                    // 分不清是權限還是路徑翻譯）。
                    val st = sys?.stat(f)
                    if (st != null) {
                        append(" mode=0").append(Integer.toOctalString(st.mode and 4095))
                            .append(" uid=").append(st.uid)
                            .append(" gid=").append(st.gid)
                    }
                    append('\n')
                }
            }.toByteArray())
            // 原廠 rc 全文（評估匯入 init.<hardware>.rc 用）：根目錄
            // 全部 *.rc＋etc/init 分散的服務定義。init.retrobox.rc 是
            // 開機時 profile 生成覆寫的版本，標 host-generated；其餘
            // 是原廠檔，但可能已被 Tweaks rewrite（disable/remove/
            // rewrite 原地套用、冪等），改前備份在
            // data/rb-rc-original/（Tweaks 首次改寫前留存，舊客體
            // 已改過的沒有備份，清單以 # RetroBox: 標記行數註明）。
            // 上限：單檔 512KB、總量 4MB，超過截斷並在清單註明，
            // sha256 是實際打包內容的雜湊。
            run {
                val perFile = 512 * 1024
                var budget = 4 * 1024 * 1024
                val manifest = StringBuilder()
                manifest.append("# guest-rc 清單：path size sha256 origin rewritten-markers truncated\n")
                manifest.append("# origin: host-generated=宿主 profile 生成；original=原廠（可能已 rewrite）；original-backup=Tweaks 改寫前備份\n")
                val treeCanon = runCatching { paths.tree.canonicalPath }.getOrNull()
                fun collect(relDir: String, origin: String) {
                    val dir = if (relDir.isEmpty()) paths.tree else File(paths.tree, relDir)
                    val files = dir.listFiles()
                        ?.filter { it.name.endsWith(".rc") }
                        ?.sortedBy { it.name } ?: return
                    for (f in files) {
                        val rel = if (relDir.isEmpty()) f.name else "$relDir/${f.name}"
                        val inside = treeCanon != null && runCatching {
                            f.canonicalPath.startsWith(treeCanon)
                        }.getOrDefault(false)
                        if (!inside || !f.isFile) {
                            manifest.append(rel).append(" - - ").append(origin)
                                .append(" - skipped(symlink-or-not-regular)\n")
                            continue
                        }
                        val limit = minOf(perFile, budget)
                        if (limit <= 0) {
                            manifest.append(rel).append(' ').append(f.length())
                                .append(" - ").append(origin)
                                .append(" - skipped(total-cap)\n")
                            continue
                        }
                        val data = f.inputStream().use { it.readNBytesCompat(limit) }
                        budget -= data.size
                        val truncated = f.length() > data.size
                        val sha = MessageDigest.getInstance("SHA-256").digest(data)
                            .joinToString("") { "%02x".format(it) }
                        val markers = String(data, Charsets.UTF_8)
                            .split('\n').count { it.trimStart().startsWith("# RetroBox:") }
                        val o = if (rel == "init.retrobox.rc") "host-generated" else origin
                        put("guest-rc/$rel", data)
                        manifest.append(rel).append(' ').append(f.length()).append(' ')
                            .append(sha).append(' ').append(o).append(' ')
                            .append(markers).append(' ')
                            .append(if (truncated) "truncated-to-${data.size}" else "no")
                            .append('\n')
                    }
                }
                collect("", "original")
                collect("system/etc/init", "original")
                collect("vendor/etc/init", "original")
                collect("system/vendor/etc/init", "original")
                // Tweaks 改寫前備份（鏡像相對路徑，存在才收）
                val backupRoot = File(paths.tree, "data/rb-rc-original")
                if (backupRoot.isDirectory) {
                    backupRoot.walkTopDown()
                        .filter { it.isFile && it.name.endsWith(".rc") }
                        .sortedBy { it.path }
                        .forEach { f ->
                            val rel = f.relativeTo(backupRoot).path
                            val limit = minOf(perFile, budget)
                            if (limit <= 0) return@forEach
                            val data = f.inputStream().use { it.readNBytesCompat(limit) }
                            budget -= data.size
                            val sha = MessageDigest.getInstance("SHA-256").digest(data)
                                .joinToString("") { "%02x".format(it) }
                            put("guest-rc/original/$rel", data)
                            manifest.append("original/").append(rel).append(' ')
                                .append(f.length()).append(' ').append(sha)
                                .append(" original-backup 0 ")
                                .append(if (f.length() > data.size) "truncated" else "no")
                                .append('\n')
                        }
                }
                put("guest-rc/MANIFEST.txt", manifest.toString().toByteArray())
            }
            // 假 sensors HAL 量測（HTC 1.6 按編輯重啟那格）：
            // activate/setDelay/poll 走到哪一支，diag 直接判。
            val sensorsLog = File(paths.tree, "data/rb-sensors.log")
            if (sensorsLog.isFile) put("rb-sensors.log", tail(sensorsLog))
            put("recovery-info.txt", buildString {
                append("tmp/recovery.log: ").append(describe(recoveryLog)).append('\n')
                append("etc/twrp.fstab: ").append(describe(twrpFstab)).append('\n')
                append("fstab.retrobox: ")
                    .append(describe(File(paths.recovery, "fstab.retrobox"))).append('\n')
                append("sbin/sh: ")
                    .append(describe(File(paths.recovery, "sbin/sh"))).append('\n')
                append("sbin/permissive.sh: ")
                    .append(describe(File(paths.recovery, "sbin/permissive.sh"))).append('\n')
                append("sbin/recovery: ")
                    .append(describe(File(paths.recovery, "sbin/recovery"))).append('\n')
                // twrp.fstab 缺席不一定是壞事（v2 佈局用 recovery.fstab），
                // 兩個都列才分得清。
                append("etc/recovery.fstab: ")
                    .append(describe(File(paths.recovery, "etc/recovery.fstab"))).append('\n')
                append("etc/twrp.flags: ")
                    .append(describe(File(paths.recovery, "etc/twrp.flags"))).append('\n')
                // twres 齊全性：TWRP 死在 splash "Loading resources..."
                // 時，splash／ui 宣告的字型與圖片逐件列存在性與大小，
                // 連同 fonts／images／languages 目錄的件數，
                // 缺件、空檔與「資源齊全、死因在 minui 本體」當場分得清。
                append("twres/splash.xml: ")
                    .append(describe(File(paths.recovery, "twres/splash.xml"))).append('\n')
                append("twres/ui.xml: ")
                    .append(describe(File(paths.recovery, "twres/ui.xml"))).append('\n')
                // 主題縮放判準：xml 宣告的 resolution 對上 fb 720x1280 的
                // scale、default.prop 的密度（直 exec 沒有 property
                // service，這份檔案 TWRP 讀不讀得到要跟 twrp-open.log 對）。
                for (xml in listOf("splash.xml", "ui.xml")) {
                    val f = File(paths.recovery, "twres/$xml")
                    val m = if (f.isFile) Regex(
                        """<resolution\b[^>]*\bwidth\s*=\s*["'](\d+)["'][^>]*\bheight\s*=\s*["'](\d+)["']"""
                    ).find(runCatching { f.readText() }.getOrNull() ?: "") else null
                    append("twres/$xml resolution: ")
                        .append(if (m != null) "${m.groupValues[1]}x${m.groupValues[2]}" else "(none)")
                        .append('\n')
                }
                val defProp = File(paths.recovery, "default.prop")
                val defLines = if (defProp.isFile)
                    runCatching { defProp.readLines() }.getOrNull().orEmpty() else emptyList()
                for (key in listOf("ro.sf.lcd_density", "ro.twrp.boot", "ro.boot.recovery")) {
                    append("default.prop $key: ")
                        .append(defLines.lastOrNull { it.startsWith("$key=") } ?: "(absent)")
                        .append('\n')
                }
                for (dir in listOf("twres/fonts", "twres/images", "twres/languages")) {
                    val d = File(paths.recovery, dir)
                    // 絕對連結指去主機路徑時不列主機目錄，只報連結本身。
                    val inside = runCatching {
                        d.canonicalPath.startsWith(paths.recovery.canonicalPath)
                    }.getOrDefault(false)
                    val files = if (inside) d.listFiles()?.filter { it.isFile } else null
                    if (files == null) {
                        append(dir).append(": ").append(describe(d)).append('\n')
                    } else {
                        append(dir).append(": ").append(files.size).append(" files, ")
                            .append(files.sumOf { it.length() }).append(" bytes\n")
                    }
                }
                for (rel in Recovery.twresResourcePaths(paths.recovery)) {
                    append(rel).append(": ")
                        .append(describe(File(paths.recovery, rel))).append('\n')
                }
                // minui 死點相關節點：ashmem／__properties__／input／
                // fb0 在不在、是真檔還是連結，配合 twrp-open.log 的
                // open 尾行判哪條 libcutils 路（ashmem／property／
                // hashmap）在場。dev/log 四份大小也列：liblog 的
                // fatal/assert 訊息寫在那裡，大小為 0 跟「有寫但
                // 沒抓」要分得清（本體在下面 recovery/logcat-*.txt）。
                for (rel in listOf(
                    "dev/ashmem", "dev/__properties__", "dev/input/event0",
                    "dev/graphics/fb0", "dev/log/main", "dev/log/events",
                    "dev/log/radio", "dev/log/system",
                )) {
                    append(rel).append(": ")
                        .append(describe(File(paths.recovery, rel))).append('\n')
                }
            }.toByteArray())
            if (recoveryLog.isFile) put("recovery/tmp/recovery.log", tail(recoveryLog))
            if (twrpFstab.isFile) put("recovery/etc/twrp.fstab", tail(twrpFstab))
            // recovery 樹的 /dev/log/*：直 exec 沒有 logd，liblog
            // 把訊息寫進 prepareRuntime 種的普通檔。LOG_ALWAYS_FATAL／
            // assert／fortify 的死因訊息只進這裡、不進 recovery.log，
            // 舊 diag 只抓客體樹的 dev/log，recovery 這份一直遺失——
            // splash abort 的訊息本體可能就在這裡。格式同客體
            // /dev/log，decodeLog 直接解。
            for (name in listOf("main", "events", "radio", "system")) {
                val f = File(paths.recovery, "dev/log/$name")
                if (!f.isFile || f.length() == 0L) continue
                val text = StringBuilder()
                decodeLog(tail(f), text)
                put("recovery/logcat-$name.txt", text.toString().toByteArray())
            }
        }
    }

    /**
     * iOS 6 客體（PortQuarry）的診斷包，形狀同 Android 客體的 zip：
     * info.txt＋日誌本體。session log 是客體設定裡 opt-in 的
     * Diagnostic log（filesDir/Diagnostics/Logs），沒開就沒有；
     * crash record（Diagnostics/Crashes）永遠有，含 previous/current
     * 兩份行程筆記。取捨同上游 DiagnosticLog.export：最新 3 份
     * session log、最新 3 份 crash report，單檔尾端 4MB。
     * 缺席也寫進 info.txt，免得「沒開日誌」跟「匯出壞了」分不清。
     */
    fun writeIos(filesDir: File, header: String, out: OutputStream) {
        ZipOutputStream(out).use { zip ->
            fun put(name: String, data: ByteArray) {
                zip.putNextEntry(ZipEntry(name))
                zip.write(data)
                zip.closeEntry()
            }
            val logsDir = File(filesDir, "Diagnostics/Logs")
            val crashesDir = File(filesDir, "Diagnostics/Crashes")
            val logs = logsDir.listFiles()
                ?.filter { it.isFile && it.name.startsWith("session-") && it.name.endsWith(".log") }
                ?.sortedByDescending { it.name }?.take(3)?.reversed().orEmpty()
            val crashes = crashesDir.listFiles()
                ?.filter { it.isFile && it.name.startsWith("crash-") && it.name.endsWith(".txt") }
                ?.sortedByDescending { it.name }?.take(3)?.reversed().orEmpty()
            val notes = listOf("previous.txt", "current.txt")
                .map { File(crashesDir, it) }.filter { it.isFile }
            val probe = File(filesDir, "ios-native-probe.txt")
            put("info.txt", buildString {
                append(header).append('\n')
                append("session logs: ").append(logs.size)
                if (logs.isEmpty()) append(" (diagnostic log off or never recorded)")
                append('\n')
                for (f in logs) append("  Logs/").append(f.name)
                    .append(" (").append(f.length()).append(" bytes)\n")
                append("crash reports: ").append(crashes.size).append('\n')
                for (f in crashes + notes) append("  Crashes/").append(f.name)
                    .append(" (").append(f.length()).append(" bytes)\n")
                append("ios-native-probe.txt: ")
                    .append(if (probe.isFile) "present (${probe.length()} bytes)" else "missing")
                    .append('\n')
            }.toByteArray())
            for (f in logs) put("ios6/Logs/${f.name}", tail(f, 4 shl 20))
            for (f in crashes + notes) put("ios6/Crashes/${f.name}", tail(f, 4 shl 20))
            if (probe.isFile) put("ios-native-probe.txt", tail(probe))
        }
    }

    private fun java.io.InputStream.readNBytesCompat(limit: Int): ByteArray {
        val buf = ByteArray(limit)
        var n = 0
        while (n < limit) {
            val r = read(buf, n, limit - n)
            if (r < 0) break
            n += r
        }
        return buf.copyOf(n)
    }

    private fun tail(f: File, limit: Int = 2 shl 20): ByteArray {
        val len = f.length()
        f.inputStream().use { s ->
            if (len > limit) s.skip(len - limit)
            return s.readBytes()
        }
    }
}
