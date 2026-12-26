package app.retrobox

import android.net.LocalServerSocket
import android.net.LocalSocket
import android.net.LocalSocketAddress
import android.system.ErrnoException
import android.system.Os
import android.system.OsConstants
import app.retrobox.core.InputServer
import app.retrobox.core.Stat
import app.retrobox.core.Sys
import java.io.File
import java.io.IOException
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.Executors
import java.util.concurrent.RejectedExecutionException
import kotlin.concurrent.thread

object AndroidSys : Sys {
    override fun symlink(target: String, link: File) = Os.symlink(target, link.path)

    override fun readlink(path: String): String? = try {
        Os.readlink(path)
    } catch (e: ErrnoException) {
        null
    }

    override fun chmod(file: File, mode: Int) = Os.chmod(file.path, mode)

    override fun stat(file: File): app.retrobox.core.Stat? = try {
        val s = Os.lstat(file.path)
        app.retrobox.core.Stat(
            s.st_mode, s.st_size, s.st_uid, s.st_gid, s.st_mtime,
            s.st_dev, s.st_ino, s.st_nlink.toInt(), s.st_rdev,
        )
    } catch (e: ErrnoException) {
        null
    }

    override fun kill(pid: Int) {
        try {
            Os.kill(pid, OsConstants.SIGKILL)
        } catch (e: ErrnoException) {
            // 行程已經結束
        }
    }

    override fun inputServer(socket: File): InputServer = LocalInputServer(socket)
}

/** 引擎打開客體的 /dev/input/event0 時會連到這個 socket，先送一行自我介紹。 */
private class LocalInputServer(path: File) : InputServer {
    private val bound = LocalSocket()
    private val server: LocalServerSocket
    private val clients = CopyOnWriteArrayList<LocalSocket>()
    private val sender = Executors.newSingleThreadExecutor()

    init {
        path.delete()
        bound.bind(LocalSocketAddress(path.path, LocalSocketAddress.Namespace.FILESYSTEM))
        server = LocalServerSocket(bound.fileDescriptor)
        thread(name = "input-accept", isDaemon = true) {
            while (true) {
                val client = try {
                    server.accept()
                } catch (e: IOException) {
                    break
                }
                try {
                    client.inputStream.read(ByteArray(256))
                    clients.add(client)
                } catch (e: IOException) {
                    client.close()
                }
            }
        }
    }

    override fun send(data: ByteArray) {
        try {
            sender.execute {
                for (c in clients) {
                    try {
                        c.outputStream.write(data)
                    } catch (e: IOException) {
                        clients.remove(c)
                    }
                }
            }
        } catch (e: RejectedExecutionException) {
            // 客體正在關閉
        }
    }

    override fun close() {
        sender.shutdown()
        try {
            Os.shutdown(bound.fileDescriptor, OsConstants.SHUT_RDWR) // 讓 accept() 返回
        } catch (e: ErrnoException) {
            // 忽略
        }
        runCatching { bound.close() }
        clients.forEach { runCatching { it.close() } }
    }
}
