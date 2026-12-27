// RetroBox GPU 渲染器（主機端）。
//
// 客體裡的 emugl 函式庫（AOSP 4.1.2 模擬器 GPU 模擬，Apache 2.0）把 GL 指令
// 經 unix socket 送到這裡，用主機（手機）的 EGL／GLES 執行；
// 合成好的畫面轉成 RGB565 寫回客體的 framebuffer 檔，沿用原本的顯示管線。
//
// 解碼器由 AOSP 的 emugen 產生；本檔參考 AOSP libOpenglRender 的設計重新寫成
// 精簡版（沒有子視窗、可在手機 GPU 上使用、行程結束時回收資源）。
//
// 用法：librbgl.so --socket <路徑> --fb <fb0> --flip <flip> --width W --height H
//                  [--fps N] [--dpi N] [-v]
// 就緒時在 stdout 印 "ready <GPU 名稱>"；stdin 關閉時結束。

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES/gl.h>
#include <GLES/glext.h>

#include "GL2Decoder.h"
#include "GLDecoder.h"
#include "IOStream.h"
#include "renderControl_dec.h"

#ifndef EGL_OPENGL_ES3_BIT_KHR
#define EGL_OPENGL_ES3_BIT_KHR 0x40
#endif

namespace {

bool g_verbose = false;

void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void logf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("rbgl: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}
#define VLOG(...) do { if (g_verbose) logf(__VA_ARGS__); } while (0)

// ---------------------------------------------------------------------------
// EGL／GLES 函式表（執行期載入，Android 與桌面 Mesa 通用）

struct Egl {
#define EGL_FN(n) decltype(&::n) n;
    EGL_FN(eglGetDisplay) EGL_FN(eglInitialize) EGL_FN(eglBindAPI) EGL_FN(eglGetConfigs)
    EGL_FN(eglChooseConfig) EGL_FN(eglGetConfigAttrib) EGL_FN(eglCreateContext) EGL_FN(eglDestroyContext)
    EGL_FN(eglCreatePbufferSurface) EGL_FN(eglDestroySurface) EGL_FN(eglMakeCurrent)
    EGL_FN(eglGetCurrentContext) EGL_FN(eglGetCurrentSurface) EGL_FN(eglQueryString) EGL_FN(eglGetError)
    EGL_FN(eglReleaseThread) EGL_FN(eglGetProcAddress)
#undef EGL_FN
    PFNEGLCREATEIMAGEKHRPROC eglCreateImageKHR;
    PFNEGLDESTROYIMAGEKHRPROC eglDestroyImageKHR;
} egl;

struct Gl {
    void* lib;
#define GL_FN(ret, name, args) ret (GL_APIENTRY* name) args;
    GL_FN(const GLubyte*, glGetString, (GLenum))
    GL_FN(void, glGetIntegerv, (GLenum, GLint*))
    GL_FN(void, glGenTextures, (GLsizei, GLuint*))
    GL_FN(void, glBindTexture, (GLenum, GLuint))
    GL_FN(void, glDeleteTextures, (GLsizei, const GLuint*))
    GL_FN(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*))
    GL_FN(void, glTexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void*))
    GL_FN(void, glCopyTexSubImage2D, (GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei))
    GL_FN(void, glTexParameteri, (GLenum, GLenum, GLint))
    GL_FN(void, glPixelStorei, (GLenum, GLint))
    GL_FN(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*))
    GL_FN(void, glViewport, (GLint, GLint, GLsizei, GLsizei))
    GL_FN(void, glEnable, (GLenum))
    GL_FN(void, glDisable, (GLenum))
    GL_FN(void, glDrawArrays, (GLenum, GLint, GLsizei))
    GL_FN(void, glFlush, ())
    GL_FN(void, glFinish, ())
    GL_FN(GLenum, glGetError, ())
    GL_FN(void, glEGLImageTargetTexture2DOES, (GLenum, void*))
    GL_FN(void, glEGLImageTargetRenderbufferStorageOES, (GLenum, void*))
    // ES1
    GL_FN(void, glTexEnvi, (GLenum, GLenum, GLint))
    GL_FN(void, glClientActiveTexture, (GLenum))
    GL_FN(void, glEnableClientState, (GLenum))
    GL_FN(void, glTexCoordPointer, (GLint, GLenum, GLsizei, const void*))
    GL_FN(void, glVertexPointer, (GLint, GLenum, GLsizei, const void*))
    GL_FN(void, glGenFramebuffersOES, (GLsizei, GLuint*))
    GL_FN(void, glBindFramebufferOES, (GLenum, GLuint))
    GL_FN(void, glFramebufferTexture2DOES, (GLenum, GLenum, GLenum, GLuint, GLint))
    GL_FN(GLenum, glCheckFramebufferStatusOES, (GLenum))
    GL_FN(void, glDeleteFramebuffersOES, (GLsizei, const GLuint*))
    // ES2
    GL_FN(void, glBindFramebuffer, (GLenum, GLuint))
#undef GL_FN
} gl1, gl2;

void* openFirst(std::initializer_list<const char*> names) {
    for (const char* n : names) {
        if (!n || !*n) continue;
        void* h = dlopen(n, RTLD_NOW | RTLD_GLOBAL);
        if (h) return h;
    }
    return nullptr;
}

void* g_eglLib;

void* lookup(void* lib, const char* name) {
    void* p = lib ? dlsym(lib, name) : nullptr;
    if (!p && egl.eglGetProcAddress) p = reinterpret_cast<void*>(egl.eglGetProcAddress(name));
    return p;
}

bool loadEgl() {
    g_eglLib = openFirst({getenv("ANDROID_EGL_LIB"), "libEGL.so", "libEGL.so.1"});
    if (!g_eglLib) return false;
    egl.eglGetProcAddress = reinterpret_cast<decltype(egl.eglGetProcAddress)>(dlsym(g_eglLib, "eglGetProcAddress"));
#define LOAD(n) egl.n = reinterpret_cast<decltype(egl.n)>(lookup(g_eglLib, #n)); if (!egl.n) return false;
    LOAD(eglGetDisplay) LOAD(eglInitialize) LOAD(eglBindAPI) LOAD(eglGetConfigs) LOAD(eglChooseConfig)
    LOAD(eglGetConfigAttrib) LOAD(eglCreateContext) LOAD(eglDestroyContext) LOAD(eglCreatePbufferSurface)
    LOAD(eglDestroySurface) LOAD(eglMakeCurrent) LOAD(eglGetCurrentContext) LOAD(eglGetCurrentSurface)
    LOAD(eglQueryString) LOAD(eglGetError) LOAD(eglReleaseThread)
#undef LOAD
    egl.eglCreateImageKHR = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(egl.eglGetProcAddress("eglCreateImageKHR"));
    egl.eglDestroyImageKHR = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(egl.eglGetProcAddress("eglDestroyImageKHR"));
    return egl.eglCreateImageKHR && egl.eglDestroyImageKHR;
}

bool loadGl(Gl& g, std::initializer_list<const char*> names) {
    g.lib = openFirst(names);
    if (!g.lib) return false;
#define LOAD(n) g.n = reinterpret_cast<decltype(g.n)>(lookup(g.lib, #n));
    LOAD(glGetString) LOAD(glGetIntegerv) LOAD(glGenTextures) LOAD(glBindTexture) LOAD(glDeleteTextures)
    LOAD(glTexImage2D) LOAD(glTexSubImage2D) LOAD(glCopyTexSubImage2D) LOAD(glTexParameteri) LOAD(glPixelStorei)
    LOAD(glReadPixels) LOAD(glViewport) LOAD(glEnable) LOAD(glDisable) LOAD(glDrawArrays) LOAD(glFlush)
    LOAD(glFinish) LOAD(glGetError) LOAD(glEGLImageTargetTexture2DOES) LOAD(glEGLImageTargetRenderbufferStorageOES)
    LOAD(glTexEnvi) LOAD(glClientActiveTexture) LOAD(glEnableClientState) LOAD(glTexCoordPointer)
    LOAD(glVertexPointer) LOAD(glGenFramebuffersOES) LOAD(glBindFramebufferOES) LOAD(glFramebufferTexture2DOES)
    LOAD(glCheckFramebufferStatusOES) LOAD(glDeleteFramebuffersOES) LOAD(glBindFramebuffer)
#undef LOAD
    return g.glGetString && g.glBindTexture && g.glCopyTexSubImage2D && g.glEGLImageTargetTexture2DOES;
}

void* gl1Proc(const char* name, void*) { return lookup(gl1.lib, name); }
void* gl2Proc(const char* name, void*) { return lookup(gl2.lib, name); }

// ---------------------------------------------------------------------------
// 物件

EGLDisplay g_dpy;

/** FrameBuffer 自己的 context（建立 ColorBuffer、翻轉、讀回畫面都在這裡做）。 */
struct FbContext {
    EGLConfig config;
    EGLContext ctx;
    EGLSurface surf;
} g_fb;

/** 暫時切到 FrameBuffer context，離開時復原。呼叫前必須持有 g_lock。 */
struct BindFb {
    EGLContext prevCtx;
    EGLSurface prevDraw, prevRead;
    bool ok;
    BindFb() {
        prevCtx = egl.eglGetCurrentContext();
        prevDraw = egl.eglGetCurrentSurface(EGL_DRAW);
        prevRead = egl.eglGetCurrentSurface(EGL_READ);
        ok = egl.eglMakeCurrent(g_dpy, g_fb.surf, g_fb.surf, g_fb.ctx);
        if (!ok) logf("eglMakeCurrent(fb) 失敗 0x%x", egl.eglGetError());
    }
    ~BindFb() {
        if (!egl.eglMakeCurrent(g_dpy, prevDraw, prevRead, prevCtx)) {
            // Do not strand the fb context as current on this thread: the
            // next BindFb on another thread would fail EGL_BAD_ACCESS and
            // colorbuffer creation (hence guest dequeue) would start
            // failing. Unbind outright; the guest resyncs its binding on
            // its next eglMakeCurrent (it no longer early-returns).
            logf("eglMakeCurrent(restore after fb) 失敗 0x%x，改為解除綁定", egl.eglGetError());
            egl.eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        }
    }
};

struct ColorBuffer {
    int width = 0, height = 0;
    GLenum format = GL_RGBA, type = GL_UNSIGNED_BYTE;
    GLuint tex = 0, blitTex = 0, fbo = 0;
    EGLImageKHR image = EGL_NO_IMAGE_KHR, blitImage = EGL_NO_IMAGE_KHR;
    int refs = 1;

    // 解構時必須持有 g_lock。
    ~ColorBuffer() {
        BindFb bind;
        if (fbo) gl1.glDeleteFramebuffersOES(1, &fbo);
        if (image != EGL_NO_IMAGE_KHR) egl.eglDestroyImageKHR(g_dpy, image);
        if (blitImage != EGL_NO_IMAGE_KHR) egl.eglDestroyImageKHR(g_dpy, blitImage);
        GLuint t[2] = {tex, blitTex};
        gl1.glDeleteTextures(2, t);
    }

    bool bindFbo() {
        if (fbo) {
            gl1.glBindFramebufferOES(GL_FRAMEBUFFER_OES, fbo);
            return true;
        }
        gl1.glGenFramebuffersOES(1, &fbo);
        gl1.glBindFramebufferOES(GL_FRAMEBUFFER_OES, fbo);
        gl1.glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES, GL_TEXTURE_2D, tex, 0);
        if (gl1.glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) == GL_FRAMEBUFFER_COMPLETE_OES) return true;
        gl1.glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
        gl1.glDeleteFramebuffersOES(1, &fbo);
        fbo = 0;
        logf("ColorBuffer %dx%d 無法綁定 FBO", width, height);
        return false;
    }
};

struct Thread;

struct RenderContext {
    EGLContext ctx = EGL_NO_CONTEXT;
    int config = 0;
    bool es2 = false;
    uint32_t handle = 0;
    // Host thread this context is current on, or nullptr. A context is
    // current on at most one thread; nobody else may bind it (that is
    // what produced rcMakeCurrent EGL_BAD_ACCESS 0x3002 for HWUI: the
    // flush path bound the draw context on the swapping thread).
    Thread* owner = nullptr;
    GLDecoderContextData data;
    ~RenderContext() {
        if (ctx != EGL_NO_CONTEXT) egl.eglDestroyContext(g_dpy, ctx);
    }
};

struct WindowSurface {
    uint32_t handle = 0;
    EGLSurface surf = EGL_NO_SURFACE;
    int config = 0;
    int width = 0, height = 0;
    Thread* owner = nullptr;  // host thread it is current on, or nullptr
    // Resize requested by a non-owner thread (rcSetWindowColorBuffer
    // from create/swap on another guest thread). Destroying the old
    // pbuffer under the owner thread desyncs its binding, so the
    // realloc is deferred to the owner's next rcMakeCurrent, the same
    // shape as AE-Plus allocating surface storage on the owning thread.
    int pendingW = 0, pendingH = 0;
    std::shared_ptr<ColorBuffer> color;
    std::shared_ptr<RenderContext> drawCtx;
    ~WindowSurface() {
        if (surf != EGL_NO_SURFACE) egl.eglDestroySurface(g_dpy, surf);
    }
};

/** 每個客體行程持有的資源；行程消失時回收（原版 emugl 不回收，長時間執行會一直漏）。 */
struct Client {
    int connections = 0;
    std::map<uint32_t, int> colorRefs;
    std::set<uint32_t> contexts, windows;
};

std::mutex g_lock;
std::map<uint32_t, std::shared_ptr<ColorBuffer>> g_colors;
std::map<uint32_t, std::shared_ptr<RenderContext>> g_contexts;
std::map<uint32_t, std::shared_ptr<WindowSurface>> g_windows;
std::map<pid_t, Client> g_clients;
uint32_t g_nextHandle = 0;

uint32_t newHandle() {
    do {
        ++g_nextHandle;
    } while (g_nextHandle == 0 || g_colors.count(g_nextHandle) || g_contexts.count(g_nextHandle) ||
             g_windows.count(g_nextHandle));
    return g_nextHandle;
}

template <typename M>
typename M::mapped_type find(M& m, uint32_t h) {
    auto it = m.find(h);
    return it == m.end() ? nullptr : it->second;
}

void unrefColor(uint32_t h, int n) {
    auto it = g_colors.find(h);
    if (it == g_colors.end()) return;
    it->second->refs -= n;
    if (it->second->refs <= 0) g_colors.erase(it);
}

void releaseClient(Client& c) {
    for (uint32_t h : c.windows) g_windows.erase(h);
    for (uint32_t h : c.contexts) g_contexts.erase(h);
    for (auto& r : c.colorRefs) unrefColor(r.first, r.second);
}

/** 每條連線（客體的每個 GL 執行緒）的狀態。 */
struct Thread {
    pid_t pid = 0;
    std::shared_ptr<RenderContext> ctx;
    std::shared_ptr<WindowSurface> draw, read;
    GLDecoder dec1;
    GL2Decoder dec2;
    renderControl_decoder_context_t rc;
};

thread_local Thread* t_thread = nullptr;

// Texture-upload observability (pairs with the guest encoder's
// rbgl gl1/gl2 tex lines by pid+dims+checksum): log what actually
// arrives at the host -- bound texture, host UNPACK_ALIGNMENT and a
// checksum over the received bytes -- then forward unchanged.
// glGetError is deliberately not called here: draining it would
// hide upload errors from the guest's own glGetError.
size_t texPixelBytes(GLenum format, GLenum type, GLsizei w, GLsizei h,
                     GLint alignment) {
    int components = 0, compBits = 0, packedBits = 0;
    switch (type) {
        case GL_UNSIGNED_BYTE: case GL_BYTE: compBits = 8; break;
        case GL_UNSIGNED_SHORT: case GL_SHORT: compBits = 16; break;
        case 0x8D61 /* GL_HALF_FLOAT_OES */: compBits = 16; break;
        case GL_FLOAT: case GL_FIXED: case GL_UNSIGNED_INT:
        case GL_INT: compBits = 32; break;
        case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_4_4_4_4:
        case GL_UNSIGNED_SHORT_5_5_5_1: packedBits = 16; break;
        case 0x84FA /* GL_UNSIGNED_INT_24_8_OES */: packedBits = 32; break;
        default: return 0;
    }
    switch (format) {
        case GL_ALPHA: case GL_LUMINANCE: case GL_DEPTH_COMPONENT:
            components = 1; break;
        case GL_LUMINANCE_ALPHA: components = 2; break;
        case GL_RGB: components = 3; break;
        case GL_RGBA: case 0x80E1 /* GL_BGRA_EXT */: components = 4; break;
        default: return 0;
    }
    if (w <= 0 || h <= 0 || alignment <= 0) return 0;
    size_t pixel = packedBits ? packedBits / 8
                              : components * compBits / 8;
    size_t line = pixel * (size_t)w;
    size_t aligned = (line + alignment - 1) / alignment * alignment;
    return aligned * (size_t)h;
}

void logTexUpload(const char* what, Gl& g, GLenum target, GLint level,
                  GLint xoff, GLint yoff, GLsizei w, GLsizei h,
                  GLenum format, GLenum type, const void* pixels) {
    static std::mutex s_mu;
    static std::map<pid_t, unsigned> s_counts;
    pid_t pid = t_thread ? t_thread->pid : -1;
    unsigned n;
    {
        std::lock_guard<std::mutex> l(s_mu);
        n = s_counts[pid]++;
    }
    if (!(n < 96 || (n % 1024) == 0)) return;
    GLint bound = 0, alignment = 0, activeUnit = 0;
    if (g.glGetIntegerv) {
        g.glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
        g.glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
        g.glGetIntegerv(GL_ACTIVE_TEXTURE, &activeUnit);
    }
    size_t bytes = pixels
        ? texPixelBytes(format, type, w, h, alignment) : 0;
    unsigned sum = 2166136261u;
    size_t hashed = bytes < (8u << 20) ? bytes : (8u << 20);
    const unsigned char* p = (const unsigned char*)pixels;
    size_t nz = 0;
    if (p) {
        for (size_t i = 0; i < hashed; i++) {
            sum = (sum ^ p[i]) * 16777619u;
            if (i < 4096 && p[i]) nz++;
        }
    }
    logf("tex #%u pid=%d %s target=0x%x level=%d off=%d,%d %dx%d "
         "fmt=0x%x type=0x%x align=%d unit=0x%x bound2d=%d "
         "bytes=%zu sum=%08x nz4k=%zu",
         n, pid, what, target, level, xoff, yoff, w, h, format,
         type, alignment, activeUnit, bound, bytes,
         pixels ? sum : 0, nz);
}

template <bool ES2>
void hostTexImage2D(GLenum target, GLint level, GLint internal,
                    GLsizei w, GLsizei h, GLint border, GLenum format,
                    GLenum type, const void* pixels) {
    Gl& g = ES2 ? gl2 : gl1;
    logTexUpload("glTexImage2D", g, target, level, 0, 0, w, h,
                 format, type, pixels);
    (void)internal;
    g.glTexImage2D(target, level, internal, w, h, border, format,
                   type, pixels);
}

template <bool ES2>
void hostTexSubImage2D(GLenum target, GLint level, GLint xoff,
                       GLint yoff, GLsizei w, GLsizei h, GLenum format,
                       GLenum type, const void* pixels) {
    Gl& g = ES2 ? gl2 : gl1;
    logTexUpload("glTexSubImage2D", g, target, level, xoff, yoff, w, h,
                 format, type, pixels);
    g.glTexSubImage2D(target, level, xoff, yoff, w, h, format, type,
                      pixels);
}

// ---------------------------------------------------------------------------
// 螢幕輸出：RGB565 寫進客體 framebuffer 檔的兩頁，再更新 flip 檔。

struct Screen {
    int width = 480, height = 800, fps = 30, dpi = 240;
    uint16_t* pixels = nullptr;  // 兩頁
    uint32_t* flip = nullptr;    // {'FLIP', 頁, 序號, 頁數}
    uint32_t seq = 0;
    std::vector<uint8_t> rgba;
    int64_t lastPost = 0;
} g_screen;

constexpr uint32_t FLIP_MAGIC = 0x50494c46;

void* mapFile(const char* path, size_t size) {
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return nullptr;
    struct stat st;
    if (fstat(fd, &st) != 0 || static_cast<size_t>(st.st_size) < size) {
        if (ftruncate(fd, size) != 0) {
            close(fd);
            return nullptr;
        }
    }
    void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return p == MAP_FAILED ? nullptr : p;
}

int64_t nowNs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}


// ---------------------------------------------------------------------------
// GPU 直接呈現（4.x）：宿主 app 送兩支 HardwareBuffer handle 過來，
// post 時直接 blit ColorBuffer 紋理進去，跳過 readback/RGB565/
// framebuffer 檔/Bitmap 三段。舊路保留：present 未連/失敗走
// readback；present 成功時每秒仍 readback 一幀進 fb 供診斷截圖。
// 形狀借 AE-Plus OP_PRESENT_FRAMEBUFFER 設計，不搬碼。

struct Present {
    const char* socketPath = nullptr;
    const char* statePath = nullptr;
    void* pending[2] = {nullptr, nullptr};  // AHardwareBuffer*
    int pendingCount = 0;
    void* buffers[2] = {nullptr, nullptr};
    EGLImageKHR images[2] = {EGL_NO_IMAGE_KHR, EGL_NO_IMAGE_KHR};
    GLuint tex[2] = {0, 0}, fbo[2] = {0, 0};
    bool ready = false;
    bool failed = false;
    int64_t lastDiagFb = 0;
    unsigned posts = 0;
    int64_t statStart = 0;
    unsigned statPosts = 0;
} g_present;

void presentState(const char* s) {
    if (!g_present.statePath) return;
    int fd = open(g_present.statePath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) return;
    (void)!write(fd, s, strlen(s));
    close(fd);
}

void presentListener() {
    // AHardwareBuffer_recvHandleFromUnixSocket 為 API 29，dlopen 取，
    // 宿主舊版沒有就 present 不啟用、舊路照常。
    void* lib = dlopen("libandroid.so", RTLD_NOW);
    using RecvFn = int (*)(int, void**);
    using RelFn = void (*)(void*);
    RecvFn recvFn = lib ? reinterpret_cast<RecvFn>(
        dlsym(lib, "AHardwareBuffer_recvHandleFromUnixSocket")) : nullptr;
    RelFn relFn = lib ? reinterpret_cast<RelFn>(
        dlsym(lib, "AHardwareBuffer_release")) : nullptr;
    if (!recvFn) { logf("present: 無 AHardwareBuffer recv，走舊路"); return; }
    sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    if (strlen(g_present.socketPath) >= sizeof(addr.sun_path)) return;
    strcpy(addr.sun_path, g_present.socketPath);
    unlink(g_present.socketPath);
    int server = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (server < 0 || bind(server, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(server, 4) != 0) {
        logf("present: 監聽失敗 %s", strerror(errno));
        return;
    }
    chmod(g_present.socketPath, 0666);
    logf("present: 監聽 %s", g_present.socketPath);
    for (;;) {
        int fd = accept4(server, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) continue;
        void* hb = nullptr;
        int rc = recvFn(fd, &hb);
        close(fd);
        if (rc != 0 || !hb) { logf("present: recv handle 失敗 rc=%d", rc); continue; }
        std::lock_guard<std::mutex> l(g_lock);
        if (g_present.pendingCount >= 2) {
            // 新一輪（切換客體/重開）：舊 pending 釋放，ready 失效重建。
            for (int i = 0; i < 2; i++) {
                if (g_present.pending[i] && relFn) relFn(g_present.pending[i]);
                g_present.pending[i] = nullptr;
            }
            g_present.pendingCount = 0;
            g_present.ready = false;
            g_present.failed = false;
        }
        g_present.pending[g_present.pendingCount++] = hb;
        logf("present: 收到 buffer %d/2", g_present.pendingCount);
    }
}

/** 呼叫前持有 g_lock 且已 BindFb。把 pending buffers 建成 EGLImage FBO。 */
bool presentSetup() {
    if (g_present.ready) return true;
    if (g_present.failed || g_present.pendingCount < 2) return false;
    for (int i = 0; i < 2; i++) {
        if (g_present.images[i] != EGL_NO_IMAGE_KHR) {
            egl.eglDestroyImageKHR(g_dpy, g_present.images[i]);
            g_present.images[i] = EGL_NO_IMAGE_KHR;
        }
        if (g_present.fbo[i]) { gl1.glDeleteFramebuffersOES(1, &g_present.fbo[i]); g_present.fbo[i] = 0; }
        if (g_present.tex[i]) { gl1.glDeleteTextures(1, &g_present.tex[i]); g_present.tex[i] = 0; }
        g_present.buffers[i] = g_present.pending[i];
        // EGL_NATIVE_BUFFER_ANDROID = 0x3140
        g_present.images[i] = egl.eglCreateImageKHR(
            g_dpy, EGL_NO_CONTEXT, 0x3140, g_present.buffers[i], nullptr);
        if (g_present.images[i] == EGL_NO_IMAGE_KHR) {
            logf("present: eglCreateImageKHR 失敗 0x%x，走舊路", egl.eglGetError());
            g_present.failed = true;
            presentState("off eglimage\n");
            return false;
        }
        gl1.glGenTextures(1, &g_present.tex[i]);
        gl1.glBindTexture(GL_TEXTURE_2D, g_present.tex[i]);
        gl1.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl1.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl1.glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, g_present.images[i]);
        gl1.glGenFramebuffersOES(1, &g_present.fbo[i]);
        gl1.glBindFramebufferOES(GL_FRAMEBUFFER_OES, g_present.fbo[i]);
        gl1.glFramebufferTexture2DOES(GL_FRAMEBUFFER_OES, GL_COLOR_ATTACHMENT0_OES,
                                      GL_TEXTURE_2D, g_present.tex[i], 0);
        if (gl1.glCheckFramebufferStatusOES(GL_FRAMEBUFFER_OES) != GL_FRAMEBUFFER_COMPLETE_OES ||
            gl1.glGetError() != GL_NO_ERROR) {
            logf("present: FBO 不完整，走舊路");
            g_present.failed = true;
            presentState("off fbo\n");
            return false;
        }
    }
    gl1.glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
    g_present.ready = true;
    presentState("on\n");
    logf("present: 直接呈現啟用 %dx%d", g_screen.width, g_screen.height);
    return true;
}

/** 呼叫前持有 g_lock。blit cb 紋理到 present page，成功回 true。 */
bool presentBlit(ColorBuffer& cb, uint32_t page) {
    BindFb bind;
    if (!bind.ok || !presentSetup()) return false;
    int w = g_screen.width, h = g_screen.height;
    gl1.glBindFramebufferOES(GL_FRAMEBUFFER_OES, g_present.fbo[page]);
    gl1.glViewport(0, 0, w, h);
    gl1.glBindTexture(GL_TEXTURE_2D, cb.tex);
    gl1.glEnable(GL_TEXTURE_2D);
    gl1.glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    static const GLfloat verts[] = {-1, -1, -1, 1, 1, -1, 1, 1};
    static const GLfloat coords[] = {0, 1, 0, 0, 1, 1, 1, 0};
    gl1.glClientActiveTexture(GL_TEXTURE0);
    gl1.glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    gl1.glTexCoordPointer(2, GL_FLOAT, 0, coords);
    gl1.glEnableClientState(GL_VERTEX_ARRAY);
    gl1.glVertexPointer(2, GL_FLOAT, 0, verts);
    gl1.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    gl1.glFinish();  // flip 前保證 GPU 寫完，app 讀到的不是半幀
    GLenum e = gl1.glGetError();
    gl1.glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
    if (e != GL_NO_ERROR) {
        logf("present: blit err=0x%x，退回舊路", e);
        g_present.failed = true;
        g_present.ready = false;
        presentState("off blit\n");
        return false;
    }
    g_present.posts++;
    int64_t now = nowNs();
    if (!g_present.statStart) g_present.statStart = now;
    g_present.statPosts++;
    if (now - g_present.statStart >= 5000000000LL) {
        logf("present: %.1f fps（%u 幀/5s）",
             g_present.statPosts * 1e9 / double(now - g_present.statStart),
             g_present.statPosts);
        g_present.statStart = now;
        g_present.statPosts = 0;
    }
    return true;
}

/** 呼叫前必須持有 g_lock。 */
void postColorBuffer(ColorBuffer& cb) {
    int w = g_screen.width, h = g_screen.height;
    uint32_t presentPage = (g_screen.seq + 1) & 1;
    if (g_present.socketPath && presentBlit(cb, presentPage)) {
        __atomic_thread_fence(__ATOMIC_RELEASE);
        g_screen.flip[1] = presentPage;
        g_screen.flip[3] = 2;
        __atomic_store_n(&g_screen.flip[2], ++g_screen.seq, __ATOMIC_RELEASE);
        __atomic_store_n(&g_screen.flip[0], FLIP_MAGIC, __ATOMIC_RELEASE);
        // 診斷截圖後備：每秒 readback 一幀進 fb（不動 flip）。
        int64_t now = nowNs();
        if (now - g_present.lastDiagFb < 1000000000LL) return;
        g_present.lastDiagFb = now;
    }
    g_screen.rgba.resize(static_cast<size_t>(w) * h * 4);
    {
        BindFb bind;
        if (!bind.ok || !cb.bindFbo()) return;
        gl1.glPixelStorei(GL_PACK_ALIGNMENT, 1);
        gl1.glReadPixels(0, 0, w < cb.width ? w : cb.width, h < cb.height ? h : cb.height, GL_RGBA,
                         GL_UNSIGNED_BYTE, g_screen.rgba.data());
        gl1.glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
    }
    {
        static unsigned s_pp;
        if ((s_pp++ & 0xff) == 0) {
            int rw = w < cb.width ? w : cb.width, rh = h < cb.height ? h : cb.height;
            size_t total = static_cast<size_t>(rw) * rh * 4, nz = 0;
            for (size_t i = 0; i + 2 < total; i += 4096)
                if (g_screen.rgba[i] | g_screen.rgba[i + 1] | g_screen.rgba[i + 2]) nz++;
            const uint8_t* c = &g_screen.rgba[(static_cast<size_t>(rh / 2) * rw + rw / 2) * 4];
            VLOG("post probe seq=%u sampled-nonblack=%zu center=%02x%02x%02x", g_screen.seq, nz, c[0], c[1], c[2]);
        }
    }
    // ColorBuffer 第 0 列就是畫面最上面，直接照順序寫。
    uint32_t page = (g_screen.seq + 1) & 1;
    uint16_t* out = g_screen.pixels + static_cast<size_t>(page) * w * h;
    const uint8_t* in = g_screen.rgba.data();
    for (int i = 0, n = w * h; i < n; i++, in += 4) {
        out[i] = static_cast<uint16_t>(((in[0] & 0xf8) << 8) | ((in[1] & 0xfc) << 3) | (in[2] >> 3));
    }
    if (!g_present.ready) {
        __atomic_thread_fence(__ATOMIC_RELEASE);
        g_screen.flip[1] = page;
        g_screen.flip[3] = 2;
        __atomic_store_n(&g_screen.flip[2], ++g_screen.seq, __ATOMIC_RELEASE);
        __atomic_store_n(&g_screen.flip[0], FLIP_MAGIC, __ATOMIC_RELEASE);
    }
}

// ---------------------------------------------------------------------------
// config（沿用 AOSP FBConfig 的屬性表與順序）

const EGLint CONFIG_ATTRIBS[] = {
    EGL_DEPTH_SIZE, EGL_STENCIL_SIZE, EGL_RENDERABLE_TYPE, EGL_SURFACE_TYPE, EGL_CONFIG_ID,
    EGL_BUFFER_SIZE, EGL_ALPHA_SIZE, EGL_BLUE_SIZE, EGL_GREEN_SIZE, EGL_RED_SIZE, EGL_CONFIG_CAVEAT,
    EGL_LEVEL, EGL_MAX_PBUFFER_HEIGHT, EGL_MAX_PBUFFER_PIXELS, EGL_MAX_PBUFFER_WIDTH,
    EGL_NATIVE_RENDERABLE, EGL_NATIVE_VISUAL_ID, EGL_NATIVE_VISUAL_TYPE, EGL_SAMPLES, EGL_SAMPLE_BUFFERS,
    EGL_TRANSPARENT_TYPE, EGL_TRANSPARENT_BLUE_VALUE, EGL_TRANSPARENT_GREEN_VALUE,
    EGL_TRANSPARENT_RED_VALUE, EGL_BIND_TO_TEXTURE_RGB, EGL_BIND_TO_TEXTURE_RGBA, EGL_MIN_SWAP_INTERVAL,
    EGL_MAX_SWAP_INTERVAL, EGL_LUMINANCE_SIZE, EGL_ALPHA_MASK_SIZE, EGL_COLOR_BUFFER_TYPE, EGL_CONFORMANT,
};
constexpr int NUM_ATTRIBS = sizeof(CONFIG_ATTRIBS) / sizeof(CONFIG_ATTRIBS[0]);

struct Config {
    EGLConfig config;
    EGLint id;
    EGLint values[NUM_ATTRIBS];
};
std::vector<Config> g_configs;

EGLint attrib(EGLConfig c, EGLint name) {
    EGLint v = 0;
    egl.eglGetConfigAttrib(g_dpy, c, name, &v);
    return v;
}

bool initConfigs() {
    EGLint n = 0;
    if (!egl.eglGetConfigs(g_dpy, nullptr, 0, &n) || n <= 0) return false;
    std::vector<EGLConfig> all(n);
    egl.eglGetConfigs(g_dpy, all.data(), n, &n);
    for (int i = 0; i < n && g_configs.size() < 64; i++) {
        EGLConfig c = all[i];
        if (!(attrib(c, EGL_SURFACE_TYPE) & EGL_PBUFFER_BIT)) continue;
        if (!(attrib(c, EGL_RENDERABLE_TYPE) & (EGL_OPENGL_ES_BIT | EGL_OPENGL_ES2_BIT))) continue;
        EGLint r = attrib(c, EGL_RED_SIZE), g = attrib(c, EGL_GREEN_SIZE), b = attrib(c, EGL_BLUE_SIZE);
        // 舊版框架不認得 10 位元／浮點色彩格式。
        if (!r || !g || !b || r > 8 || g > 8 || b > 8) continue;
        if (attrib(c, EGL_COLOR_BUFFER_TYPE) != EGL_RGB_BUFFER) continue;
        if (attrib(c, EGL_SAMPLES) > 4) continue;
        Config cfg;
        cfg.config = c;
        cfg.id = attrib(c, EGL_CONFIG_ID);
        for (int k = 0; k < NUM_ATTRIBS; k++) cfg.values[k] = attrib(c, CONFIG_ATTRIBS[k]);
        cfg.values[2] &= EGL_OPENGL_ES_BIT | EGL_OPENGL_ES2_BIT;  // RENDERABLE_TYPE
        cfg.values[3] |= EGL_WINDOW_BIT;                          // SURFACE_TYPE（以 pbuffer 實作視窗）
        g_configs.push_back(cfg);
    }
    return !g_configs.empty();
}

const Config* config(uint32_t i) { return i < g_configs.size() ? &g_configs[i] : nullptr; }

// ---------------------------------------------------------------------------
// GL 字串：只回報客體函式庫真的支援的擴充，版本固定成舊框架看得懂的值。

const char* const ES1_EXTENSIONS =
    "GL_OES_blend_func_separate GL_OES_blend_equation_separate GL_OES_blend_subtract "
    "GL_OES_byte_coordinates GL_OES_compressed_paletted_texture GL_OES_point_size_array "
    "GL_OES_point_sprite GL_OES_single_precision GL_OES_stencil_wrap GL_OES_texture_env_crossbar "
    "GL_OES_texture_mirored_repeat GL_OES_EGL_image GL_OES_element_index_uint GL_OES_draw_texture "
    "GL_OES_texture_cube_map GL_OES_framebuffer_object GL_OES_depth24 GL_OES_stencil8 "
    "GL_OES_packed_depth_stencil GL_OES_rgb8_rgba8 GL_OES_texture_npot GL_OES_read_format "
    "GL_OES_compressed_ETC1_RGB8_texture";
const char* const ES2_EXTENSIONS =
    "GL_OES_EGL_image GL_OES_EGL_image_external GL_OES_element_index_uint GL_OES_depth24 "
    "GL_OES_packed_depth_stencil GL_OES_rgb8_rgba8 GL_OES_texture_npot GL_OES_standard_derivatives "
    "GL_OES_compressed_ETC1_RGB8_texture";

/** 保留白名單裡、而且主機 GPU 也支援的擴充（GL_OES_EGL_image_external 由客體改寫，永遠回報）。 */
std::string filterExtensions(const char* host, const char* allow) {
    std::string have = std::string(" ") + (host ? host : "") + " ";
    std::string out, list = allow;
    size_t pos = 0;
    while (pos < list.size()) {
        size_t end = list.find(' ', pos);
        if (end == std::string::npos) end = list.size();
        std::string name = list.substr(pos, end - pos);
        pos = end + 1;
        if (name.empty()) continue;
        if (name == "GL_OES_EGL_image_external" || have.find(" " + name + " ") != std::string::npos) {
            out += name;
            out += ' ';
        }
    }
    return out;
}

int copyString(const std::string& s, void* buffer, EGLint size) {
    int len = static_cast<int>(s.size()) + 1;
    if (!buffer || len > size) return -len;
    memcpy(buffer, s.c_str(), len);
    return len;
}

// ---------------------------------------------------------------------------
// renderControl

GLint rcGetRendererVersion() { return 1; }

EGLint rcGetEGLVersion(EGLint* major, EGLint* minor) {
    *major = 1;
    *minor = 4;
    return EGL_TRUE;
}

EGLint rcQueryEGLString(EGLenum name, void* buffer, EGLint size) {
    const char* s = egl.eglQueryString(g_dpy, name);
    if (!s) return 0;
    std::string str = s;
    if (name == EGL_EXTENSIONS) str = "EGL_KHR_image_base EGL_KHR_gl_texture_2d_image";
    return copyString(str, buffer, size);
}

EGLint rcGetGLString(EGLenum name, void* buffer, EGLint size) {
    Thread* t = t_thread;
    if (!t->ctx) return 0;
    Gl& g = t->ctx->es2 ? gl2 : gl1;
    const char* host = reinterpret_cast<const char*>(g.glGetString(name));
    if (!host) return 0;
    std::string str;
    switch (name) {
        case GL_VERSION: str = t->ctx->es2 ? "OpenGL ES 2.0" : "OpenGL ES-CM 1.1"; break;
        case GL_EXTENSIONS: str = filterExtensions(host, t->ctx->es2 ? ES2_EXTENSIONS : ES1_EXTENSIONS); break;
        case GL_VENDOR: str = "RetroBox"; break;
        case GL_RENDERER: str = std::string("RetroBox GPU (") + std::string(host).substr(0, 64) + ")"; break;
        default: str = host;
    }
    return copyString(str, buffer, size);
}

EGLint rcGetNumConfigs(uint32_t* numAttribs) {
    if (numAttribs) *numAttribs = NUM_ATTRIBS;
    return static_cast<EGLint>(g_configs.size());
}

EGLint rcGetConfigs(uint32_t size, GLuint* buffer) {
    uint32_t need = (g_configs.size() + 1) * NUM_ATTRIBS * sizeof(GLuint);
    if (!buffer || size < need) return -static_cast<EGLint>(need);
    memcpy(buffer, CONFIG_ATTRIBS, NUM_ATTRIBS * sizeof(GLuint));
    for (size_t i = 0; i < g_configs.size(); i++) {
        memcpy(buffer + (i + 1) * NUM_ATTRIBS, g_configs[i].values, NUM_ATTRIBS * sizeof(GLuint));
    }
    return static_cast<EGLint>(g_configs.size());
}

EGLint rcChooseConfig(EGLint* attribs, uint32_t attribsSize, uint32_t* configs, uint32_t configsSize) {
    std::vector<EGLint> a;
    bool surfaceType = false;
    for (uint32_t i = 0; attribs && i + 1 < attribsSize / sizeof(EGLint) && attribs[i] != EGL_NONE; i += 2) {
        EGLint name = attribs[i], value = attribs[i + 1];
        if (name == 0x3142 /* EGL_RECORDABLE_ANDROID */ || name == 0x3147 /* EGL_FRAMEBUFFER_TARGET */) continue;
        if (name == EGL_SURFACE_TYPE) {
            value = EGL_PBUFFER_BIT;
            surfaceType = true;
        }
        a.push_back(name);
        a.push_back(value);
    }
    if (!surfaceType) {
        a.push_back(EGL_SURFACE_TYPE);
        a.push_back(EGL_PBUFFER_BIT);
    }
    a.push_back(EGL_NONE);
    EGLint n = 0;
    if (!egl.eglGetConfigs(g_dpy, nullptr, 0, &n) || n <= 0) return 0;
    std::vector<EGLConfig> matched(n);
    if (!egl.eglChooseConfig(g_dpy, a.data(), matched.data(), n, &n)) return 0;
    uint32_t count = 0;
    for (int i = 0; i < n; i++) {
        EGLint id = attrib(matched[i], EGL_CONFIG_ID);
        for (size_t k = 0; k < g_configs.size(); k++) {
            if (g_configs[k].id != id) continue;
            if (configs && configsSize > 0) {
                if (count >= configsSize) return count;
                configs[count] = k;
            }
            count++;
            break;
        }
    }
    return count;
}

EGLint rcGetFBParam(EGLint param) {
    switch (param) {
        case 1 /* FB_WIDTH */: return g_screen.width;
        case 2 /* FB_HEIGHT */: return g_screen.height;
        case 3 /* FB_XDPI */:
        case 4 /* FB_YDPI */: return g_screen.dpi;
        case 5 /* FB_FPS */: return g_screen.fps;
        case 6 /* FB_MIN_SWAP_INTERVAL */:
        case 7 /* FB_MAX_SWAP_INTERVAL */: return 1;
        default: return 0;
    }
}

uint32_t rcCreateContext(uint32_t cfgIndex, uint32_t share, uint32_t glVersion) {
    std::lock_guard<std::mutex> l(g_lock);
    const Config* cfg = config(cfgIndex);
    if (!cfg) return 0;
    std::shared_ptr<RenderContext> shared;
    if (share) {
        shared = find(g_contexts, share);
        if (!shared) return 0;
    }
    auto c = std::make_shared<RenderContext>();
    c->config = cfgIndex;
    c->es2 = glVersion == 2;
    const EGLint attrs[] = {EGL_CONTEXT_CLIENT_VERSION, c->es2 ? 2 : 1, EGL_NONE};
    c->ctx = egl.eglCreateContext(g_dpy, cfg->config, shared ? shared->ctx : EGL_NO_CONTEXT, attrs);
    if (c->ctx == EGL_NO_CONTEXT) {
        logf("eglCreateContext ES%d 失敗 0x%x", c->es2 ? 2 : 1, egl.eglGetError());
        return 0;
    }
    uint32_t h = newHandle();
    c->handle = h;
    g_contexts[h] = c;
    g_clients[t_thread->pid].contexts.insert(h);
    VLOG("pid %d context %u ES%d", t_thread->pid, h, c->es2 ? 2 : 1);
    return h;
}

void rcDestroyContext(uint32_t h) {
    std::lock_guard<std::mutex> l(g_lock);
    auto c = find(g_contexts, h);
    if (c && c->owner && c->owner != t_thread)
        logf("rcDestroyContext %u 仍 current 於另一執行緒，延後回收", h);
    g_contexts.erase(h);
    g_clients[t_thread->pid].contexts.erase(h);
}

bool resizeSurface(WindowSurface& w, int width, int height) {
    const Config* cfg = config(w.config);
    if (!cfg) return false;
    const EGLint attrs[] = {EGL_WIDTH, width, EGL_HEIGHT, height, EGL_NONE};
    EGLSurface s = egl.eglCreatePbufferSurface(g_dpy, cfg->config, attrs);
    if (s == EGL_NO_SURFACE) {
        logf("pbuffer %dx%d 失敗 0x%x", width, height, egl.eglGetError());
        return false;
    }
    EGLSurface old = w.surf;
    w.surf = s;
    w.width = width;
    w.height = height;
    w.pendingW = w.pendingH = 0;
    if (old != EGL_NO_SURFACE) {
        EGLSurface draw = egl.eglGetCurrentSurface(EGL_DRAW), read = egl.eglGetCurrentSurface(EGL_READ);
        if (draw == old || read == old) {
            if (!egl.eglMakeCurrent(g_dpy, draw == old ? s : draw, read == old ? s : read,
                                    egl.eglGetCurrentContext())) {
                logf("resizeSurface win=%u 重綁失敗 0x%x，改為解除綁定", w.handle, egl.eglGetError());
                egl.eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            }
        }
        egl.eglDestroySurface(g_dpy, old);
    }
    return true;
}

uint32_t rcCreateWindowSurface(uint32_t cfgIndex, uint32_t width, uint32_t height) {
    std::lock_guard<std::mutex> l(g_lock);
    auto w = std::make_shared<WindowSurface>();
    w->config = cfgIndex;
    if (!resizeSurface(*w, width ? width : 1, height ? height : 1)) return 0;
    uint32_t h = newHandle();
    w->handle = h;
    g_windows[h] = w;
    g_clients[t_thread->pid].windows.insert(h);
    return h;
}

void rcDestroyWindowSurface(uint32_t h) {
    std::lock_guard<std::mutex> l(g_lock);
    auto w = find(g_windows, h);
    if (w) {
        if (w->owner && w->owner != t_thread)
            logf("rcDestroyWindowSurface %u 仍 current 於另一執行緒，延後回收", h);
        w->pendingW = w->pendingH = 0;
    }
    g_windows.erase(h);
    g_clients[t_thread->pid].windows.erase(h);
}

/** 依客體的內部格式配置儲存空間（AOSP 原版把 RGB565 當 RGB888，手機 GPU 上傳會失敗）。 */
bool colorFormat(GLenum internal, GLenum* format, GLenum* type) {
    switch (internal) {
        case GL_RGB565_OES: *format = GL_RGB; *type = GL_UNSIGNED_SHORT_5_6_5; return true;
        case GL_RGB: *format = GL_RGB; *type = GL_UNSIGNED_BYTE; return true;
        case GL_RGBA: *format = GL_RGBA; *type = GL_UNSIGNED_BYTE; return true;
        case GL_RGB5_A1_OES: *format = GL_RGBA; *type = GL_UNSIGNED_SHORT_5_5_5_1; return true;
        case GL_RGBA4_OES: *format = GL_RGBA; *type = GL_UNSIGNED_SHORT_4_4_4_4; return true;
        case GL_LUMINANCE: *format = GL_LUMINANCE; *type = GL_UNSIGNED_BYTE; return true;
        default: return false;
    }
}

uint32_t rcCreateColorBuffer(uint32_t width, uint32_t height, GLenum internal) {
    std::lock_guard<std::mutex> l(g_lock);
    GLenum format, type;
    if (!colorFormat(internal, &format, &type) || width > 4096 || height > 4096) return 0;
    auto cb = std::make_shared<ColorBuffer>();
    cb->width = width;
    cb->height = height;
    cb->format = format;
    cb->type = type;
    {
        BindFb bind;
        if (!bind.ok) return 0;
        std::vector<uint8_t> zero(static_cast<size_t>(width) * height * 4, 0);
        GLuint tex[2];
        gl1.glGenTextures(2, tex);
        cb->tex = tex[0];
        cb->blitTex = tex[1];
        for (GLuint t : tex) {
            gl1.glBindTexture(GL_TEXTURE_2D, t);
            gl1.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            gl1.glTexImage2D(GL_TEXTURE_2D, 0, format, width, height, 0, format, type, zero.data());
            gl1.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            gl1.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl1.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl1.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        const EGLint none[] = {EGL_NONE};
        cb->image = egl.eglCreateImageKHR(g_dpy, g_fb.ctx, EGL_GL_TEXTURE_2D_KHR,
                                          reinterpret_cast<EGLClientBuffer>(static_cast<uintptr_t>(cb->tex)), none);
        cb->blitImage = egl.eglCreateImageKHR(g_dpy, g_fb.ctx, EGL_GL_TEXTURE_2D_KHR,
                                              reinterpret_cast<EGLClientBuffer>(static_cast<uintptr_t>(cb->blitTex)), none);
        gl1.glFlush();
    }
    if (cb->image == EGL_NO_IMAGE_KHR || cb->blitImage == EGL_NO_IMAGE_KHR) {
        logf("eglCreateImageKHR 失敗 0x%x", egl.eglGetError());
        return 0;
    }
    uint32_t h = newHandle();
    g_colors[h] = cb;
    g_clients[t_thread->pid].colorRefs[h] += 1;
    return h;
}

void rcOpenColorBuffer(uint32_t h) {
    std::lock_guard<std::mutex> l(g_lock);
    auto cb = find(g_colors, h);
    if (!cb) return;
    cb->refs++;
    g_clients[t_thread->pid].colorRefs[h] += 1;
}

void rcCloseColorBuffer(uint32_t h) {
    std::lock_guard<std::mutex> l(g_lock);
    g_clients[t_thread->pid].colorRefs[h] -= 1;
    if (g_clients[t_thread->pid].colorRefs[h] == 0) g_clients[t_thread->pid].colorRefs.erase(h);
    unrefColor(h, 1);
}

/** 把目前讀取面（pbuffer）的內容搬進視窗綁定的 ColorBuffer（上下翻轉成「第 0 列在上」）。 */
void flushWindow(WindowSurface& w) {
    auto cb = w.color;
    if (!cb || !w.drawCtx || cb->width != w.width || cb->height != w.height) {
        static unsigned s_skip;
        if (s_skip++ < 8)
            logf("flush skip win=%u cb=%p drawCtx=%p wsurf=%dx%d cb=%dx%d", w.handle,
                 (void*)cb.get(), (void*)w.drawCtx.get(), w.width, w.height,
                 cb ? cb->width : -1, cb ? cb->height : -1);
        return;
    }
    if (w.drawCtx->owner && w.drawCtx->owner != t_thread) {
        // The draw context is current on another guest thread (e.g. HWUI
        // draws on one thread, swap arrives on another). Binding it here
        // either fails EGL_BAD_ACCESS or steals it and strands it on this
        // thread if the restore below fails, after which the owner's
        // next eglMakeCurrent fails BAD_ACCESS -> guest BAD_CONTEXT.
        // Drop this frame instead of corrupting the binding.
        static unsigned s_steal;
        if (s_steal++ < 8)
            logf("flush skip win=%u drawCtx=%u current 於另一執行緒 (swap pid=%d)",
                 w.handle, w.drawCtx->handle, t_thread ? t_thread->pid : -1);
        return;
    }
    EGLContext prevCtx = egl.eglGetCurrentContext();
    EGLSurface prevDraw = egl.eglGetCurrentSurface(EGL_DRAW), prevRead = egl.eglGetCurrentSurface(EGL_READ);
    if (!egl.eglMakeCurrent(g_dpy, w.surf, w.surf, w.drawCtx->ctx)) {
        logf("flush win=%u eglMakeCurrent(drawCtx=%u) 失敗 0x%x",
             w.handle, w.drawCtx->handle, egl.eglGetError());
        return;
    }
    // 第一步：在客體的 context 裡把畫面複製到 blit 紋理（透過 EGLImage 共享儲存）。
    bool es2 = w.drawCtx->es2;
    Gl& g = es2 ? gl2 : gl1;
    GLint tex = 0, fbo = 0;
    g.glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
    g.glGetIntegerv(0x8CA6 /* FRAMEBUFFER_BINDING */, &fbo);
    auto bindFramebuffer = es2 ? g.glBindFramebuffer : g.glBindFramebufferOES;
    if (fbo && bindFramebuffer) bindFramebuffer(0x8D40 /* GL_FRAMEBUFFER */, 0);
    GLuint tmp = 0;
    g.glGenTextures(1, &tmp);
    g.glBindTexture(GL_TEXTURE_2D, tmp);
    g.glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, cb->blitImage);
    GLenum e0 = g.glGetError();
    g.glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, cb->width, cb->height);
    {
        GLenum e1 = g.glGetError();
        if (e0 != GL_NO_ERROR) e1 = e0;
        if (e1 != GL_NO_ERROR) {
            // pbuffer 與 colorbuffer 格式不合（CopyTexSubImage2D 的 INVALID_OPERATION）：
            // CPU 讀回再上傳，由驅動做格式轉換。
            static unsigned s_fb;
            if (s_fb++ < 8)
                logf("flush win=%u step1 err=0x%x (target=0x%x) cbFmt=0x%x fbo=%u，改用 readback", w.handle, e1, e0, cb->format, (unsigned)fbo);
            static std::vector<uint8_t> px;
            px.assign(static_cast<size_t>(cb->width) * cb->height * 4, 0);
            g.glReadPixels(0, 0, cb->width, cb->height, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            g.glGetError();   // drain
            EGLContext fc = egl.eglGetCurrentContext();
            EGLSurface fd = egl.eglGetCurrentSurface(EGL_DRAW), fr = egl.eglGetCurrentSurface(EGL_READ);
            if (egl.eglMakeCurrent(g_dpy, g_fb.surf, g_fb.surf, g_fb.ctx)) {
                gl1.glBindTexture(GL_TEXTURE_2D, cb->blitTex);
                gl1.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                gl1.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cb->width, cb->height,
                                    GL_RGBA, GL_UNSIGNED_BYTE, px.data());
                gl1.glBindTexture(GL_TEXTURE_2D, 0);
                gl1.glFlush();
            }
            if (!egl.eglMakeCurrent(g_dpy, fd, fr, fc))
                logf("flush win=%u readback 後重綁失敗 0x%x", w.handle, egl.eglGetError());
        }
    }
    g.glBindTexture(GL_TEXTURE_2D, tex);
    g.glDeleteTextures(1, &tmp);
    if (fbo && bindFramebuffer) bindFramebuffer(0x8D40, fbo);
    g.glFlush();
    {
        // Probe readbacks are synchronous and stall the flush; run
        // them only on the sampled frame or when step 1 errored.
        static unsigned s_p1;
        GLenum e = g.glGetError();
        if ((s_p1++ & 0xff) == 0 || e != GL_NO_ERROR) {
            uint8_t pc_[4] = {0, 0, 0, 0}, pq[4] = {0, 0, 0, 0}, po[4] = {0, 0, 0, 0};
            if (bindFramebuffer) bindFramebuffer(0x8D40, 0);
            g.glReadPixels(cb->width / 2, cb->height / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pc_);
            g.glReadPixels(cb->width / 4, cb->height / 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pq);
            if (fbo && bindFramebuffer) {
                bindFramebuffer(0x8D40, fbo);
                g.glReadPixels(cb->width / 2, cb->height / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, po);
            }
            logf("flush win=%u dfltC=%02x%02x%02x dfltQ=%02x%02x%02x fboC=%02x%02x%02x err=0x%x",
                 w.handle, pc_[0], pc_[1], pc_[2], pq[0], pq[1], pq[2], po[0], po[1], po[2], e);
            if (fbo && bindFramebuffer) bindFramebuffer(0x8D40, fbo);
        }
    }
    // 第二步：在 FrameBuffer context 裡翻轉畫進 ColorBuffer。
    if (egl.eglMakeCurrent(g_dpy, g_fb.surf, g_fb.surf, g_fb.ctx) && cb->bindFbo()) {
        static const GLfloat verts[] = {-1, -1, -1, 1, 1, -1, 1, 1};
        static const GLfloat coords[] = {0, 1, 0, 0, 1, 1, 1, 0};
        gl1.glViewport(0, 0, cb->width, cb->height);
        gl1.glBindTexture(GL_TEXTURE_2D, cb->blitTex);
        gl1.glEnable(GL_TEXTURE_2D);
        gl1.glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        gl1.glClientActiveTexture(GL_TEXTURE0);
        gl1.glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        gl1.glTexCoordPointer(2, GL_FLOAT, 0, coords);
        gl1.glEnableClientState(GL_VERTEX_ARRAY);
        gl1.glVertexPointer(2, GL_FLOAT, 0, verts);
        gl1.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        gl1.glFlush();
        {
            static unsigned s_p2;
            GLenum e = gl1.glGetError();
            if ((s_p2++ & 0xff) == 0 || e != GL_NO_ERROR) {
                uint8_t px[4] = {0, 0, 0, 0};
                gl1.glReadPixels(cb->width / 2, cb->height / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
                logf("flush win=%u tex texel=%02x%02x%02x err=0x%x", w.handle, px[0], px[1], px[2], e);
            }
        }
        gl1.glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
    }
    if (!egl.eglMakeCurrent(g_dpy, prevDraw, prevRead, prevCtx)) {
        // Stranding drawCtx/fb as current here is what made the owner's
        // next makeCurrent fail BAD_ACCESS. Unbind and drop this
        // thread's recorded binding; the guest resyncs on its next
        // eglMakeCurrent.
        logf("flush win=%u 還原綁定失敗 0x%x，改為解除綁定", w.handle, egl.eglGetError());
        egl.eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (t_thread) {
            if (t_thread->ctx && t_thread->ctx->owner == t_thread) t_thread->ctx->owner = nullptr;
            if (t_thread->draw && t_thread->draw->owner == t_thread) t_thread->draw->owner = nullptr;
            if (t_thread->read && t_thread->read->owner == t_thread) t_thread->read->owner = nullptr;
            if (w.drawCtx->owner == t_thread) w.drawCtx->owner = nullptr;
            t_thread->ctx.reset();
            t_thread->draw.reset();
            t_thread->read.reset();
        }
    }
}

int rcFlushWindowColorBuffer(uint32_t h) {
    std::lock_guard<std::mutex> l(g_lock);
    auto w = find(g_windows, h);
    if (!w) return -1;
    {
        static unsigned s_fw;
        if ((s_fw++ & 0x3ff) == 0)
            VLOG("rcFlushWindow win=%u pid=%d", h, t_thread ? t_thread->pid : -1);
    }
    flushWindow(*w);
    return 0;
}

void rcSetWindowColorBuffer(uint32_t h, uint32_t colorHandle) {
    std::lock_guard<std::mutex> l(g_lock);
    auto w = find(g_windows, h);
    auto cb = find(g_colors, colorHandle);
    if (!w || !cb) return;
    w->color = cb;
    if (cb->width != w->width || cb->height != w->height) {
        if (w->owner && w->owner != t_thread) {
            // Current on another thread: destroying its pbuffer here
            // desyncs that thread's binding (guest thinks the same
            // surface is still current, host surface is gone). Defer
            // the realloc to the owner's next rcMakeCurrent.
            w->pendingW = cb->width;
            w->pendingH = cb->height;
            logf("rcSetWindowColorBuffer win=%u %dx%d 延後 resize（current 於另一執行緒）",
                 h, cb->width, cb->height);
        } else {
            resizeSurface(*w, cb->width, cb->height);
        }
    }
}

EGLint rcMakeCurrent(uint32_t context, uint32_t drawHandle, uint32_t readHandle) {
    std::lock_guard<std::mutex> l(g_lock);
    Thread* t = t_thread;
    std::shared_ptr<RenderContext> ctx;
    std::shared_ptr<WindowSurface> draw, read;
    if (context || drawHandle || readHandle) {
        ctx = find(g_contexts, context);
        draw = find(g_windows, drawHandle);
        read = find(g_windows, readHandle);
        if (!ctx || !draw || !read) {
            // A destroyed handle reaching here means guest/host lifecycle
            // desync; say which handle is gone instead of a bare failure
            // the guest can only report as EGL_BAD_CONTEXT.
            logf("rcMakeCurrent pid=%d handle 不存在 ctx=%u(%p) draw=%u(%p) read=%u(%p)",
                 t->pid, context, (void*)ctx.get(), drawHandle, (void*)draw.get(),
                 readHandle, (void*)read.get());
            return EGL_FALSE;
        }
        if (ctx->owner && ctx->owner != t) {
            logf("rcMakeCurrent pid=%d ctx=%u 已 current 於另一執行緒 (pid=%d)",
                 t->pid, context, ctx->owner->pid);
            return EGL_FALSE;
        }
        if ((draw->owner && draw->owner != t) || (read->owner && read->owner != t)) {
            logf("rcMakeCurrent pid=%d surface draw=%u read=%u 已 current 於另一執行緒",
                 t->pid, drawHandle, readHandle);
            return EGL_FALSE;
        }
        // Deferred resizes run here, on the owning thread, before bind.
        if (draw->pendingW && !resizeSurface(*draw, draw->pendingW, draw->pendingH))
            return EGL_FALSE;
        if (read != draw && read->pendingW && !resizeSurface(*read, read->pendingW, read->pendingH))
            return EGL_FALSE;
    }
    if (!egl.eglMakeCurrent(g_dpy, draw ? draw->surf : EGL_NO_SURFACE, read ? read->surf : EGL_NO_SURFACE,
                            ctx ? ctx->ctx : EGL_NO_CONTEXT)) {
        logf("rcMakeCurrent pid=%d ctx=%u draw=%u read=%u 失敗 0x%x",
             t->pid, context, drawHandle, readHandle, egl.eglGetError());
        return EGL_FALSE;
    }
    if (t->ctx && t->ctx->owner == t) t->ctx->owner = nullptr;
    if (t->draw && t->draw->owner == t) t->draw->owner = nullptr;
    if (t->read && t->read->owner == t) t->read->owner = nullptr;
    if (ctx) ctx->owner = t;
    if (draw) draw->owner = t;
    if (read) read->owner = t;
    if (draw) draw->drawCtx = ctx;
    t->ctx = ctx;
    t->draw = draw;
    t->read = read;
    t->dec1.setContextData(ctx && !ctx->es2 ? &ctx->data : nullptr);
    t->dec2.setContextData(ctx && ctx->es2 ? &ctx->data : nullptr);
    return EGL_TRUE;
}

void rcFBPost(uint32_t h) {
    {
        std::lock_guard<std::mutex> l(g_lock);
        // 參照要在鎖內釋放：別的執行緒若同時關掉它，解構（需要 g_lock）會發生在這裡。
        auto cb = find(g_colors, h);
        if (!cb) {
            // ★ 診斷：post 找不到 colorbuffer——客體在 swap 一個不存在的 buffer（多半是
            // surface 已被回收），畫面會停在上一幀甚至全黑。限量記錄避免灌爆 log。
            static unsigned s_missing;
            unsigned n = ++s_missing;
            if (n <= 8 || (n & (n - 1)) == 0)
                VLOG("pid %d FBPost 找不到 cb=%u（第 %u 次）", t_thread ? t_thread->pid : -1, h, n);
            return;
        }
        // ★ 診斷：每 pid 的 swap 計數（限量）。用來分「根本沒在畫」與「有畫但呈現黑」。
        static std::map<pid_t, unsigned> s_posts;
        unsigned n = ++s_posts[t_thread ? t_thread->pid : -1];
        if (n <= 5 || (n & (n - 1)) == 0)
            VLOG("pid %d FBPost #%u cb=%u %dx%d fmt=0x%x", t_thread ? t_thread->pid : -1, n, h,
                 cb->width, cb->height, (unsigned)cb->format);
        postColorBuffer(*cb);
    }
    // 客體的 vsync 以 FB_FPS 為準；這裡再擋一下，避免無限重畫燒電。
    int64_t frame = 1000000000LL / g_screen.fps;
    int64_t wait = g_screen.lastPost + frame * 3 / 4 - nowNs();
    if (wait > 0 && wait < frame) {
        timespec ts = {0, static_cast<long>(wait)};
        nanosleep(&ts, nullptr);
    }
    g_screen.lastPost = nowNs();
}

void rcFBSetSwapInterval(EGLint) {}

void rcBindTexture(uint32_t h) {
    std::lock_guard<std::mutex> l(g_lock);
    auto cb = find(g_colors, h);
    Thread* t = t_thread;
    {
        static unsigned s_bt;
        unsigned n = s_bt++;
        if (!cb || !t->ctx || n < 16 || (n & (n - 1)) == 0)
            logf("rcBindTexture h=%u cb=%p ctx=%p es2=%d (#%u)", h, (void*)cb.get(),
                 t ? (void*)t->ctx.get() : nullptr, (cb && t->ctx) ? (int)t->ctx->es2 : -1, n);
    }
    if (cb && t->ctx) (t->ctx->es2 ? gl2 : gl1).glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, cb->image);
}

void rcBindRenderbuffer(uint32_t h) {
    std::lock_guard<std::mutex> l(g_lock);
    auto cb = find(g_colors, h);
    Thread* t = t_thread;
    if (cb && t->ctx) {
        (t->ctx->es2 ? gl2 : gl1).glEGLImageTargetRenderbufferStorageOES(GL_RENDERBUFFER_OES, cb->image);
    }
}

EGLint rcColorBufferCacheFlush(uint32_t, EGLint, int) { return 0; }

void rcReadColorBuffer(uint32_t h, GLint x, GLint y, GLint width, GLint height, GLenum format, GLenum type,
                       void* pixels) {
    std::lock_guard<std::mutex> l(g_lock);
    auto cb = find(g_colors, h);
    if (!cb) return;
    BindFb bind;
    if (!cb->bindFbo()) return;
    gl1.glPixelStorei(GL_PACK_ALIGNMENT, 1);
    gl1.glReadPixels(x, y, width, height, format, type, pixels);
    gl1.glBindFramebufferOES(GL_FRAMEBUFFER_OES, 0);
}

int rcUpdateColorBuffer(uint32_t h, GLint x, GLint y, GLint width, GLint height, GLenum format, GLenum type,
                        void* pixels) {
    std::lock_guard<std::mutex> l(g_lock);
    auto cb = find(g_colors, h);
    if (!cb) return -1;
    BindFb bind;
    gl1.glBindTexture(GL_TEXTURE_2D, cb->tex);
    gl1.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    gl1.glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, width, height, format, type, pixels);
    gl1.glFlush();
    return 0;
}

void initRenderControl(renderControl_decoder_context_t& dec) {
#define SET(n) dec.set_##n(n)
    SET(rcGetRendererVersion); SET(rcGetEGLVersion); SET(rcQueryEGLString); SET(rcGetGLString);
    SET(rcGetNumConfigs); SET(rcGetConfigs); SET(rcChooseConfig); SET(rcGetFBParam); SET(rcCreateContext);
    SET(rcDestroyContext); SET(rcCreateWindowSurface); SET(rcDestroyWindowSurface); SET(rcCreateColorBuffer);
    SET(rcOpenColorBuffer); SET(rcCloseColorBuffer); SET(rcSetWindowColorBuffer); SET(rcFlushWindowColorBuffer);
    SET(rcMakeCurrent); SET(rcFBPost); SET(rcFBSetSwapInterval); SET(rcBindTexture); SET(rcBindRenderbuffer);
    SET(rcColorBufferCacheFlush); SET(rcReadColorBuffer); SET(rcUpdateColorBuffer);
#undef SET
}

// ---------------------------------------------------------------------------
// 連線

class SocketStream : public IOStream {
public:
    explicit SocketStream(int fd) : IOStream(1 << 16), mFd(fd) {}
    void* allocBuffer(size_t size) override {
        if (mBuf.size() < size) mBuf.resize(size);
        return mBuf.data();
    }
    int commitBuffer(size_t size) override { return writeFully(mBuf.data(), size); }
    const unsigned char* readFully(void*, size_t) override { return nullptr; }
    const unsigned char* read(void*, size_t*) override { return nullptr; }
    int writeFully(const void* buf, size_t len) override {
        const char* p = static_cast<const char*>(buf);
        while (len > 0) {
            ssize_t n = send(mFd, p, len, MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return -1;
            p += n;
            len -= n;
        }
        return 0;
    }

private:
    int mFd;
    std::vector<unsigned char> mBuf;
};

void serve(int fd) {
    ucred cred = {};
    socklen_t len = sizeof(cred);
    getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len);
    auto t = std::make_unique<Thread>();
    t->pid = cred.pid;
    t->dec1.initGL(gl1Proc, nullptr);
    t->dec2.initGL(gl2Proc, nullptr);
    t->dec1.set_glTexImage2D(hostTexImage2D<false>);
    t->dec1.set_glTexSubImage2D(hostTexSubImage2D<false>);
    t->dec2.set_glTexImage2D(hostTexImage2D<true>);
    t->dec2.set_glTexSubImage2D(hostTexSubImage2D<true>);
    initRenderControl(t->rc);
    t_thread = t.get();
    {
        std::lock_guard<std::mutex> l(g_lock);
        g_clients[t->pid].connections++;
    }
    SocketStream stream(fd);
    std::vector<unsigned char> buf(1 << 16);
    size_t used = 0;
    uint64_t consumed = 0;  // packet bytes decoded on this connection
    bool flags = false;
    for (;;) {
        if (used == buf.size()) {
            if (buf.size() >= (64u << 20)) break;
            buf.resize(buf.size() * 2);
        }
        ssize_t n = recv(fd, buf.data() + used, buf.size() - used, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += n;
        size_t pos = 0;
        if (!flags) {
            if (used < 4) continue;
            pos = 4;  // clientFlags
            flags = true;
        }
        bool progress;
        do {
            progress = false;
            size_t k = t->dec1.decode(buf.data() + pos, used - pos, &stream);
            pos += k;
            progress |= k > 0;
            k = t->dec2.decode(buf.data() + pos, used - pos, &stream);
            pos += k;
            progress |= k > 0;
            k = t->rc.decode(buf.data() + pos, used - pos, &stream);
            pos += k;
            progress |= k > 0;
        } while (progress);
        if (used - pos >= 8) {
            uint32_t opcode, size;
            memcpy(&opcode, buf.data() + pos, 4);
            memcpy(&size, buf.data() + pos + 4, 4);
            // size<8 can never be a packet (header alone is 8) and
            // size>64MiB exceeds the recv buffer cap below; both
            // mean the guest stream is desynced (e.g. two processes
            // sharing one inherited socket), not a packet to wait
            // for.  Dump the head bytes so the desync shape is
            // visible instead of only opcode/size.
            if (size < 8 || size > (64u << 20) || size <= used - pos) {
                char hex[3 * 16 + 1] = {0};
                size_t hn = used - pos < 16 ? used - pos : 16;
                for (size_t i = 0; i < hn; i++)
                    snprintf(hex + 3 * i, 4, "%02x ", buf[pos + i]);
                logf("pid %d 無法解碼的指令 opcode=%u size=%u consumed=%llu head=[%s]，中斷連線",
                     t->pid, opcode, size,
                     (unsigned long long)consumed, hex);
                break;
            }
        }
        consumed += pos;
        // 解碼器直接用指標讀取封包，剩下的部分搬回開頭以維持對齊。
        if (pos) {
            memmove(buf.data(), buf.data() + pos, used - pos);
            used -= pos;
        }
    }
    egl.eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    {
        std::lock_guard<std::mutex> l(g_lock);
        if (t->ctx && t->ctx->owner == t.get()) t->ctx->owner = nullptr;
        if (t->draw && t->draw->owner == t.get()) t->draw->owner = nullptr;
        if (t->read && t->read->owner == t.get()) t->read->owner = nullptr;
        t->ctx.reset();
        t->draw.reset();
        t->read.reset();
        g_clients[t->pid].connections--;
    }
    t_thread = nullptr;
    egl.eglReleaseThread();
    close(fd);
}

/** 回收已經結束的客體行程留下的資源。 */
void sweep() {
    std::lock_guard<std::mutex> l(g_lock);
    for (auto it = g_clients.begin(); it != g_clients.end();) {
        if (it->second.connections <= 0 && kill(it->first, 0) != 0 && errno == ESRCH) {
            VLOG("回收 pid %d（colorbuffer %zu、context %zu、surface %zu）", it->first,
                 it->second.colorRefs.size(), it->second.contexts.size(), it->second.windows.size());
            releaseClient(it->second);
            it = g_clients.erase(it);
        } else {
            ++it;
        }
    }
}

bool initEgl() {
    g_dpy = egl.eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint major = 0, minor = 0;
    if (g_dpy == EGL_NO_DISPLAY || !egl.eglInitialize(g_dpy, &major, &minor)) {
        logf("eglInitialize 失敗 0x%x", egl.eglGetError());
        return false;
    }
    egl.eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint attrs[] = {EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES_BIT, EGL_NONE};
    EGLint n = 0;
    if (!egl.eglChooseConfig(g_dpy, attrs, &g_fb.config, 1, &n) || n < 1) {
        logf("找不到 ES1 pbuffer config");
        return false;
    }
    const EGLint ctxAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 1, EGL_NONE};
    const EGLint surfAttrs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    g_fb.ctx = egl.eglCreateContext(g_dpy, g_fb.config, EGL_NO_CONTEXT, ctxAttrs);
    g_fb.surf = egl.eglCreatePbufferSurface(g_dpy, g_fb.config, surfAttrs);
    if (g_fb.ctx == EGL_NO_CONTEXT || g_fb.surf == EGL_NO_SURFACE ||
        !egl.eglMakeCurrent(g_dpy, g_fb.surf, g_fb.surf, g_fb.ctx)) {
        logf("建立主 context 失敗 0x%x", egl.eglGetError());
        return false;
    }
    const char* eglExt = egl.eglQueryString(g_dpy, EGL_EXTENSIONS);
    const char* glExt = reinterpret_cast<const char*>(gl1.glGetString(GL_EXTENSIONS));
    if (!eglExt || !strstr(eglExt, "EGL_KHR_gl_texture_2D_image") || !glExt || !strstr(glExt, "GL_OES_EGL_image") ||
        !strstr(glExt, "GL_OES_framebuffer_object")) {
        logf("GPU 缺少需要的擴充（EGL_KHR_gl_texture_2D_image／GL_OES_EGL_image／FBO）");
        return false;
    }
    return initConfigs();
}

int listenUnix(const char* path) {
    sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) return -1;
    strcpy(addr.sun_path, path);
    unlink(path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(fd, 64) != 0) {
        return -1;
    }
    chmod(path, 0666);
    return fd;
}

}  // namespace

int main(int argc, char** argv) {
    const char *socketPath = nullptr, *fbPath = nullptr, *flipPath = nullptr;
    for (int i = 1; i < argc; i++) {
        auto next = [&]() { return i + 1 < argc ? argv[++i] : ""; };
        if (!strcmp(argv[i], "--socket")) socketPath = next();
        else if (!strcmp(argv[i], "--fb")) fbPath = next();
        else if (!strcmp(argv[i], "--flip")) flipPath = next();
        else if (!strcmp(argv[i], "--width")) g_screen.width = atoi(next());
        else if (!strcmp(argv[i], "--height")) g_screen.height = atoi(next());
        else if (!strcmp(argv[i], "--fps")) g_screen.fps = atoi(next());
        else if (!strcmp(argv[i], "--dpi")) g_screen.dpi = atoi(next());
        else if (!strcmp(argv[i], "--present")) g_present.socketPath = next();
        else if (!strcmp(argv[i], "--present-state")) g_present.statePath = next();
        else if (!strcmp(argv[i], "-v")) g_verbose = true;
    }
    if (!socketPath || !fbPath || !flipPath || g_screen.width <= 0 || g_screen.height <= 0 || g_screen.fps <= 0) {
        logf("參數不足");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    if (!loadEgl()) {
        logf("載入 libEGL 失敗");
        return 1;
    }
    if (!loadGl(gl1, {getenv("ANDROID_GLESv1_LIB"), "libGLESv1_CM.so", "libGLESv1_CM.so.1"}) ||
        !loadGl(gl2, {getenv("ANDROID_GLESv2_LIB"), "libGLESv2.so", "libGLESv2.so.2"})) {
        logf("載入 GLES 函式庫失敗");
        return 1;
    }
    if (!initEgl()) return 1;
    g_screen.pixels = static_cast<uint16_t*>(
        mapFile(fbPath, static_cast<size_t>(g_screen.width) * g_screen.height * 4));
    g_screen.flip = static_cast<uint32_t*>(mapFile(flipPath, 16));
    if (!g_screen.pixels || !g_screen.flip) {
        logf("無法對應 framebuffer");
        return 1;
    }
    if (g_present.socketPath) std::thread(presentListener).detach();
    int server = listenUnix(socketPath);
    if (server < 0) {
        logf("無法監聽 %s: %s", socketPath, strerror(errno));
        return 1;
    }
    const char* renderer = reinterpret_cast<const char*>(gl1.glGetString(GL_RENDERER));
    printf("ready %s\n", renderer ? renderer : "?");
    fflush(stdout);
    logf("GPU: %s，%zu 個 config", renderer ? renderer : "?", g_configs.size());
    egl.eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

    pollfd fds[2] = {{server, POLLIN, 0}, {0, POLLIN, 0}};
    int64_t lastSweep = 0;
    for (;;) {
        int r = poll(fds, 2, 2000);
        if (r < 0 && errno != EINTR) break;
        if (fds[1].revents) {
            char c[64];
            if (read(0, c, sizeof(c)) <= 0) break;  // 啟動者結束了
        }
        if (fds[0].revents & POLLIN) {
            int fd = accept4(server, nullptr, nullptr, SOCK_CLOEXEC);
            if (fd >= 0) std::thread(serve, fd).detach();
        }
        if (nowNs() - lastSweep > 2000000000LL) {
            lastSweep = nowNs();
            sweep();
        }
    }
    unlink(socketPath);
    _exit(0);
}
