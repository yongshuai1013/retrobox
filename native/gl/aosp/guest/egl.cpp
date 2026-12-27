/*
* Copyright (C) 2011 The Android Open Source Project
*
* Licensed under the Apache License, Version 2.0 (the "License");
* you may not use this file except in compliance with the License.
* You may obtain a copy of the License at
*
* http://www.apache.org/licenses/LICENSE-2.0
*
* Unless required by applicable law or agreed to in writing, software
* distributed under the License is distributed on an "AS IS" BASIS,
* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
* See the License for the specific language governing permissions and
* limitations under the License.
*/

#include "HostConnection.h"
#include "ThreadInfo.h"
#include "eglDisplay.h"
#include "egl_ftable.h"
#include <cutils/log.h>
#include "gralloc_cb.h"
#include "GLClientState.h"
#include "GLSharedGroup.h"
#include "eglContext.h"
#include "ClientAPIExts.h"

#include "GLEncoder.h"
#ifdef WITH_GLES2
#include "GL2Encoder.h"
#endif

#include <system/window.h>
#include <hardware/gralloc.h>
#include <cutils/properties.h>
#include <errno.h>
#include <pthread.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

template<typename T>
static T setErrorFunc(GLint error, T returnValue) {
    getEGLThreadInfo()->eglError = error;
    return returnValue;
}

const char *  eglStrError(EGLint err)
{
    switch (err){
        case EGL_SUCCESS:           return "EGL_SUCCESS";
        case EGL_NOT_INITIALIZED:   return "EGL_NOT_INITIALIZED";
        case EGL_BAD_ACCESS:        return "EGL_BAD_ACCESS";
        case EGL_BAD_ALLOC:         return "EGL_BAD_ALLOC";
        case EGL_BAD_ATTRIBUTE:     return "EGL_BAD_ATTRIBUTE";
        case EGL_BAD_CONFIG:        return "EGL_BAD_CONFIG";
        case EGL_BAD_CONTEXT:       return "EGL_BAD_CONTEXT";
        case EGL_BAD_CURRENT_SURFACE: return "EGL_BAD_CURRENT_SURFACE";
        case EGL_BAD_DISPLAY:       return "EGL_BAD_DISPLAY";
        case EGL_BAD_MATCH:         return "EGL_BAD_MATCH";
        case EGL_BAD_NATIVE_PIXMAP: return "EGL_BAD_NATIVE_PIXMAP";
        case EGL_BAD_NATIVE_WINDOW: return "EGL_BAD_NATIVE_WINDOW";
        case EGL_BAD_PARAMETER:     return "EGL_BAD_PARAMETER";
        case EGL_BAD_SURFACE:       return "EGL_BAD_SURFACE";
        case EGL_CONTEXT_LOST:      return "EGL_CONTEXT_LOST";
        default: return "UNKNOWN";
    }
}

#define LOG_EGL_ERRORS 1

#ifdef LOG_EGL_ERRORS

#define setErrorReturn(error, retVal)     \
    {                                                \
        ALOGE("tid %d: %s(%d): error 0x%x (%s)", gettid(), __FUNCTION__, __LINE__, error, eglStrError(error));     \
        return setErrorFunc(error, retVal);            \
    }

#define RETURN_ERROR(ret,err)           \
    ALOGE("tid %d: %s(%d): error 0x%x (%s)", gettid(), __FUNCTION__, __LINE__, err, eglStrError(err));    \
    getEGLThreadInfo()->eglError = err;    \
    return ret;

#else //!LOG_EGL_ERRORS

#define setErrorReturn(error, retVal) return setErrorFunc(error, retVal);

#define RETURN_ERROR(ret,err)           \
    getEGLThreadInfo()->eglError = err; \
    return ret;

#endif //LOG_EGL_ERRORS

#define VALIDATE_CONFIG(cfg,ret) \
    if(((int)cfg<0)||((int)cfg>=s_display.getNumConfigs())) { \
        RETURN_ERROR(ret,EGL_BAD_CONFIG); \
    }

#define VALIDATE_DISPLAY(dpy,ret) \
    if ((dpy) != (EGLDisplay)&s_display) { \
        RETURN_ERROR(ret, EGL_BAD_DISPLAY);    \
    }

#define VALIDATE_DISPLAY_INIT(dpy,ret) \
    VALIDATE_DISPLAY(dpy, ret)    \
    if (!s_display.initialized()) {        \
        RETURN_ERROR(ret, EGL_NOT_INITIALIZED);    \
    }

#define DEFINE_HOST_CONNECTION \
    HostConnection *hostCon = HostConnection::get(); \
    renderControl_encoder_context_t *rcEnc = (hostCon ? hostCon->rcEncoder() : NULL)

#define DEFINE_AND_VALIDATE_HOST_CONNECTION(ret) \
    HostConnection *hostCon = HostConnection::get(); \
    if (!hostCon) { \
        ALOGE("egl: Failed to get host connection\n"); \
        return ret; \
    } \
    renderControl_encoder_context_t *rcEnc = hostCon->rcEncoder(); \
    if (!rcEnc) { \
        ALOGE("egl: Failed to get renderControl encoder context\n"); \
        return ret; \
    }

#define VALIDATE_CONTEXT_RETURN(context,ret)        \
    if (!context) {                                    \
        RETURN_ERROR(ret,EGL_BAD_CONTEXT);    \
    }

#define VALIDATE_SURFACE_RETURN(surface, ret)    \
    if (surface != EGL_NO_SURFACE) {    \
        egl_surface_t* s( static_cast<egl_surface_t*>(surface) );    \
        if (s->dpy != (EGLDisplay)&s_display)    \
            setErrorReturn(EGL_BAD_DISPLAY, EGL_FALSE);    \
    }


// ----------------------------------------------------------------------------
// Crash breadcrumb: guest debuggerd cannot ptrace here ("ptrace attach
// failed: Function not implemented"), so a SIGSEGV in the RS wallpaper
// process left no tombstone/pc at all. Record the last EGL step and, on
// SIGSEGV/SIGBUS, log pc/lr/sp/fault-addr plus that step, then chain to
// the previous handler (Dalvik's implicit-check handler must still get
// faults it can handle; if it returns, so do we). Only when the previous
// disposition is default/ignore do we re-raise, preserving the exit
// signal. The GL2 encoder separately logs its first ops (see
// GL2Encoder.cpp), so logcat shows the last GL call before the fault.
static char s_lastEglOp[128] = "none";
static struct sigaction s_oldSegv, s_oldBus;
static volatile int s_crashHandlerInstalled = 0;

static void eglBreadcrumb(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_lastEglOp, sizeof(s_lastEglOp), fmt, ap);
    va_end(ap);
}

static void rbglCrashHandler(int sig, siginfo_t *info, void *uc_)
{
    static volatile int logged = 0;
    if (logged < 64) {
        logged++;
        unsigned long pc = 0, lr = 0, sp = 0;
#if defined(__arm__)
        ucontext_t *uc = (ucontext_t *)uc_;
        pc = (unsigned long)uc->uc_mcontext.arm_pc;
        lr = (unsigned long)uc->uc_mcontext.arm_lr;
        sp = (unsigned long)uc->uc_mcontext.arm_sp;
#elif defined(__aarch64__)
        ucontext_t *uc = (ucontext_t *)uc_;
        pc = (unsigned long)uc->uc_mcontext.pc;
        lr = (unsigned long)uc->uc_mcontext.regs[30];
        sp = (unsigned long)uc->uc_mcontext.sp;
#else
        (void)uc_;
#endif
        char buf[320];
        int n = snprintf(buf, sizeof(buf),
                "rbgl crash sig=%d fault=%p pc=0x%lx lr=0x%lx sp=0x%lx pid=%d lastEgl=%s",
                sig, info ? info->si_addr : NULL, pc, lr, sp,
                (int)getpid(), s_lastEglOp);
        if (n > 0) {
            ssize_t w = write(2, buf, (size_t)n);
            (void)w;
            w = write(2, "\n", 1);
            (void)w;
        }
        __android_log_write(ANDROID_LOG_ERROR, "EGL_emulation", buf);
    }
    struct sigaction *old = (sig == SIGBUS) ? &s_oldBus : &s_oldSegv;
    if (old->sa_flags & SA_SIGINFO) {
        if (old->sa_sigaction) {
            old->sa_sigaction(sig, info, uc_);
            return;
        }
    } else if (old->sa_handler != SIG_DFL && old->sa_handler != SIG_IGN &&
            old->sa_handler != NULL) {
        old->sa_handler(sig);
        return;
    }
    /* signal() is API-21-exported in bionic (inline before); guest
     * libs run on 2.3/4.4, so use sigaction (old symbol) instead --
     * same class as the sigemptyset dlopen failure. */
    {
        struct sigaction dfl;
        memset(&dfl, 0, sizeof(dfl));
        dfl.sa_handler = SIG_DFL;
        sigaction(sig, &dfl, NULL);
    }
    raise(sig);
}

static void rbglInstallCrashHandler()
{
    if (__sync_lock_test_and_set(&s_crashHandlerInstalled, 1))
        return;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = rbglCrashHandler;
    sa.sa_flags = SA_SIGINFO;
    /* sa_mask zeroed by memset: sigemptyset not exported by old bionic (2.3/4.4 dlopen fails) */
    sigaction(SIGSEGV, &sa, &s_oldSegv);
    sigaction(SIGBUS, &sa, &s_oldBus);
    ALOGE("rbgl crash handler installed pid=%d", (int)getpid());
}

EGLContext_t::EGLContext_t(EGLDisplay dpy, EGLConfig config, EGLContext_t* shareCtx) :
    dpy(dpy),
    config(config),
    read(EGL_NO_SURFACE),
    draw(EGL_NO_SURFACE),
    shareCtx(shareCtx),
    rcContext(0),
    versionString(NULL),
    vendorString(NULL),
    rendererString(NULL),
    extensionString(NULL)
{
    flags = 0;
    version = 1;
    currentCount = 0;
    doomed = false;
    clientState = new GLClientState();
    if (shareCtx)
        sharedGroup = shareCtx->getSharedGroup();
    else
        sharedGroup = GLSharedGroupPtr(new GLSharedGroup());
};

EGLContext_t::~EGLContext_t()
{
    delete clientState;
    delete [] versionString;
    delete [] vendorString;
    delete [] rendererString;
    delete [] extensionString;
}

// ----------------------------------------------------------------------------
//egl_surface_t

//we don't need to handle depth since it's handled when window created on the host

struct egl_surface_t {

    EGLDisplay          dpy;
    EGLConfig           config;


    egl_surface_t(EGLDisplay dpy, EGLConfig config, EGLint surfaceType);
    virtual     ~egl_surface_t();

    virtual     void        setSwapInterval(int interval) = 0;
    virtual     EGLBoolean  swapBuffers() = 0;
    virtual     void        refreshSize() {}
    // Window surfaces dequeue lazily on first use (makeCurrent/swap),
    // not at create time; pbuffers are ready immediately.
    virtual     EGLBoolean  ensureReady() { return EGL_TRUE; }

    // Binding lifecycle, guarded by the bind lock below: destroyed
    // while current => doomed, freed when the last binding releases.
    int         currentCount;
    bool        doomed;

    EGLint      getSwapBehavior() const;
    uint32_t    getRcSurface()   { return rcSurface; }
    EGLint      getSurfaceType() { return surfaceType; }

    EGLint      getWidth(){ return width; }
    EGLint      getHeight(){ return height; }
    void        setTextureFormat(EGLint _texFormat) { texFormat = _texFormat; }
    EGLint      getTextureFormat() { return texFormat; }
    void        setTextureTarget(EGLint _texTarget) { texTarget = _texTarget; }
    EGLint      getTextureTarget() { return texTarget; }

private:
    //
    //Surface attributes
    //
    EGLint      width;
    EGLint      height;
    EGLint      texFormat;
    EGLint      texTarget;

protected:
    void        setWidth(EGLint w)  { width = w;  }
    void        setHeight(EGLint h) { height = h; }

    EGLint      surfaceType;
    uint32_t    rcSurface; //handle to surface created via remote control
};

egl_surface_t::egl_surface_t(EGLDisplay dpy, EGLConfig config, EGLint surfaceType)
    : dpy(dpy), config(config), currentCount(0), doomed(false),
      surfaceType(surfaceType), rcSurface(0)
{
    width = 0;
    height = 0;
    texFormat = EGL_NO_TEXTURE;
    texTarget = EGL_NO_TEXTURE;
}

EGLint egl_surface_t::getSwapBehavior() const {
    return EGL_BUFFER_PRESERVED;
}

egl_surface_t::~egl_surface_t()
{
}

// ----------------------------------------------------------------------------
// ANativeWindow dequeue/queue/cancel: fence (4.2+) vs pre-fence (<=4.1)
//
// One guest libEGL serves 2.3-4.4. The ANativeWindow layout is identical
// across that range; only these three hooks gained a fence fd argument
// in 4.2 (API 17). Calling the pre-fence arity on a 4.2+ window leaves
// the fenceFd pointer register as garbage for the window to write
// through, so pick the arity from the guest SDK level. If the property
// cannot be read, fall back to the pre-fence form (the behaviour every
// guest had before 4.2 support); supported firmwares all carry
// ro.build.version.sdk in build.prop.
static bool windowHasFence()
{
    // Benign race: concurrent first callers compute and store the same
    // value; the lib is built with -fno-threadsafe-statics.
    static int hasFence = -1;
    if (hasFence < 0) {
        char value[PROPERTY_VALUE_MAX];
        int sdk = 0;
        if (property_get("ro.build.version.sdk", value, "") > 0)
            sdk = atoi(value);
        hasFence = (sdk >= 17) ? 1 : 0;
        ALOGE("rbgl win: guest sdk=%d fence=%d pid=%d",
                sdk, hasFence, (int)getpid());
    }
    return hasFence != 0;
}

typedef int (*dequeueBufferPreFence_t)(ANativeWindow*,
        struct ANativeWindowBuffer**);
typedef int (*queueBufferPreFence_t)(ANativeWindow*,
        struct ANativeWindowBuffer*);
typedef int (*cancelBufferPreFence_t)(ANativeWindow*,
        struct ANativeWindowBuffer*);

/* Wait for the acquire fence from a 4.2+ dequeue, then close it: the
 * previous consumer (SurfaceFlinger) may still be reading this buffer
 * until it signals. A sync fence fd polls readable when signalled.
 * Cap the wait so a consumer that never signals cannot hang EGL
 * forever; proceeding early only risks a torn frame. */
static void waitAcquireFence(int fenceFd)
{
    struct pollfd pfd;
    pfd.fd = fenceFd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int r;
    do {
        r = poll(&pfd, 1, 1000);
    } while (r < 0 && errno == EINTR);
    if (r == 0)
        ALOGE("rbgl win: acquire fence wait timeout fd=%d pid=%d",
                fenceFd, (int)getpid());
    else if (r < 0)
        ALOGE("rbgl win: acquire fence wait failed fd=%d errno=%d pid=%d",
                fenceFd, errno, (int)getpid());
    close(fenceFd);
}

static int dequeueWindowBuffer(ANativeWindow* window,
        android_native_buffer_t** buffer)
{
    if (!windowHasFence())
        return ((dequeueBufferPreFence_t)window->dequeueBuffer)(
                window, buffer);
    int fenceFd = -1;
    int err = window->dequeueBuffer(window, buffer, &fenceFd);
    if (fenceFd >= 0) {
        // Ours to close either way; on error there is no buffer to
        // protect, so just drop it instead of leaking one fd per try.
        if (err == NO_ERROR)
            waitAcquireFence(fenceFd);
        else
            close(fenceFd);
    }
    return err;
}

/* Release fence -1: rendering is already finished by the time we
 * queue/cancel -- rcFlushWindowColorBuffer is a synchronous RPC (it
 * returns a value), so the host has completed the frame before
 * queueBuffer, and a cancelled buffer was never rendered into. */
static int queueWindowBuffer(ANativeWindow* window,
        android_native_buffer_t* buffer)
{
    if (!windowHasFence())
        return ((queueBufferPreFence_t)window->queueBuffer)(window, buffer);
    return window->queueBuffer(window, buffer, -1);
}

static int cancelWindowBuffer(ANativeWindow* window,
        android_native_buffer_t* buffer)
{
    if (!windowHasFence())
        return ((cancelBufferPreFence_t)window->cancelBuffer)(
                window, buffer);
    return window->cancelBuffer(window, buffer, -1);
}

// ----------------------------------------------------------------------------
// egl_window_surface_t

struct egl_window_surface_t : public egl_surface_t {
    static egl_window_surface_t* create(
            EGLDisplay dpy, EGLConfig config, EGLint surfType,
            ANativeWindow* window);

    virtual ~egl_window_surface_t();

    virtual void       setSwapInterval(int interval);
    virtual EGLBoolean swapBuffers();
    virtual void       refreshSize();
    virtual EGLBoolean ensureReady();

private:
    egl_window_surface_t(
            EGLDisplay dpy, EGLConfig config, EGLint surfType,
            ANativeWindow* window);

    ANativeWindow*              nativeWindow;
    android_native_buffer_t*    buffer;
    int                         mSwapLog;
    bool                        ready;
    pthread_mutex_t             initLock;
};

egl_window_surface_t::egl_window_surface_t (
        EGLDisplay dpy, EGLConfig config, EGLint surfType,
        ANativeWindow* window)
:   egl_surface_t(dpy, config, surfType),
    nativeWindow(window),
    buffer(NULL),
    mSwapLog(0),
    ready(false)
{
    pthread_mutex_init(&initLock, NULL);
    // keep a reference on the window
    nativeWindow->common.incRef(&nativeWindow->common);
    refreshSize();
    ALOGE("rbgl win ctor: ver=%d %dx%d pid=%d", nativeWindow->common.version,
            (int)getWidth(), (int)getHeight(), (int)getpid());
}

/* The window query can report 1x1 before layout (preview surfaces) while
 * the dequeued buffer already carries the real size (e.g. 480x800).
 * eglQuerySurface must report the real size: RenderScript aborts on
 * EGL/Surface size mismatch. Prefer buffer dimensions, then the
 * window query, then the default size. */
void egl_window_surface_t::refreshSize()
{
    EGLint w = 0, h = 0;
    if (buffer && buffer->width > 1 && buffer->height > 1) {
        setWidth(buffer->width);
        setHeight(buffer->height);
        return;
    }
    if (nativeWindow->query(nativeWindow, NATIVE_WINDOW_WIDTH, &w) != NO_ERROR)
        w = 0;
    if (nativeWindow->query(nativeWindow, NATIVE_WINDOW_HEIGHT, &h) != NO_ERROR)
        h = 0;
    if (w <= 1 || h <= 1) {
        EGLint dw = 0, dh = 0;
        if (nativeWindow->query(nativeWindow, NATIVE_WINDOW_DEFAULT_WIDTH, &dw) == NO_ERROR &&
            nativeWindow->query(nativeWindow, NATIVE_WINDOW_DEFAULT_HEIGHT, &dh) == NO_ERROR &&
            dw > w && dh > h) {
            w = dw;
            h = dh;
        }
    }
    if (w > 0 && h > 0) {
        setWidth(w);
        setHeight(h);
    }
}

EGLBoolean egl_window_surface_t::ensureReady()
{
    // Dequeue on first use, not in eglCreateWindowSurface: a surface
    // that is created but never drawn to (preview surfaces, HWUI
    // recreating its surface before destroying the old one) must not
    // hold a dequeued buffer and starve the BufferQueue, which is
    // what surfaced as EGL_BAD_ALLOC from createWindowSurface.
    // Failure is retryable: nothing is held, the next makeCurrent or
    // swap tries again once a buffer frees up.
    pthread_mutex_lock(&initLock);
    if (ready && buffer) {
        pthread_mutex_unlock(&initLock);
        return EGL_TRUE;
    }
    // ready && !buffer: swapBuffers queued the last buffer without
    // prefetching the next one (see there), so re-dequeue here, on
    // next use. The rcSurface already exists and usage was already
    // set on first init; neither is redone below (guarded by !ready).
    /* 32-bit app windows: GB libagl sets the window usage explicitly
     * before dequeue (its connect()); the firmware default usage can
     * mix SW+H/W bits our gralloc rejects with -EINVAL, which fails
     * dequeue.  Force the HW usage the host colorbuffer path needs.
     * FramebufferNativeWindow has common.version larger than
     * sizeof(ANativeWindow), so SurfaceFlinger's fb window is excluded. */
    if (!ready && sizeof(void*) == 4 &&
            nativeWindow->common.version <= (int)sizeof(ANativeWindow)) {
        int urc = native_window_set_usage(nativeWindow,
                GRALLOC_USAGE_HW_TEXTURE | GRALLOC_USAGE_HW_RENDER);
        ALOGE("rbgl win init: set_usage(HW_TEXTURE|HW_RENDER)=%d ver=%d",
                urc, nativeWindow->common.version);
    }
    int dq = dequeueWindowBuffer(nativeWindow, &buffer);
    // ensureReady runs per frame (buffer is queued at swap); logging
    // every dequeue floods logcat (10k lines in one diag) and eats
    // guest CPU. Log first init and failures only.
    if (!ready || dq != NO_ERROR || !buffer)
        ALOGE("rbgl win init: dequeue=%d buf=%p %dx%d fmt=%d usage=0x%x handle=%p pid=%d",
                dq, (void*)buffer,
                buffer ? (int)buffer->width : -1,
                buffer ? (int)buffer->height : -1,
                buffer ? (int)buffer->format : -1,
                buffer ? (unsigned)buffer->usage : 0u,
                buffer ? (void*)buffer->handle : NULL, (int)getpid());
    if (dq != NO_ERROR || !buffer) {
        ALOGE("rbgl win init: dequeue failed dq=%d pid=%d", dq, (int)getpid());
        buffer = NULL;
        pthread_mutex_unlock(&initLock);
        setErrorReturn(EGL_BAD_ALLOC, EGL_FALSE);
    }
    refreshSize();
    if (!ready)
        ALOGE("rbgl win init: surface %dx%d", (int)getWidth(), (int)getHeight());
    nativeWindow->lockBuffer(nativeWindow, buffer);

    HostConnection *hostCon = HostConnection::get();
    renderControl_encoder_context_t *rcEnc = hostCon ? hostCon->rcEncoder() : NULL;
    if (!rcEnc) {
        ALOGE("rbgl win init: no host connection");
        cancelWindowBuffer(nativeWindow, buffer);
        buffer = NULL;
        pthread_mutex_unlock(&initLock);
        setErrorReturn(EGL_BAD_ALLOC, EGL_FALSE);
    }
    if (!ready) {
        rcSurface = rcEnc->rcCreateWindowSurface(rcEnc, (uint32_t)config,
                getWidth(), getHeight());
        if (!rcSurface) {
            ALOGE("rcCreateWindowSurface returned 0");
            cancelWindowBuffer(nativeWindow, buffer);
            buffer = NULL;
            pthread_mutex_unlock(&initLock);
            setErrorReturn(EGL_BAD_ALLOC, EGL_FALSE);
        }
    }
    {
        uint32_t hostHandle = buffer->handle
                ? ((cb_handle_t*)(buffer->handle))->hostHandle : 0;
        if (!ready)
            ALOGE("rbgl win init: rcSurface=%u hostHandle=%u", rcSurface, hostHandle);
        rcEnc->rcSetWindowColorBuffer(rcEnc, rcSurface, hostHandle);
    }
    ready = true;
    pthread_mutex_unlock(&initLock);
    return EGL_TRUE;
}

egl_window_surface_t* egl_window_surface_t::create(
        EGLDisplay dpy, EGLConfig config, EGLint surfType,
        ANativeWindow* window)
{
    // No dequeue here; see ensureReady().
    return new egl_window_surface_t(dpy, config, surfType, window);
}

egl_window_surface_t::~egl_window_surface_t() {
    DEFINE_HOST_CONNECTION;
    if (rcSurface && rcEnc) {
        rcEnc->rcDestroyWindowSurface(rcEnc, rcSurface);
    }
    if (buffer) {
        cancelWindowBuffer(nativeWindow, buffer);
    }
    pthread_mutex_destroy(&initLock);
    nativeWindow->common.decRef(&nativeWindow->common);
}

void egl_window_surface_t::setSwapInterval(int interval)
{
    nativeWindow->setSwapInterval(nativeWindow, interval);
}

EGLBoolean egl_window_surface_t::swapBuffers()
{
    if (!ensureReady())
        return EGL_FALSE;
    if (mSwapLog < 3) {
        mSwapLog++;
        ALOGE("rbgl win swap #%d rcSurface=%u buf=%p pid=%d", mSwapLog,
                rcSurface, (void*)buffer, (int)getpid());
    }
    if (!buffer) {
        ALOGE("rbgl win swap: no buffer rcSurface=%u pid=%d", rcSurface, (int)getpid());
        setErrorReturn(EGL_BAD_ALLOC, EGL_FALSE);
        return EGL_FALSE;
    }
    DEFINE_AND_VALIDATE_HOST_CONNECTION(EGL_FALSE);

    eglBreadcrumb("swap flush rcSurface=%u", rcSurface);
    rcEnc->rcFlushWindowColorBuffer(rcEnc, rcSurface);

    eglBreadcrumb("swap queue rcSurface=%u buf=%p", rcSurface, (void*)buffer);
    queueWindowBuffer(nativeWindow, buffer);
    buffer = NULL;
    // No prefetch dequeue here: on the first frame the BufferQueue
    // may hold no free buffer until SurfaceFlinger/WMS consumes the
    // one just queued, so dequeueing inside swapBuffers blocks the
    // producer thread while WMS waits for that first frame to be
    // presented -- a deadlock that only breaks at the 30s BOOT
    // TIMEOUT. The next buffer is dequeued lazily by ensureReady()
    // on next use (makeCurrent/swap), by which time the queued
    // frame has been consumed and a buffer is free.
    // Completion line for the first swaps: distinguishes "died inside
    // swapBuffers" from "died drawing the next frame" (Fall logged
    // swap #1 entry and then died; without this the two look alike).
    if (mSwapLog <= 3)
        ALOGE("rbgl win swap #%d done rcSurface=%u pid=%d",
                mSwapLog, rcSurface, (int)getpid());
    eglBreadcrumb("swap done rcSurface=%u", rcSurface);
    return EGL_TRUE;
}

// ----------------------------------------------------------------------------
//egl_pbuffer_surface_t

struct egl_pbuffer_surface_t : public egl_surface_t {
    static egl_pbuffer_surface_t* create(EGLDisplay dpy, EGLConfig config,
            EGLint surfType, int32_t w, int32_t h, GLenum pixelFormat);

    virtual ~egl_pbuffer_surface_t();

    virtual void       setSwapInterval(int interval) {}
    virtual EGLBoolean swapBuffers() { return EGL_TRUE; }

    uint32_t getRcColorBuffer() { return rcColorBuffer; }

private:
    egl_pbuffer_surface_t(EGLDisplay dpy, EGLConfig config, EGLint surfType,
            int32_t w, int32_t h);
    EGLBoolean init(GLenum format);

    uint32_t rcColorBuffer;
};

egl_pbuffer_surface_t::egl_pbuffer_surface_t(EGLDisplay dpy, EGLConfig config,
        EGLint surfType, int32_t w, int32_t h)
:   egl_surface_t(dpy, config, surfType),
    rcColorBuffer(0)
{
    setWidth(w);
    setHeight(h);
}

egl_pbuffer_surface_t::~egl_pbuffer_surface_t()
{
    DEFINE_HOST_CONNECTION;
    if (rcEnc) {
        if (rcColorBuffer) rcEnc->rcCloseColorBuffer(rcEnc, rcColorBuffer);
        if (rcSurface)     rcEnc->rcDestroyWindowSurface(rcEnc, rcSurface);
    }
}

EGLBoolean egl_pbuffer_surface_t::init(GLenum pixelFormat)
{
    DEFINE_AND_VALIDATE_HOST_CONNECTION(EGL_FALSE);

    rcSurface = rcEnc->rcCreateWindowSurface(rcEnc, (uint32_t)config,
            getWidth(), getHeight());
    if (!rcSurface) {
        ALOGE("rcCreateWindowSurface returned 0");
        return EGL_FALSE;
    }

    rcColorBuffer = rcEnc->rcCreateColorBuffer(rcEnc, getWidth(), getHeight(),
            pixelFormat);
    if (!rcColorBuffer) {
        ALOGE("rcCreateColorBuffer returned 0");
        return EGL_FALSE;
    }

    rcEnc->rcSetWindowColorBuffer(rcEnc, rcSurface, rcColorBuffer);

    return EGL_TRUE;
}

egl_pbuffer_surface_t* egl_pbuffer_surface_t::create(EGLDisplay dpy,
        EGLConfig config, EGLint surfType, int32_t w, int32_t h,
        GLenum pixelFormat)
{
    egl_pbuffer_surface_t* pb = new egl_pbuffer_surface_t(dpy, config, surfType,
            w, h);
    if (pb && !pb->init(pixelFormat)) {
        delete pb;
        pb = NULL;
    }
    return pb;
}

// ----------------------------------------------------------------------------
// Binding lifecycle: currentCount/doomed/IS_CURRENT for contexts and
// surfaces. Destroying an object that is still current only marks it
// doomed; the real teardown (rcDestroy + free) happens when the last
// binding is released. The old code freed immediately, leaving the
// rendering thread's context->draw/read dangling (and a recycled
// allocation could make eglMakeCurrent's "no binding change" check
// skip the host rebind entirely).
static pthread_mutex_t s_bindLock = PTHREAD_MUTEX_INITIALIZER;

static void freeContextNow(EGLContext_t *context)
{
    if (context->rcContext) {
        DEFINE_HOST_CONNECTION;
        if (rcEnc)
            rcEnc->rcDestroyContext(rcEnc, context->rcContext);
        context->rcContext = 0;
    }
    delete context;
}

static void freeSurfaceNow(egl_surface_t *surface)
{
    delete surface;
}

// Called with s_bindLock held; returns objects to free after unlocking
// (teardown does RPCs and buffer cancels, which must not block other
// threads' binding changes).
struct DoomedObjects {
    EGLContext_t *context;
    egl_surface_t *draw;
    egl_surface_t *read;
    DoomedObjects() : context(NULL), draw(NULL), read(NULL) {}
    void freeAll() {
        if (draw) freeSurfaceNow(draw);
        if (read && read != draw) freeSurfaceNow(read);
        if (context) freeContextNow(context);
    }
};

// Release one binding: the surfaces it held, and the context itself
// when ctx is non-NULL (pass NULL when the same context stays bound
// and only its surfaces change).
static void unrefBindingLocked(EGLContext_t *ctx, EGLSurface draw,
        EGLSurface read, DoomedObjects *doomed)
{
    if (draw) {
        egl_surface_t *surf = static_cast<egl_surface_t*>(draw);
        if (--surf->currentCount <= 0 && surf->doomed)
            doomed->draw = surf;
    }
    if (read && read != draw) {
        egl_surface_t *surf = static_cast<egl_surface_t*>(read);
        if (--surf->currentCount <= 0 && surf->doomed)
            doomed->read = surf;
    }
    if (ctx && --ctx->currentCount <= 0) {
        ctx->flags &= ~EGLContext_t::IS_CURRENT;
        if (ctx->doomed)
            doomed->context = ctx;
    }
}

// A thread exiting with a context current: unbind on the host and
// release the binding, or IS_CURRENT stays set forever and every
// later eglMakeCurrent of that context fails EGL_BAD_ACCESS.
static void eglThreadExit(EGLThreadInfo *ti)
{
    if (!ti || !ti->currentContext)
        return;
    if (ti->hostConn && ti->hostConn->rcEncoder())
        ti->hostConn->rcEncoder()->rcMakeCurrent(
                ti->hostConn->rcEncoder(), 0, 0, 0);
    DoomedObjects doomed;
    pthread_mutex_lock(&s_bindLock);
    unrefBindingLocked(ti->currentContext, ti->currentContext->draw,
            ti->currentContext->read, &doomed);
    ti->currentContext = NULL;
    pthread_mutex_unlock(&s_bindLock);
    doomed.freeAll();
}

static const char *getGLString(int glEnum)
{
    EGLThreadInfo *tInfo = getEGLThreadInfo();
    if (!tInfo || !tInfo->currentContext) {
        return NULL;
    }

    const char** strPtr = NULL;

#define GL_VENDOR                         0x1F00
#define GL_RENDERER                       0x1F01
#define GL_VERSION                        0x1F02
#define GL_EXTENSIONS                     0x1F03

    switch(glEnum) {
        case GL_VERSION:
            strPtr = &tInfo->currentContext->versionString;
            break;
        case GL_VENDOR:
            strPtr = &tInfo->currentContext->vendorString;
            break;
        case GL_RENDERER:
            strPtr = &tInfo->currentContext->rendererString;
            break;
        case GL_EXTENSIONS:
            strPtr = &tInfo->currentContext->extensionString;
            break;
    }

    if (!strPtr) {
        return NULL;
    }

    if (*strPtr != NULL) {
        //
        // string is already cached
        //
        return *strPtr;
    }

    //
    // first query of that string - need to query host
    //
    DEFINE_AND_VALIDATE_HOST_CONNECTION(NULL);
    char *hostStr = NULL;
    int n = rcEnc->rcGetGLString(rcEnc, glEnum, NULL, 0);
    if (n < 0) {
        hostStr = new char[-n+1];
        n = rcEnc->rcGetGLString(rcEnc, glEnum, hostStr, -n);
        if (n <= 0) {
            delete [] hostStr;
            hostStr = NULL;
        }
    }

    //
    // keep the string in the context and return its value
    //
    *strPtr = hostStr;
    return hostStr;
}

// ----------------------------------------------------------------------------

// The one and only supported display object.
static eglDisplay s_display;

static EGLClient_eglInterface s_eglIface = {
    getThreadInfo: getEGLThreadInfo,
    getGLString: getGLString
};

#define DBG_FUNC DBG("%s\n", __FUNCTION__)
EGLDisplay eglGetDisplay(EGLNativeDisplayType display_id)
{
    //
    // we support only EGL_DEFAULT_DISPLAY.
    //
    if (display_id != EGL_DEFAULT_DISPLAY) {
        return EGL_NO_DISPLAY;
    }

    return (EGLDisplay)&s_display;
}

EGLBoolean eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor)
{
    VALIDATE_DISPLAY(dpy,EGL_FALSE);

    if (!s_display.initialize(&s_eglIface)) {
        return EGL_FALSE;
    }
    if (major!=NULL)
        *major = s_display.getVersionMajor();
    if (minor!=NULL)
        *minor = s_display.getVersionMinor();
    return EGL_TRUE;
}

EGLBoolean eglTerminate(EGLDisplay dpy)
{
    VALIDATE_DISPLAY_INIT(dpy, EGL_FALSE);

    s_display.terminate();
    return EGL_TRUE;
}

EGLint eglGetError()
{
    EGLint error = getEGLThreadInfo()->eglError;
    getEGLThreadInfo()->eglError = EGL_SUCCESS;
    return error;
}

__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *procname)
{
    // search in EGL function table
    for (int i=0; i<egl_num_funcs; i++) {
        if (!strcmp(egl_funcs_by_name[i].name, procname)) {
            return (__eglMustCastToProperFunctionPointerType)egl_funcs_by_name[i].proc;
        }
    }

    //
    // Make sure display is initialized before searching in client APIs
    //
    if (!s_display.initialized()) {
        if (!s_display.initialize(&s_eglIface)) {
            return NULL;
        }
    }

    // look in gles client api's extensions table
    return (__eglMustCastToProperFunctionPointerType)ClientAPIExts::getProcAddress(procname);

    // Fail - function not found.
    return NULL;
}

const char* eglQueryString(EGLDisplay dpy, EGLint name)
{
    VALIDATE_DISPLAY_INIT(dpy, NULL);

    return s_display.queryString(name);
}

EGLBoolean eglGetConfigs(EGLDisplay dpy, EGLConfig *configs, EGLint config_size, EGLint *num_config)
{
    VALIDATE_DISPLAY_INIT(dpy, NULL);

    if(!num_config) {
        RETURN_ERROR(EGL_FALSE,EGL_BAD_PARAMETER);
    }

    GLint numConfigs = s_display.getNumConfigs();
    if (!configs) {
        *num_config = numConfigs;
        return EGL_TRUE;
    }

    int i=0;
    for (i=0 ; i<numConfigs && i<config_size ; i++) {
        *configs++ = (EGLConfig)i;
    }
    *num_config = i;
    return EGL_TRUE;
}

EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attrib_list, EGLConfig *configs, EGLint config_size, EGLint *num_config)
{
    VALIDATE_DISPLAY_INIT(dpy, EGL_FALSE);

    int attribs_size = 0;
    if (attrib_list) {
        const EGLint * attrib_p = attrib_list;
        while (attrib_p[0] != EGL_NONE) {
            attribs_size += 2;
            attrib_p += 2;
        }
        attribs_size++; //for the terminating EGL_NONE
    }

    DEFINE_AND_VALIDATE_HOST_CONNECTION(EGL_FALSE);
    *num_config = rcEnc->rcChooseConfig(rcEnc, (EGLint*)attrib_list, attribs_size * sizeof(EGLint), (uint32_t*)configs, config_size);

    return EGL_TRUE;
}

EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint *value)
{
    VALIDATE_DISPLAY_INIT(dpy, NULL);
    VALIDATE_CONFIG(config, EGL_FALSE);

    if (s_display.getConfigAttrib(config, attribute, value))
    {
        return EGL_TRUE;
    }
    else
    {
        RETURN_ERROR(EGL_FALSE, EGL_BAD_ATTRIBUTE);
    }
}

EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win, const EGLint *attrib_list)
{
    VALIDATE_DISPLAY_INIT(dpy, NULL);
    VALIDATE_CONFIG(config, EGL_FALSE);
    if (win == 0) {
        setErrorReturn(EGL_BAD_MATCH, EGL_NO_SURFACE);
    }

    EGLint surfaceType;
    if (s_display.getConfigAttrib(config, EGL_SURFACE_TYPE, &surfaceType) == EGL_FALSE)    return EGL_FALSE;

    if (!(surfaceType & EGL_WINDOW_BIT)) {
        setErrorReturn(EGL_BAD_MATCH, EGL_NO_SURFACE);
    }

    if (static_cast<ANativeWindow*>(win)->common.magic != ANDROID_NATIVE_WINDOW_MAGIC) {
        setErrorReturn(EGL_BAD_NATIVE_WINDOW, EGL_NO_SURFACE);
    }

    egl_surface_t* surface = egl_window_surface_t::create(
            &s_display, config, surfaceType, static_cast<ANativeWindow*>(win));
    if (!surface) {
        setErrorReturn(EGL_BAD_ALLOC, EGL_NO_SURFACE);
    }

    return surface;
}

EGLSurface eglCreatePbufferSurface(EGLDisplay dpy, EGLConfig config, const EGLint *attrib_list)
{
    VALIDATE_DISPLAY_INIT(dpy, NULL);
    VALIDATE_CONFIG(config, EGL_FALSE);

    EGLint surfaceType;
    if (s_display.getConfigAttrib(config, EGL_SURFACE_TYPE, &surfaceType) == EGL_FALSE)    return EGL_FALSE;

    if (!(surfaceType & EGL_PBUFFER_BIT)) {
        setErrorReturn(EGL_BAD_MATCH, EGL_NO_SURFACE);
    }

    int32_t w = 0;
    int32_t h = 0;
    EGLint texFormat = EGL_NO_TEXTURE;
    EGLint texTarget = EGL_NO_TEXTURE;
    while (attrib_list && attrib_list[0]) {
        switch (attrib_list[0]) {
            case EGL_WIDTH:
                w = attrib_list[1];
                break;
            case EGL_HEIGHT:
                h = attrib_list[1];
                break;
            case EGL_TEXTURE_FORMAT:
                texFormat = attrib_list[1];
                break;
            case EGL_TEXTURE_TARGET:
                texTarget = attrib_list[1];
                break;
            default:
                break;
        };
        attrib_list+=2;
    }
    if (((texFormat == EGL_NO_TEXTURE)&&(texTarget != EGL_NO_TEXTURE)) ||
        ((texFormat != EGL_NO_TEXTURE)&&(texTarget == EGL_NO_TEXTURE))) {
        setErrorReturn(EGL_BAD_MATCH, EGL_NO_SURFACE);
    }
    // TODO: check EGL_TEXTURE_FORMAT - need to support eglBindTexImage

    GLenum pixelFormat;
    if (s_display.getConfigGLPixelFormat(config, &pixelFormat) == EGL_FALSE)
        setErrorReturn(EGL_BAD_MATCH, EGL_NO_SURFACE);

    egl_surface_t* surface = egl_pbuffer_surface_t::create(dpy, config,
            surfaceType, w, h, pixelFormat);
    if (!surface) {
        setErrorReturn(EGL_BAD_ALLOC, EGL_NO_SURFACE);
    }

    //setup attributes
    surface->setTextureFormat(texFormat);
    surface->setTextureTarget(texTarget);

    return surface;
}

EGLSurface eglCreatePixmapSurface(EGLDisplay dpy, EGLConfig config, EGLNativePixmapType pixmap, const EGLint *attrib_list)
{
    //XXX: Pixmap not supported. The host cannot render to a pixmap resource
    //     located on host. In order to support Pixmaps we should either punt
    //     to s/w rendering -or- let the host render to a buffer that will be
    //     copied back to guest at some sync point. None of those methods not
    //     implemented and pixmaps are not used with OpenGL anyway ...
    return EGL_NO_SURFACE;
}

EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface eglSurface)
{
    VALIDATE_DISPLAY_INIT(dpy, EGL_FALSE);
    VALIDATE_SURFACE_RETURN(eglSurface, EGL_FALSE);
    if (eglSurface == EGL_NO_SURFACE) {
        setErrorReturn(EGL_BAD_SURFACE, EGL_FALSE);
    }

    egl_surface_t* surface(static_cast<egl_surface_t*>(eglSurface));
    pthread_mutex_lock(&s_bindLock);
    if (surface->currentCount > 0) {
        // Still current (possibly on another thread): mark and let the
        // last unbind free it, instead of freeing under the renderer.
        surface->doomed = true;
        pthread_mutex_unlock(&s_bindLock);
        return EGL_TRUE;
    }
    pthread_mutex_unlock(&s_bindLock);
    freeSurfaceNow(surface);
    return EGL_TRUE;
}

EGLBoolean eglQuerySurface(EGLDisplay dpy, EGLSurface eglSurface, EGLint attribute, EGLint *value)
{
    VALIDATE_DISPLAY_INIT(dpy, EGL_FALSE);
    VALIDATE_SURFACE_RETURN(eglSurface, EGL_FALSE);
    if (eglSurface == EGL_NO_SURFACE || !value) {
        setErrorReturn(EGL_BAD_SURFACE, EGL_FALSE);
    }

    egl_surface_t* surface( static_cast<egl_surface_t*>(eglSurface) );
    EGLBoolean ret = EGL_TRUE;
    switch (attribute) {
        case EGL_CONFIG_ID:
            ret = s_display.getConfigAttrib(surface->config, EGL_CONFIG_ID, value);
            break;
        case EGL_WIDTH:
        case EGL_HEIGHT: {
            surface->refreshSize();
            *value = (attribute == EGL_WIDTH) ? surface->getWidth()
                                              : surface->getHeight();
            // Preview windows query 1x1 before layout while the buffer
            // is already full-size; log what RS is told, first queries
            // only, so a size-mismatch death is visible in logcat.
            static volatile int s_queryLog = 0;
            if (__sync_fetch_and_add(&s_queryLog, 1) < 8)
                ALOGE("rbgl querySurface %s=%d (surf %dx%d) pid=%d",
                        attribute == EGL_WIDTH ? "EGL_WIDTH" : "EGL_HEIGHT",
                        *value, (int)surface->getWidth(),
                        (int)surface->getHeight(), (int)getpid());
            eglBreadcrumb("eglQuerySurface %s=%d",
                    attribute == EGL_WIDTH ? "W" : "H", *value);
            break;
        }
        case EGL_TEXTURE_FORMAT:
            *value = surface->getTextureFormat();
            break;
        case EGL_TEXTURE_TARGET:
            *value = surface->getTextureTarget();
            break;
        case EGL_SWAP_BEHAVIOR:
            *value = surface->getSwapBehavior();
            break;
        case EGL_LARGEST_PBUFFER:
            // not modified for a window or pixmap surface
            // and we ignore it when creating a PBuffer surface (default is EGL_FALSE)
            if (surface->getSurfaceType() & EGL_PBUFFER_BIT) *value = EGL_FALSE;
            break;
        //TODO: complete other attributes
        default:
            ALOGE("eglQuerySurface %x  EGL_BAD_ATTRIBUTE", attribute);
            ret = setErrorFunc(EGL_BAD_ATTRIBUTE, EGL_FALSE);
            break;
    }

    return ret;
}

EGLBoolean eglBindAPI(EGLenum api)
{
    if (api != EGL_OPENGL_ES_API)
        setErrorReturn(EGL_BAD_PARAMETER, EGL_FALSE);
    return EGL_TRUE;
}

EGLenum eglQueryAPI()
{
    return EGL_OPENGL_ES_API;
}

EGLBoolean eglWaitClient()
{
    return eglWaitGL();
}

EGLBoolean eglReleaseThread()
{
    EGLThreadInfo *tInfo = getEGLThreadInfo();
    if (tInfo && tInfo->currentContext) {
        return eglMakeCurrent(&s_display, EGL_NO_CONTEXT, EGL_NO_SURFACE, EGL_NO_SURFACE);
    }
    return EGL_TRUE;
}

EGLSurface eglCreatePbufferFromClientBuffer(EGLDisplay dpy, EGLenum buftype, EGLClientBuffer buffer, EGLConfig config, const EGLint *attrib_list)
{
    //TODO
    ALOGW("%s not implemented", __FUNCTION__);
    return 0;
}

EGLBoolean eglSurfaceAttrib(EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint value)
{
    //TODO
    ALOGW("%s not implemented", __FUNCTION__);
    return 0;
}

EGLBoolean eglBindTexImage(EGLDisplay dpy, EGLSurface eglSurface, EGLint buffer)
{
    VALIDATE_DISPLAY_INIT(dpy, EGL_FALSE);
    VALIDATE_SURFACE_RETURN(eglSurface, EGL_FALSE);
    if (eglSurface == EGL_NO_SURFACE) {
        setErrorReturn(EGL_BAD_SURFACE, EGL_FALSE);
    }

    if (buffer != EGL_BACK_BUFFER) {
        setErrorReturn(EGL_BAD_PARAMETER, EGL_FALSE);
    }

    egl_surface_t* surface( static_cast<egl_surface_t*>(eglSurface) );

    if (surface->getTextureFormat() == EGL_NO_TEXTURE) {
        setErrorReturn(EGL_BAD_MATCH, EGL_FALSE);
    }

    if (!(surface->getSurfaceType() & EGL_PBUFFER_BIT)) {
        setErrorReturn(EGL_BAD_SURFACE, EGL_FALSE);
    }

    //It's now safe to cast to pbuffer surface
    egl_pbuffer_surface_t* pbSurface = (egl_pbuffer_surface_t*)surface;

    DEFINE_AND_VALIDATE_HOST_CONNECTION(EGL_FALSE);
    rcEnc->rcBindTexture(rcEnc, pbSurface->getRcColorBuffer());

    return GL_TRUE;
}

EGLBoolean eglReleaseTexImage(EGLDisplay dpy, EGLSurface surface, EGLint buffer)
{
    //TODO
    ALOGW("%s not implemented", __FUNCTION__);
    return 0;
}

EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval)
{
    VALIDATE_DISPLAY_INIT(dpy, EGL_FALSE);
    DEFINE_AND_VALIDATE_HOST_CONNECTION(EGL_FALSE);

    EGLContext_t* ctx = getEGLThreadInfo()->currentContext;
    if (!ctx) {
        setErrorReturn(EGL_BAD_CONTEXT, EGL_FALSE);
    }
    if (!ctx->draw) {
        setErrorReturn(EGL_BAD_SURFACE, EGL_FALSE);
    }
    egl_surface_t* draw(static_cast<egl_surface_t*>(ctx->draw));
    draw->setSwapInterval(interval);

    rcEnc->rcFBSetSwapInterval(rcEnc, interval); //TODO: implement on the host

    return EGL_TRUE;
}

EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share_context, const EGLint *attrib_list)
{
    VALIDATE_DISPLAY_INIT(dpy, EGL_NO_CONTEXT);
    VALIDATE_CONFIG(config, EGL_NO_CONTEXT);

    EGLint version = 1; //default
    while (attrib_list && attrib_list[0]) {
        if (attrib_list[0] == EGL_CONTEXT_CLIENT_VERSION) version = attrib_list[1];
        attrib_list+=2;
    }

    rbglInstallCrashHandler();
    eglBreadcrumb("eglCreateContext version=%d", version);
    setEGLThreadExitFn(&eglThreadExit);
    uint32_t rcShareCtx = 0;
    EGLContext_t * shareCtx = NULL;
    if (share_context) {
        shareCtx = static_cast<EGLContext_t*>(share_context);
        pthread_mutex_lock(&s_bindLock);
        bool shareDoomed = shareCtx->doomed;
        pthread_mutex_unlock(&s_bindLock);
        if (shareDoomed)
            setErrorReturn(EGL_BAD_CONTEXT, EGL_NO_CONTEXT);
        rcShareCtx = shareCtx->rcContext;
        if (shareCtx->dpy != dpy)
            setErrorReturn(EGL_BAD_MATCH, EGL_NO_CONTEXT);
    }

    DEFINE_AND_VALIDATE_HOST_CONNECTION(EGL_NO_CONTEXT);
    uint32_t rcContext = rcEnc->rcCreateContext(rcEnc, (uint32_t)config, rcShareCtx, version);
    if (!rcContext) {
        ALOGE("rcCreateContext returned 0");
        setErrorReturn(EGL_BAD_ALLOC, EGL_NO_CONTEXT);
    }

    EGLContext_t * context = new EGLContext_t(dpy, config, shareCtx);
    if (!context)
        setErrorReturn(EGL_BAD_ALLOC, EGL_NO_CONTEXT);

    context->version = version;
    context->rcContext = rcContext;


    return context;
}

EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx)
{
    VALIDATE_DISPLAY_INIT(dpy, EGL_FALSE);
    VALIDATE_CONTEXT_RETURN(ctx, EGL_FALSE);

    EGLContext_t * context = static_cast<EGLContext_t*>(ctx);
    pthread_mutex_lock(&s_bindLock);
    if (context->currentCount > 0) {
        // Current on this or another thread: stays usable until the
        // last unbind, then freed there. (Previously this unbound only
        // if current on the calling thread and freed regardless,
        // leaving the rendering thread with a dangling context.)
        context->doomed = true;
        pthread_mutex_unlock(&s_bindLock);
        return EGL_TRUE;
    }
    pthread_mutex_unlock(&s_bindLock);
    freeContextNow(context);
    return EGL_TRUE;
}

EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx)
{
    rbglInstallCrashHandler();
    eglBreadcrumb("eglMakeCurrent draw=%p read=%p ctx=%p", draw, read, ctx);
    VALIDATE_DISPLAY_INIT(dpy, EGL_FALSE);
    VALIDATE_SURFACE_RETURN(draw, EGL_FALSE);
    VALIDATE_SURFACE_RETURN(read, EGL_FALSE);

    if ((read == EGL_NO_SURFACE && draw == EGL_NO_SURFACE) && (ctx != EGL_NO_CONTEXT))
        setErrorReturn(EGL_BAD_MATCH, EGL_FALSE);
    if ((read != EGL_NO_SURFACE || draw != EGL_NO_SURFACE) && (ctx == EGL_NO_CONTEXT))
        setErrorReturn(EGL_BAD_MATCH, EGL_FALSE);

    setEGLThreadExitFn(&eglThreadExit);
    EGLContext_t * context = static_cast<EGLContext_t*>(ctx);
    egl_surface_t * drawSurf = static_cast<egl_surface_t *>(draw);
    egl_surface_t * readSurf = static_cast<egl_surface_t *>(read);
    EGLThreadInfo *tInfo = getEGLThreadInfo();

    // Window surfaces dequeue lazily here (outside the bind lock:
    // dequeue can block on the BufferQueue, and another thread may
    // need the lock to destroy a surface and free a buffer).
    if ((drawSurf && !drawSurf->ensureReady()) ||
            (readSurf && readSurf != drawSurf && !readSurf->ensureReady())) {
        // If the surface being replaced was destroyed while current,
        // it still holds its dequeued buffer until unbind, which can
        // starve this dequeue. Release that doomed binding and retry
        // once; the old surface was already destroyed, so unbinding
        // it early loses nothing.
        bool oldDoomed = false;
        pthread_mutex_lock(&s_bindLock);
        if (tInfo->currentContext) {
            egl_surface_t *od = static_cast<egl_surface_t*>(
                    tInfo->currentContext->draw);
            egl_surface_t *orr = static_cast<egl_surface_t*>(
                    tInfo->currentContext->read);
            oldDoomed = (od && od->doomed && od != drawSurf && od != readSurf) ||
                    (orr && orr->doomed && orr != drawSurf && orr != readSurf);
        }
        pthread_mutex_unlock(&s_bindLock);
        if (!oldDoomed)
            return EGL_FALSE;  // error already set (EGL_BAD_ALLOC)
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if ((drawSurf && !drawSurf->ensureReady()) ||
                (readSurf && readSurf != drawSurf && !readSurf->ensureReady()))
            return EGL_FALSE;
    }

    pthread_mutex_lock(&s_bindLock);
    if (context && context->doomed) {
        pthread_mutex_unlock(&s_bindLock);
        setErrorReturn(EGL_BAD_CONTEXT, EGL_FALSE);
    }
    if ((drawSurf && drawSurf->doomed) || (readSurf && readSurf->doomed)) {
        pthread_mutex_unlock(&s_bindLock);
        setErrorReturn(EGL_BAD_SURFACE, EGL_FALSE);
    }
    if (context && context->currentCount > 0 &&
            tInfo->currentContext != context) {
        // Current on another thread.
        pthread_mutex_unlock(&s_bindLock);
        setErrorReturn(EGL_BAD_ACCESS, EGL_FALSE);
    }
    if ((drawSurf && drawSurf->currentCount > 0 &&
                (!tInfo->currentContext ||
                 (tInfo->currentContext->draw != draw &&
                  tInfo->currentContext->read != draw))) ||
            (readSurf && readSurf->currentCount > 0 &&
                (!tInfo->currentContext ||
                 (tInfo->currentContext->draw != read &&
                  tInfo->currentContext->read != read)))) {
        pthread_mutex_unlock(&s_bindLock);
        setErrorReturn(EGL_BAD_ACCESS, EGL_FALSE);
    }

    // No "binding unchanged" early return: the host binding can have
    // changed under us (surface resized on another thread, flush
    // restore failure), and only re-issuing rcMakeCurrent resyncs it.
    // Skipping it left GL rendering into a destroyed host pbuffer
    // while the guest believed the surface was current.
    HostConnection *hostCon = NULL;
    renderControl_encoder_context_t *rcEnc = NULL;
    if (context || tInfo->currentContext || tInfo->hostConn) {
        hostCon = HostConnection::get();
        rcEnc = hostCon ? hostCon->rcEncoder() : NULL;
        if (!rcEnc) {
            pthread_mutex_unlock(&s_bindLock);
            ALOGE("egl: Failed to get host connection\n");
            return EGL_FALSE;
        }
    }
    uint32_t ctxHandle = (context) ? context->rcContext : 0;
    uint32_t drawHandle = (drawSurf) ? drawSurf->getRcSurface() : 0;
    uint32_t readHandle = (readSurf) ? readSurf->getRcSurface() : 0;
    if (rcEnc && rcEnc->rcMakeCurrent(rcEnc, ctxHandle, drawHandle, readHandle) == EGL_FALSE) {
        pthread_mutex_unlock(&s_bindLock);
        ALOGE("rcMakeCurrent ctx=%u draw=%u read=%u returned EGL_FALSE",
                ctxHandle, drawHandle, readHandle);
        setErrorReturn(EGL_BAD_CONTEXT, EGL_FALSE);
    }

    EGLContext_t *old = tInfo->currentContext;
    EGLSurface oldDraw = old ? old->draw : EGL_NO_SURFACE;
    EGLSurface oldRead = old ? old->read : EGL_NO_SURFACE;

    // Ref the new binding before unref'ing the old one, so rebinding
    // the same surface/context never transiently hits zero.
    if (context && context != old) {
        context->currentCount++;
        context->flags |= EGLContext_t::IS_CURRENT;
    }
    if (drawSurf)
        drawSurf->currentCount++;
    if (readSurf && readSurf != drawSurf)
        readSurf->currentCount++;
    if (context) {
        context->draw = draw;
        context->read = read;
        if (context->version == 2) {
            hostCon->gl2Encoder()->setClientState(context->getClientState());
            hostCon->gl2Encoder()->setSharedGroup(context->getSharedGroup());
        }
        else {
            hostCon->glEncoder()->setClientState(context->getClientState());
            hostCon->glEncoder()->setSharedGroup(context->getSharedGroup());
        }
    }
    else if (old) {
        //release ClientState & SharedGroup
        if (old->version == 2) {
            hostCon->gl2Encoder()->setClientState(NULL);
            hostCon->gl2Encoder()->setSharedGroup(GLSharedGroupPtr(NULL));
        }
        else {
            hostCon->glEncoder()->setClientState(NULL);
            hostCon->glEncoder()->setSharedGroup(GLSharedGroupPtr(NULL));
        }
    }
    tInfo->currentContext = context;

    DoomedObjects doomed;
    unrefBindingLocked(old != context ? old : NULL, oldDraw, oldRead, &doomed);
    pthread_mutex_unlock(&s_bindLock);
    doomed.freeAll();

    //Check maybe we need to init the encoder, if it's first eglMakeCurrent
    if (context) {
        if (context->version == 2) {
            if (!hostCon->gl2Encoder()->isInitialized()) {
                s_display.gles2_iface()->init();
                hostCon->gl2Encoder()->setInitialized();
                ClientAPIExts::initClientFuncs(s_display.gles2_iface(), 1);
            }
        }
        else {
            if (!hostCon->glEncoder()->isInitialized()) {
                s_display.gles_iface()->init();
                hostCon->glEncoder()->setInitialized();
                ClientAPIExts::initClientFuncs(s_display.gles_iface(), 0);
            }
        }
    }

    return EGL_TRUE;
}

EGLContext eglGetCurrentContext()
{
    return getEGLThreadInfo()->currentContext;
}

EGLSurface eglGetCurrentSurface(EGLint readdraw)
{
    EGLContext_t * context = getEGLThreadInfo()->currentContext;
    if (!context)
        return EGL_NO_SURFACE; //not an error

    switch (readdraw) {
        case EGL_READ:
            return context->read;
        case EGL_DRAW:
            return context->draw;
        default:
            setErrorReturn(EGL_BAD_PARAMETER, EGL_NO_SURFACE);
    }
}

EGLDisplay eglGetCurrentDisplay()
{
    EGLContext_t * context = getEGLThreadInfo()->currentContext;
    if (!context)
        return EGL_NO_DISPLAY; //not an error

    return context->dpy;
}

EGLBoolean eglQueryContext(EGLDisplay dpy, EGLContext ctx, EGLint attribute, EGLint *value)
{
    VALIDATE_DISPLAY_INIT(dpy, EGL_FALSE);
    VALIDATE_CONTEXT_RETURN(ctx, EGL_FALSE);

    EGLContext_t * context = static_cast<EGLContext_t*>(ctx);

    EGLBoolean ret = EGL_TRUE;
    switch (attribute) {
        case EGL_CONFIG_ID:
            ret = s_display.getConfigAttrib(context->config, EGL_CONFIG_ID, value);
            break;
        case EGL_CONTEXT_CLIENT_TYPE:
            *value = EGL_OPENGL_ES_API;
            break;
        case EGL_CONTEXT_CLIENT_VERSION:
            *value = context->version;
            break;
        case EGL_RENDER_BUFFER:
            if (!context->draw)
                *value = EGL_NONE;
            else
                *value = EGL_BACK_BUFFER; //single buffer not supported
            break;
        default:
            ALOGE("eglQueryContext %x  EGL_BAD_ATTRIBUTE", attribute);
            setErrorReturn(EGL_BAD_ATTRIBUTE, EGL_FALSE);
            break;
    }

    return ret;
}

EGLBoolean eglWaitGL()
{
    EGLThreadInfo *tInfo = getEGLThreadInfo();
    if (!tInfo || !tInfo->currentContext) {
        return EGL_FALSE;
    }

    if (tInfo->currentContext->version == 2) {
        s_display.gles2_iface()->finish();
    }
    else {
        s_display.gles_iface()->finish();
    }

    return EGL_TRUE;
}

EGLBoolean eglWaitNative(EGLint engine)
{
    return EGL_TRUE;
}

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface eglSurface)
{
    VALIDATE_DISPLAY_INIT(dpy, EGL_FALSE);
    if (eglSurface == EGL_NO_SURFACE)
        setErrorReturn(EGL_BAD_SURFACE, EGL_FALSE);

    DEFINE_AND_VALIDATE_HOST_CONNECTION(EGL_FALSE);

    egl_surface_t* d = static_cast<egl_surface_t*>(eglSurface);
    if (d->dpy != dpy)
        setErrorReturn(EGL_BAD_DISPLAY, EGL_FALSE);

    // post the surface
    EGLBoolean ok = d->swapBuffers();
    hostCon->flush();
    return ok;
}

EGLBoolean eglCopyBuffers(EGLDisplay dpy, EGLSurface surface, EGLNativePixmapType target)
{
    //TODO :later
    return 0;
}

EGLBoolean eglLockSurfaceKHR(EGLDisplay display, EGLSurface surface, const EGLint *attrib_list)
{
    //TODO later
    return 0;
}

EGLBoolean eglUnlockSurfaceKHR(EGLDisplay display, EGLSurface surface)
{
    //TODO later
    return 0;
}

EGLImageKHR eglCreateImageKHR(EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buffer, const EGLint *attrib_list)
{
    VALIDATE_DISPLAY_INIT(dpy, EGL_NO_IMAGE_KHR);
    if (ctx != EGL_NO_CONTEXT) {
        setErrorReturn(EGL_BAD_CONTEXT, EGL_NO_IMAGE_KHR);
    }
    if (target != EGL_NATIVE_BUFFER_ANDROID) {
        setErrorReturn(EGL_BAD_PARAMETER, EGL_NO_IMAGE_KHR);
    }

    android_native_buffer_t* native_buffer = (android_native_buffer_t*)buffer;

    if (native_buffer->common.magic != ANDROID_NATIVE_BUFFER_MAGIC)
        setErrorReturn(EGL_BAD_PARAMETER, EGL_NO_IMAGE_KHR);

    if (native_buffer->common.version != sizeof(android_native_buffer_t))
        setErrorReturn(EGL_BAD_PARAMETER, EGL_NO_IMAGE_KHR);

    switch (native_buffer->format) {
        case HAL_PIXEL_FORMAT_RGBA_8888:
        case HAL_PIXEL_FORMAT_RGBX_8888:
        case HAL_PIXEL_FORMAT_RGB_888:
        case HAL_PIXEL_FORMAT_RGB_565:
        case HAL_PIXEL_FORMAT_BGRA_8888:
        case HAL_PIXEL_FORMAT_RGBA_5551:
        case HAL_PIXEL_FORMAT_RGBA_4444:
            break;
        default:
            setErrorReturn(EGL_BAD_PARAMETER, EGL_NO_IMAGE_KHR);
    }

    native_buffer->common.incRef(&native_buffer->common);
    return (EGLImageKHR)native_buffer;
}

EGLBoolean eglDestroyImageKHR(EGLDisplay dpy, EGLImageKHR img)
{
    VALIDATE_DISPLAY_INIT(dpy, EGL_FALSE);
    android_native_buffer_t* native_buffer = (android_native_buffer_t*)img;

    if (native_buffer->common.magic != ANDROID_NATIVE_BUFFER_MAGIC)
        setErrorReturn(EGL_BAD_PARAMETER, EGL_FALSE);

    if (native_buffer->common.version != sizeof(android_native_buffer_t))
        setErrorReturn(EGL_BAD_PARAMETER, EGL_FALSE);

    native_buffer->common.decRef(&native_buffer->common);

    return EGL_TRUE;
}

#define FENCE_SYNC_HANDLE (EGLSyncKHR)0xFE4CE

EGLSyncKHR eglCreateSyncKHR(EGLDisplay dpy, EGLenum type,
        const EGLint *attrib_list)
{
    // TODO: This implementation could be faster. We should require the host EGL
    // to support KHR_fence_sync, or at least pipe the fence command to the host
    // and wait for it (probably involving a glFinish on the host) in
    // eglClientWaitSyncKHR.

    VALIDATE_DISPLAY(dpy, EGL_NO_SYNC_KHR);

    if (type != EGL_SYNC_FENCE_KHR ||
            (attrib_list != NULL && attrib_list[0] != EGL_NONE)) {
        setErrorReturn(EGL_BAD_ATTRIBUTE, EGL_NO_SYNC_KHR);
    }

    EGLThreadInfo *tInfo = getEGLThreadInfo();
    if (!tInfo || !tInfo->currentContext) {
        setErrorReturn(EGL_BAD_MATCH, EGL_NO_SYNC_KHR);
    }

    if (tInfo->currentContext->version == 2) {
        s_display.gles2_iface()->finish();
    } else {
        s_display.gles_iface()->finish();
    }

    return FENCE_SYNC_HANDLE;
}

EGLBoolean eglDestroySyncKHR(EGLDisplay dpy, EGLSyncKHR sync)
{
    if (sync != FENCE_SYNC_HANDLE) {
        setErrorReturn(EGL_BAD_PARAMETER, EGL_FALSE);
    }

    return EGL_TRUE;
}

EGLint eglClientWaitSyncKHR(EGLDisplay dpy, EGLSyncKHR sync, EGLint flags,
        EGLTimeKHR timeout)
{
    if (sync != FENCE_SYNC_HANDLE) {
        setErrorReturn(EGL_BAD_PARAMETER, EGL_FALSE);
    }

    return EGL_CONDITION_SATISFIED_KHR;
}

EGLBoolean eglGetSyncAttribKHR(EGLDisplay dpy, EGLSyncKHR sync,
        EGLint attribute, EGLint *value)
{
    if (sync != FENCE_SYNC_HANDLE) {
        setErrorReturn(EGL_BAD_PARAMETER, EGL_FALSE);
    }

    switch (attribute) {
    case EGL_SYNC_TYPE_KHR:
        *value = EGL_SYNC_FENCE_KHR;
        return EGL_TRUE;
    case EGL_SYNC_STATUS_KHR:
        *value = EGL_SIGNALED_KHR;
        return EGL_TRUE;
    case EGL_SYNC_CONDITION_KHR:
        *value = EGL_SYNC_PRIOR_COMMANDS_COMPLETE_KHR;
        return EGL_TRUE;
    default:
        setErrorReturn(EGL_BAD_ATTRIBUTE, EGL_FALSE);
    }
}
