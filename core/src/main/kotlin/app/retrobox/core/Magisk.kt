package app.retrobox.core

import java.io.File
import java.io.IOException
import java.util.zip.ZipFile

/**
 * Magisk 在客體裡的執行環境佈局。
 *
 * 真機上 Magisk 有兩半：本體（magiskd 守護程序＋`/data/adb/magisk`）與模組
 * （`/data/adb/modules/<id>/`，zip 解壓後的檔案樹，含 `module.prop`、
 * `service.sh`、zygisk 的 `.so`）。模組的 `system/` 子目錄靠 mount overlay
 * 蓋到 `/system` 上。
 *
 * 在 RetroBox 裡，客體的行程由 QEMU 使用者模式執行、mount 永遠不會真的打到
 * 宿主核心（手機上 seccomp 會直接殺掉呼叫者）。所以分工是：
 * - 模組檔案的存放與安裝語意在這裡（解壓到真機相同的路徑）；
 * - 執行期間的 mount 語意在引擎（engine/rb/rb_mount.c 的虛擬掛載表）：
 *   客體裡的 magiskd 或模組腳本呼叫 mount(MS_BIND|overlay) 時記錄到
 *   `<tree>/run/rb-mounts.tsv`，之後所有客體行程的路徑解析都照表改寫；
 * - 模組腳本（service.sh 等）是客體的普通檔案，由客體內的 shell 執行，
 *   引擎對其中的 mount/resetprop 呼叫照上述虛擬化回應。
 *
 * 本物件只負責檔案佈局與偵測，不執行任何客體程式。
 */
object Magisk {
    data class Module(
        val id: String,
        val name: String?,
        val version: String?,
        val dir: File,
    )

    /** 對應真機的 `/data/adb`。 */
    fun adbDir(tree: File): File = File(tree, "data/adb")

    /** 對應真機的 `/data/adb/modules`。 */
    fun modulesDir(tree: File): File = File(adbDir(tree), "modules")

    /**
     * 這套客體是否裝有 Magisk 本體或任何模組。
     * 裝在 `data/adb/magisk`（本體目錄）或 `data/adb/modules/<id>` 下非空。
     */
    fun present(tree: File): Boolean {
        if (File(adbDir(tree), "magisk").isDirectory) return true
        val mods = modulesDir(tree).listFiles()
        return !mods.isNullOrEmpty()
    }

    /**
     * 把標準 Magisk 模組 zip 裝進客體：根目錄必須有 `module.prop`，
     * 依其 `id=` 解壓到 `data/adb/modules/<id>/`（跳過 `META-INF/`，
     * 與真機安裝後的目錄相同）。同 id 的舊模組會被整個換掉。
     */
    fun installModuleZip(tree: File, zip: File): Module {
        ZipFile(zip).use { z ->
            val propEntry = z.getEntry("module.prop")
                ?: throw IOException("不是 Magisk 模組 zip（缺少根目錄的 module.prop）：${zip.name}")
            val props = mutableMapOf<String, String>()
            z.getInputStream(propEntry).bufferedReader().useLines { lines ->
                for (line in lines) {
                    val eq = line.indexOf('=')
                    if (eq > 0) props[line.substring(0, eq).trim()] = line.substring(eq + 1).trim()
                }
            }
            val id = props["id"]?.takeIf { it.matches(Regex("[A-Za-z0-9._-]+")) && it !in listOf(".", "..") }
                ?: throw IOException("模組 zip 的 module.prop 缺少合法 id：${zip.name}")
            val dir = File(modulesDir(tree), id)
            dir.deleteRecursively()
            dir.mkdirs()
            val root = dir.canonicalFile
            for (entry in z.entries()) {
                if (entry.isDirectory) continue
                if (entry.name.startsWith("META-INF/")) continue
                val target = File(dir, entry.name)
                if (!target.canonicalFile.path.startsWith(root.path + File.separator)) {
                    throw IOException("模組 zip 含有不安全的路徑：${entry.name}")
                }
                target.parentFile.mkdirs()
                z.getInputStream(entry).use { input ->
                    target.outputStream().use { input.copyTo(it) }
                }
                // java.util.zip 不公開 zip 裡的 Unix 權限模式，改用慣例判定：
                // 模組的腳本（.sh）與 bin/ 下的檔案要可執行（service.sh 等由 magiskd 直接執行）。
                val parts = entry.name.split('/')
                if (entry.name.endsWith(".sh") || "bin" in parts) target.setExecutable(true, false)
            }
            return Module(id, props["name"], props["version"], dir)
        }
    }

    /** zip 根目錄是否有 module.prop（粗篩，避免誤裝 /data/local/tmp 裡其他 zip）。 */
    private fun isModuleZip(zip: File): Boolean = try {
        ZipFile(zip).use { it.getEntry("module.prop") != null }
    } catch (e: Exception) {
        false
    }

    /**
     * 清除虛擬掛載的開機期狀態（掛載表與 tmpfs 後備目錄）。
     * 真機上這些是掛載命名空間與 tmpfs 的內容，重開機即消失；
     * 我們的表存在檔案裡，必須在開機前清掉，否則上次的掛載會復活。
     */
    fun clearMountState(tree: File) {
        File(tree, "run/rb-mounts.tsv").delete()
        File(tree, "run/rb-mounts.tsv.lock").delete()
        File(tree, "run/rb-tmpfs").deleteRecursively()
    }

    /**
     * 開機前處理：把使用者放進客體 `/data/local/tmp` 的 Magisk 模組 zip
     * 依序安裝到 `data/adb/modules/<id>/`，裝成功的 zip 移除。
     * 回傳這次安裝的模組 id 清單（供紀錄）。
     */
    fun installPending(tree: File): List<String> {
        val tmp = File(tree, "data/local/tmp")
        val zips = tmp.listFiles { f ->
            f.isFile && f.name.lowercase().endsWith(".zip") && isModuleZip(f)
        } ?: return emptyList()
        val done = mutableListOf<String>()
        for (z in zips.sortedBy { it.name }) {
            try {
                done += installModuleZip(tree, z).id
                z.delete()
            } catch (e: Exception) {
                // 留下 zip 讓使用者檢查；不讓單一壞模組擋住整個開機
            }
        }
        return done
    }
}
