package app.retrobox

import android.hardware.HardwareBuffer
import android.os.Build

/** GPU 直接呈現橋（librbpresent.so，API 29+）：把 HardwareBuffer
 *  handle 經 unix socket 送給 rbgl，rbgl 直接 blit 進來。 */
object PresentBridge {
    private val loaded: Boolean = runCatching {
        if (Build.VERSION.SDK_INT >= 29) System.loadLibrary("rbpresent")
        Build.VERSION.SDK_INT >= 29
    }.getOrDefault(false)

    fun available(): Boolean = loaded

    fun send(socketPath: String, buffer: HardwareBuffer): Boolean =
        loaded && runCatching { sendBuffer(socketPath, buffer) }.getOrDefault(false)

    private external fun sendBuffer(path: String, buffer: HardwareBuffer): Boolean
}
