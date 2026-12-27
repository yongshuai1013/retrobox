// SPDX-License-Identifier: GPL-2.0-or-later
// GPU 直接呈現的宿主橋：把 Java HardwareBuffer 的 handle 經 unix
// socket 送給 rbgl 渲染器行程（AHardwareBuffer_sendHandleToUnixSocket，
// API 29+）。rbgl 以 EGLImage 綁 FBO 直接 blit 客體畫面進來，
// GuestView 用 Bitmap.wrapHardwareBuffer 零拷貝呈現。
#include <jni.h>
#include <android/hardware_buffer_jni.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <string.h>

extern "C" JNIEXPORT jboolean JNICALL
Java_app_retrobox_PresentBridge_sendBuffer(JNIEnv* env, jobject, jstring path,
                                           jobject buffer) {
    const char* p = env->GetStringUTFChars(path, nullptr);
    if (!p) return JNI_FALSE;
    AHardwareBuffer* hb = AHardwareBuffer_fromHardwareBuffer(env, buffer);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    bool ok = false;
    if (hb && fd >= 0) {
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        strncpy(a.sun_path, p, sizeof(a.sun_path) - 1);
        if (connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) {
            ok = AHardwareBuffer_sendHandleToUnixSocket(hb, fd) == 0;
        }
    }
    if (fd >= 0) close(fd);
    env->ReleaseStringUTFChars(path, p);
    return ok ? JNI_TRUE : JNI_FALSE;
}
