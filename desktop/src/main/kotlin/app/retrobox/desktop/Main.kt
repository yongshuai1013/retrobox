package app.retrobox.desktop

import app.retrobox.core.*
import java.awt.image.BufferedImage
import java.io.File
import java.net.StandardProtocolFamily
import java.net.UnixDomainSocketAddress
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.channels.ServerSocketChannel
import java.nio.channels.SocketChannel
import java.nio.file.Files
import java.nio.file.attribute.PosixFilePermission
import java.util.concurrent.CopyOnWriteArrayList
import javax.imageio.ImageIO
import kotlin.concurrent.thread
import kotlin.system.exitProcess

/** java.nio 版本的 [Sys]。 */
object DesktopSys : Sys {
    override fun symlink(target: String, link: File) {
        Files.createSymbolicLink(link.toPath(), File(target).toPath())
    }

    override fun readlink(path: String): String? = try {
        val p = File(path).toPath()
        if (Files.isSymbolicLink(p)) Files.readSymbolicLink(p).toString() else null
    } catch (e: Exception) {
        null
    }

    override fun chmod(file: File, mode: Int) {
        val order = listOf(
            PosixFilePermission.OWNER_READ, PosixFilePermission.OWNER_WRITE, PosixFilePermission.OWNER_EXECUTE,
            PosixFilePermission.GROUP_READ, PosixFilePermission.GROUP_WRITE, PosixFilePermission.GROUP_EXECUTE,
            PosixFilePermission.OTHERS_READ, PosixFilePermission.OTHERS_WRITE, PosixFilePermission.OTHERS_EXECUTE,
        )
        Files.setPosixFilePermissions(file.toPath(), order.filterIndexed { i, _ -> mode and (256 shr i) != 0 }.toSet())
    }

    override fun stat(file: File): Stat? {
        val p = file.toPath()
        return try {
            val posix = Files.readAttributes(p, PosixFileAttributes::class.java, LinkOption.NOFOLLOW_LINKS)
            @Suppress("UNCHECKED_CAST")
            val unix = Files.readAttributes(p, "unix:*", LinkOption.NOFOLLOW_LINKS) as Map<String, Any?>
            fun num(key: String): Long = (unix[key] as? Number)?.toLong() ?: 0
            var mode = num("mode").toInt()
            if (mode and 0xF000 == 0) {
                // unix:mode 沒給型別位元時用 posix 屬性拼
                val typeBits = when {
                    posix.isRegularFile -> 0x8000
                    posix.isDirectory -> 0x4000
                    posix.isSymbolicLink -> 0xA000
                    posix.isOther -> 0x1000
                    else -> 0
                }
                var perm = 0
                for (pp in posix.permissions()) {
                    perm = perm or when (pp) {
                        PosixFilePermission.OWNER_READ -> 0x100
                        PosixFilePermission.OWNER_WRITE -> 0x80
                        PosixFilePermission.OWNER_EXECUTE -> 0x40
                        PosixFilePermission.GROUP_READ -> 0x20
                        PosixFilePermission.GROUP_WRITE -> 0x10
                        PosixFilePermission.GROUP_EXECUTE -> 0x8
                        PosixFilePermission.OTHERS_READ -> 0x4
                        PosixFilePermission.OTHERS_WRITE -> 0x2
                        PosixFilePermission.OTHERS_EXECUTE -> 0x1
                    }
                }
                mode = typeBits or perm
            }
            Stat(
                mode, posix.size(), num("uid").toInt(), num("gid").toInt(),
                posix.lastModifiedTime().to(TimeUnit.SECONDS),
                num("dev"), num("ino"), num("nlink").toInt(), num("rdev"),
            )
        } catch (e: Exception) {
            null
        }
    }

    override fun kill(pid: Int) {
        ProcessHandle.of(pid.toLong()).ifPresent { it.destroyForcibly() }
    }

    override fun inputServer(socket: File): InputServer {
        socket.delete()
        val server = ServerSocketChannel.open(StandardProtocolFamily.UNIX)
        server.bind(UnixDomainSocketAddress.of(socket.path))
        val clients = CopyOnWriteArrayList<SocketChannel>()
        thread(isDaemon = true) {
            while (server.isOpen) {
                val c = runCatching { server.accept() }.getOrNull() ?: break
                val hello = ByteBuffer.allocate(256)
                c.read(hello)
                println("[input] 連線 " + String(hello.array(), 0, hello.position()).trim())
                clients.add(c)
            }
        }
        return object : InputServer {
            override fun send(data: ByteArray) {
                for (c in clients) {
                    try {
                        val b = ByteBuffer.wrap(data)
                        while (b.hasRemaining()) c.write(b)
                    } catch (e: Exception) {
                        clients.remove(c)
                    }
                }
            }

            override fun close() {
                server.close()
                clients.forEach { runCatching { it.close() } }
            }
        }
    }
}

private fun screenshot(paths: GuestPaths, info: FirmwareInfo, out: File) {
    FrameSource(paths.framebuffer, paths.flip, info.width, info.height).use { src ->
        val buf = ByteBuffer.allocateDirect(info.width * info.height * 2).order(ByteOrder.LITTLE_ENDIAN)
        if (!src.poll(buf, force = true)) {
            println("還沒有畫面")
            return
        }
        val img = BufferedImage(info.width, info.height, BufferedImage.TYPE_INT_RGB)
        val s = buf.asShortBuffer()
        for (y in 0 until info.height) for (x in 0 until info.width) {
            val v = s.get().toInt() and 0xffff
            val r = v shr 11
            val g = (v shr 5) and 63
            val b = v and 31
            img.setRGB(x, y, ((r * 255 / 31) shl 16) or ((g * 255 / 63) shl 8) or (b * 255 / 31))
        }
        ImageIO.write(img, "png", out)
        println("截圖 ${out.path}")
    }
}

/**
 * 用法：
 *   import <韌體壓縮檔> <資料夾>
 *   run <資料夾> <qemu> <binderd> [radiod]   （7.x 以下傳 qemu-arm、8.0 arm64 傳 qemu-aarch64）
 *       （設定 RB_GPU=<渲染器>:<客體函式庫資料夾> 開啟 GPU 加速）
 *       tap x y | swipe x1 y1 x2 y2 | key back|home|menu|search|power | screen
 *       shot f.png | diag f.zip | wait 秒 | host <radiod 訊息> | quit
 */
fun main(args: Array<String>) {
    when (args.getOrNull(0)) {
        "import" -> {
            val paths = GuestPaths(File(args[2]).absoluteFile)
            val t0 = System.currentTimeMillis()
            var last = ""
            val info = File(args[1]).inputStream().use { stream ->
                Importer(DesktopSys, paths).import(stream) { stage, n ->
                    val line = "$stage $n"
                    if (stage.name != last) println(line)
                    last = stage.name
                }
            }
            println("完成：$info（${(System.currentTimeMillis() - t0) / 1000} 秒）")
        }
        "run" -> {
            val paths = GuestPaths(File(args[1]).absoluteFile)
            val info = FirmwareInfo.load(paths.info) ?: error("尚未匯入韌體")
            val config = RunConfig(
                qemu = File(args[2]).absoluteFile,
                // 桌面一次只跑一套,傳入的引擎依韌體 ABI 選用(qemu64 欄位放同一支即可)
                qemu64 = File(args[2]).absoluteFile,
                binderd = File(args[3]).absoluteFile,
                radiod = args.getOrNull(4)?.let { File(it).absoluteFile },
                timeZone = "Asia/Taipei", language = "zh", country = "TW",
                verbose = System.getenv("RB_VERBOSE") != null,
                // 例：RB_GUEST_ENV=GUEST_NO_MEMFD=1
                extraEnv = System.getenv("RB_GUEST_ENV")?.split(',')
                    ?.associate { it.substringBefore('=') to it.substringAfter('=') } ?: emptyMap(),
                gpu = System.getenv("RB_GPU")?.let {
                    GpuConfig(File(it.substringBefore(':')).absoluteFile, File(it.substringAfter(':')).absoluteFile)
                },
            )
            val runner = GuestRunner(DesktopSys, paths, config, info)
            runner.radioListener = { println("[radio] $it") }
            runner.start { reason, detail ->
                println("[run] 停止：$reason $detail")
                exitProcess(if (reason == StopReason.REQUESTED) 0 else 2)
            }
            Runtime.getRuntime().addShutdownHook(Thread { runner.killAll() })
            println("[run] 已啟動" + (runner.gpuName?.let { "（GPU：$it）" } ?: "（軟體繪圖）"))
            commands(runner, paths, info)
            runner.stop()
        }
        else -> {
            System.err.println("用法：import <韌體> <資料夾> | run <資料夾> <qemu-arm|qemu-aarch64> <binderd> [radiod]")
            exitProcess(1)
        }
    }
}

private fun commands(runner: GuestRunner, paths: GuestPaths, info: FirmwareInfo) {
    fun now() = System.nanoTime()
    val evBytes = if (info.is64Bit) 24 else 16
    fun touch(x: Int, y: Int) = runner.sendInput(InputEvents.touchFrame(listOf(InputEvents.Pointer(0, x, y)), now(), evBytes))
    fun release() = runner.sendInput(InputEvents.touchFrame(emptyList(), now(), evBytes))
    val keys = mapOf(
        "back" to InputEvents.KEY_BACK, "home" to InputEvents.KEY_HOME, "menu" to InputEvents.KEY_MENU,
        "search" to InputEvents.KEY_SEARCH, "power" to InputEvents.KEY_POWER,
    )
    while (true) {
        val line = readlnOrNull() ?: break
        val a = line.trim().split(' ')
        when (a[0]) {
            "tap" -> {
                touch(a[1].toInt(), a[2].toInt())
                Thread.sleep(120)
                release()
            }
            "swipe" -> {
                val (x1, y1, x2, y2) = a.drop(1).map { it.toInt() }
                for (i in 0..12) {
                    touch(x1 + (x2 - x1) * i / 12, y1 + (y2 - y1) * i / 12)
                    Thread.sleep(30)
                }
                release()
            }
            "key" -> keys[a[1]]?.let {
                runner.sendInput(InputEvents.key(it, true, now(), evBytes))
                Thread.sleep(100)
                runner.sendInput(InputEvents.key(it, false, now(), evBytes))
            }
            "shot" -> screenshot(paths, info, File(a[1]))
            "diag" -> File(a[1]).outputStream().use { Diagnostics.write(paths, "desktop", it, DesktopSys) }
            "wait" -> Thread.sleep(a[1].toLong() * 1000)
            "screen" -> println("螢幕 " + if (runner.screenOn) "開" else "關")
            "host" -> runner.radioSend(line.trim().substringAfter(' '))
            "quit" -> return
        }
    }
}
