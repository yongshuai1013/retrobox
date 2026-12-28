package app.retrobox.core

import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.io.PushbackInputStream

/**
 * 從韌體壓縮檔建立客體根目錄。接受原廠映像（boot.img ＋ system.img，可巢狀）、
 * Google SDK 模擬器映像（ramdisk.img ＋ system.img；ext4 或 YAFFS2），以及
 * Samsung Odin 單 tar 包（factoryfs.rfs／factoryfs.img ＋ zImage；其餘 modem/param/Sbl/
 * boot.bin/cache.rfs 第一版忽略，cache 裡的 CSC 更新包不接、data 用空的）。
 * Android 8.0 起的原廠映像另有 vendor.img（Treble），會解到客體樹的 /vendor。
 * 先建在 tree.new，全部成功才取代舊系統；舊系統的 /data 會清除，sdcard 保留。
 */
class Importer(private val sys: Sys, private val paths: GuestPaths) {
    enum class Stage { UNPACK, SYSTEM, BOOT, CONFIGURE }

    fun import(source: InputStream, progress: (Stage, Long) -> Unit = { _, _ -> }): FirmwareInfo {
        paths.root.mkdirs()
        val tmp = File(paths.root, "import-tmp")
        val tree = File(paths.root, "tree.new")
        clean(tmp, tree)
        tmp.mkdirs()
        try {
            val raw = File(tmp, "system.raw")
            val vendorRaw = File(tmp, "vendor.raw")
            var boot: ByteArray? = null
            var ramdisk: ByteArray? = null
            var zImage: ByteArray? = null
            var recovery: ByteArray? = null
            var gotVendor = false
            var gotSystem = false
            var gotFactoryFs = false
            // 早停前先判 recovery 那格有沒有著落（見走訪尾巴）：判過
            // 一次就記住，不每筆重解 ramdisk。
            var recoveryChecked = false
            var recoverySynthesizable = false
            progress(Stage.UNPACK, 0)
            Archives.walk(source) { name, data ->
                when (name.substringAfterLast('/').lowercase()) {
                    "boot.img" -> boot = readBounded(data, 64 shl 20)
                    "ramdisk.img" -> ramdisk = readBounded(data, 64 shl 20)
                    // Odin 包的 kernel：initramfs 內嵌在 zImage 裡。
                    "zimage" -> zImage = readBounded(data, 64 shl 20)
                    // 恢復模式用：原廠 factory 包的 image zip 裡有 recovery.img，
                    // 保留下來解到獨立的 recovery 樹（SDK 映像多半沒有）。
                    "recovery.img" -> recovery = readBounded(data, 64 shl 20)
                    // factoryfs.rfs（S I，RFS/FAT32）／factoryfs.img（S II 起，ext4）
                    // 是 Odin 包的 /system；writeRaw 對非 sparse 映像就是原樣複製
                    // （零區塊留空洞），extractSystem 再依檔頭分流 RFS／ext4。
                    "system.img", "factoryfs.rfs", "factoryfs.img" -> {
                        if (name.substringAfterLast('/').lowercase() != "system.img") {
                            gotFactoryFs = true
                        }
                        var last = 0L
                        SparseImage.writeRaw(data, raw) {
                            if (it - last >= 8L shl 20) {
                                last = it
                                progress(Stage.UNPACK, it)
                            }
                        }
                        gotSystem = true
                    }
                    // 8.0 起的原廠映像（Treble）把 HAL 與 vendor 服務放在
                    // 獨立的 vendor.img；SDK 映像沒有這個檔案，走訪到結尾為止。
                    "vendor.img" -> {
                        SparseImage.writeRaw(data, vendorRaw)
                        gotVendor = true
                    }
                    // A/B OTA 包（OTA zip 裡的 payload.bin，或裸 payload.bin）：
                    // operation 全是檔案內 offset，先整支落盤再隨機存取套用；
                    // 解出的分區映像走既有路（system/vendor raw、boot/recovery 位元組）。
                    // delta／super 形狀在 PayloadBin 明確報錯。
                    "payload.bin" -> {
                        val spool = File(tmp, "payload.bin")
                        spool.outputStream().buffered(1 shl 16).use { out ->
                            data.copyTo(out, 1 shl 16)
                        }
                        var last = 0L
                        val result = PayloadBin.unpack(spool, tmp) {
                            if (it - last >= 8L shl 20) {
                                last = it
                                progress(Stage.UNPACK, it)
                            }
                        }
                        spool.delete()
                        result.boot?.let { boot = it }
                        result.recovery?.let { recovery = it }
                        result.system?.let {
                            it.renameTo(raw)
                            gotSystem = true
                        }
                        result.vendor?.let {
                            it.renameTo(vendorRaw)
                            gotVendor = true
                        }
                    }
                    // 不認得的檔名不直接丟：內容長得像檔案系統（ext4／RFS／
                    // YAFFS2／Android sparse／GPT）就當 system 候選，解出來
                    // 根目錄有 build.prop 才認。factoryfs.img、system.img.ext4
                    // 這類各家命名都走這條，不必逐個加名字；cache／userdata／
                    // vendor 等已知非 system 分區先排除，免得白解或認錯。
                    else -> if (!gotSystem && !isNonSystemPartition(name)) {
                        val src = PushbackInputStream(data, 2112)
                        val head = ByteArray(2112)
                        val n = src.readUpTo(head)
                        if (n > 0) src.unread(head, 0, n)
                        if (looksLikeFilesystem(head, n)) {
                            val candidate = File(tmp, "candidate.raw")
                            val probe = File(tmp, "probe")
                            var last = 0L
                            SparseImage.writeRaw(src, candidate) {
                                if (it - last >= 8L shl 20) {
                                    last = it
                                    progress(Stage.UNPACK, it)
                                }
                            }
                            val isSystem = runCatching {
                                extractSystem(candidate, probe, {})
                                File(probe, "build.prop").isFile
                            }.getOrDefault(false)
                            if (probe.exists()) sys.deleteTree(probe)
                            if (isSystem) {
                                candidate.renameTo(raw)
                                gotSystem = true
                            } else {
                                candidate.delete()
                            }
                        }
                    }
                }
                // 早停條件除了 system／boot／vendor（或 Odin 的
                // factoryfs+zImage）齊全，還要 recovery 有著落：
                // recovery.img 已收到，或客體 ramdisk 能合成原廠
                // recovery（老三星形狀）。兩者都沒有就繼續掃——
                // recovery.img 排在後面的包以前會被早停漏收；
                // 真的沒有的包掃到結尾為止，代價只是多掃一段。
                val baseReady = (gotSystem && (boot != null || ramdisk != null) && gotVendor) ||
                    (gotFactoryFs && zImage != null)
                if (baseReady && recovery == null && !recoveryChecked) {
                    recoveryChecked = true
                    recoverySynthesizable = runCatching {
                        val rd = boot?.let { Ramdisk.fromBootImage(it) } ?: ramdisk
                            ?: zImage?.let { Ramdisk.fromZImage(it) }
                        rd != null && Recovery.synthesizable(rd)
                    }.getOrDefault(false)
                }
                !(baseReady && (recovery != null || recoverySynthesizable))
            }
            val bootRamdisk = boot?.let { Ramdisk.fromBootImage(it) } ?: ramdisk
                ?: zImage?.let { Ramdisk.fromZImage(it) }
                ?: throw IOException("壓縮檔裡找不到 boot.img、ramdisk.img 或 zImage")
            if (!gotSystem) throw IOException("壓縮檔裡找不到 system 映像（認得的檔名或含 build.prop 的檔案系統映像）")
            // Odin 的 zImage 就是原廠 kernel，保留給分區備份組 boot.img；
            // 只有真的用它當 ramdisk 來源時才保留，混合包不配錯對。
            if (boot == null && ramdisk == null) {
                zImage?.let { File(tmp, "kernel").writeBytes(it) }
            }

            progress(Stage.SYSTEM, 0)
            val system = File(tree, "system")
            // RFS 的 .btfs 帶 uid/gid：先記下（路徑換成啟用後的位置，
            // rename 後 inode 不變），啟用後追記進 owners 對照表。
            val ownerEntries = ArrayList<Triple<File, Int, Int>>()
            extractSystem(raw, system, { if (it % 100 == 0) progress(Stage.SYSTEM, it.toLong()) }) { file, uid, gid ->
                val rel = file.path.removePrefix(tree.path)
                ownerEntries.add(Triple(File(paths.tree.path + rel), uid, gid))
            }
            raw.delete()
            if (gotVendor) {
                extractSystem(
                    raw = vendorRaw, dest = File(tree, "vendor"),
                    partition = "vendor", progress = {},
                )
                vendorRaw.delete()
            }

            progress(Stage.BOOT, 0)
            Ramdisk.extract(bootRamdisk, tree, sys)
            if (!File(tree, "init").isFile || !File(tree, "init.rc").isFile) {
                throw IOException("ramdisk 裡沒有 init 或 init.rc")
            }

            progress(Stage.CONFIGURE, 0)
            val prop = File(system, "build.prop")
            if (!prop.isFile) throw IOException("system 裡沒有 build.prop")
            var info = FirmwareInfo.parseBuildProp(prop.readText())
            // 1.x 的模擬器映像沒寫 ABI，改看 libc 的 ELF 檔頭
            // （64 位元映像的 libc 在 lib64，舊映像在 lib）。
            if (info.abi == "?") {
                val detected = elfAbi(File(system, "lib64/libc.so")).takeIf { it != "?" }
                    ?: elfAbi(File(system, "lib/libc.so"))
                info = info.copy(abi = detected)
            }
            if (info.abi !in FirmwareInfo.SUPPORTED_ABIS) {
                throw IOException("只支援 ARM 韌體（armeabi / armeabi-v7a / arm64-v8a；這份是 ${info.abi}）")
            }
            val profile = info.profile
                ?: throw IOException("不支援 Android ${info.release}（API ${info.sdk}）：沒有對應的啟動設定")
            info = info.withDisplay(profile)
            for (d in listOf("data", "cache", "mnt/sdcard", "proc", "sys")) File(tree, d).mkdirs()
            Tweaks.apply(tree, sys, info, profile)

            if (paths.tree.exists()) sys.deleteTree(paths.tree)
            if (!tree.renameTo(paths.tree)) throw IOException("無法啟用新系統")
            // recovery：新韌體有 recovery.img 就換上（驗位元數）；沒有
            // 但客體 ramdisk 能合成原廠 recovery（老三星 Odin 形狀：
            // recovery 住 zImage initramfs）就合成一份預設帶上；
            // 用戶自己上載的那份不被合成蓋掉。都沒有才保留舊映像，
            // 位元數跟新客體不符時清掉，免得拿錯位元數的 recovery 開機。
            val recoveryImage = recovery
            val keepUpload = recoveryImage == null && paths.recoveryImage.isFile &&
                Recovery.classify(paths).second == Recovery.Source.UPLOAD
            if (recoveryImage != null) {
                runCatching { Recovery.install(paths, sys, recoveryImage, info.is64Bit, Recovery.Source.FIRMWARE) }
                    .onFailure {
                        if (paths.recovery.exists()) sys.deleteTree(paths.recovery)
                        paths.recoveryImage.delete()
                    }
            } else if (!keepUpload && runCatching {
                    Recovery.installFromRamdisk(paths, sys, bootRamdisk, info.is64Bit)
                }.getOrDefault(false)) {
                // 已合成原廠 recovery 樹（來源標 firmware）。
            } else if (paths.recoveryImage.isFile) {
                runCatching {
                    Recovery.install(paths, sys, paths.recoveryImage.readBytes(), info.is64Bit)
                }.onFailure {
                    if (paths.recovery.exists()) sys.deleteTree(paths.recovery)
                    paths.recoveryImage.delete()
                }
            } else if (paths.recovery.exists()) {
                sys.deleteTree(paths.recovery)
            }
            val keptKernel = File(tmp, "kernel")
            if (keptKernel.isFile) keptKernel.copyTo(paths.kernel, overwrite = true) else paths.kernel.delete()
            paths.owners.delete()
            // Tweaks 可能已刪掉部分檔案；只登記啟用後還在的項目。
            FileOwners.append(
                paths.owners, sys,
                ownerEntries.filter { it.first.exists() || sys.isSymlink(it.first) },
            )
            paths.sdcard.mkdirs()
            info.save(paths.info)
            return info
        } finally {
            clean(tmp, tree)
        }
    }

    /** 檔頭嗅探：我們解得開的檔案系統形狀（ext2/3/4、RFS、YAFFS2、sparse、GPT）。 */
    private fun looksLikeFilesystem(head: ByteArray, n: Int): Boolean =
        (n >= 4 && head.u32(0) == 0xed26ff3aL) || // Android sparse，內層解開再驗
            (n >= 1082 && head.u16(1080) == 0xEF53) || // ext2/3/4 超級區塊標記
            (n >= 520 && String(head, 512, 8, Charsets.US_ASCII) == "EFI PART") ||
            Rfs.matches(head.copyOf(minOf(n, head.size))) ||
            Yaffs2.matches(head.copyOf(minOf(n, head.size)))

    /** 已知非 system 的分區名（vendor/cache/userdata…）：內容再像也不當 system。 */
    private fun isNonSystemPartition(name: String): Boolean {
        val base = name.substringAfterLast('/').lowercase()
        if (base.startsWith("system_ext")) return true
        val tokens = base.split(Regex("[^a-z0-9]+")).filter { it.isNotEmpty() }.toSet()
        return tokens.any {
            it in setOf(
                "vendor", "product", "odm", "cache", "userdata", "data", "modem",
                "radio", "hidden", "preload", "efs", "persist", "metadata", "misc",
                "oem", "cust", "dtbo", "vbmeta", "super", "boot", "recovery",
            )
        }
    }

    private fun extractSystem(
        raw: File, dest: File, progress: (Int) -> Unit,
        ownerSink: ((File, Int, Int) -> Unit)? = null,
    ) = extractSystem(raw, dest, "system", progress, ownerSink)

    private fun extractSystem(
        raw: File, dest: File, partition: String, progress: (Int) -> Unit,
        ownerSink: ((File, Int, Int) -> Unit)? = null,
    ) {
        val head = ByteArray(2112)
        raw.inputStream().use { it.readUpTo(head) }
        if (Rfs.matches(head)) {
            Rfs(raw).use { it.extract(dest, sys, progress, ownerSink) }
        } else if (Yaffs2.matches(head)) {
            raw.inputStream().buffered(1 shl 16).use { Yaffs2.extract(it, dest, sys, progress) }
        } else {
            // 較新的 SDK 映像是 GPT 磁碟映像:真正的分割區在 1 MiB 之後。
            val offset = Gpt.partitionOffset(raw, partition)
            Ext4(raw, offset).use { it.extract(dest, sys, progress) }
        }
    }

    private fun elfAbi(file: File): String {
        if (sys.isSymlink(file) || !file.isFile) return "?"
        val head = ByteArray(20)
        file.inputStream().use { it.readUpTo(head) }
        val elf = head[0] == 0x7f.toByte() && String(head, 1, 3, Charsets.US_ASCII) == "ELF"
        if (!elf) return "?"
        return when (head.u16(18)) {
            40 -> if (head[4] == 1.toByte()) "armeabi" else "?"
            183 -> "arm64-v8a"
            3 -> "x86"
            62 -> "x86_64"
            else -> "?"
        }
    }

    private fun clean(vararg files: File) {
        for (f in files) if (f.exists()) sys.deleteTree(f)
    }

    private fun readBounded(input: InputStream, limit: Int): ByteArray {
        val out = ByteArrayOutputStream()
        val buf = ByteArray(65536)
        while (true) {
            val n = input.read(buf)
            if (n < 0) break
            out.write(buf, 0, n)
            if (out.size() > limit) throw IOException("檔案過大")
        }
        return out.toByteArray()
    }
}
