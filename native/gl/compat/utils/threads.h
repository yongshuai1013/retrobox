// RetroBox：android::Mutex／AutoMutex 的最小替身。
#pragma once
#include <pthread.h>

namespace android {

class Mutex {
public:
    Mutex() { pthread_mutex_init(&mM, NULL); }
    ~Mutex() { pthread_mutex_destroy(&mM); }
    void lock() { pthread_mutex_lock(&mM); }
    void unlock() { pthread_mutex_unlock(&mM); }
    class Autolock {
    public:
        explicit Autolock(Mutex& m) : mL(m) { mL.lock(); }
        ~Autolock() { mL.unlock(); }
    private:
        Mutex& mL;
    };
private:
    pthread_mutex_t mM;
};

typedef Mutex::Autolock AutoMutex;

}  // namespace android
