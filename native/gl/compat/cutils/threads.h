// RetroBox：cutils 的 thread_store／mutex_t，直接用 pthread。
#pragma once
#include <pthread.h>

typedef pthread_mutex_t mutex_t;
#define mutex_init(m) pthread_mutex_init(m, NULL)
#define mutex_lock(m) pthread_mutex_lock(m)
#define mutex_unlock(m) pthread_mutex_unlock(m)
#define mutex_destroy(m) pthread_mutex_destroy(m)

typedef struct {
    pthread_mutex_t lock;
    int has_key;
    pthread_key_t key;
} thread_store_t;
#define THREAD_STORE_INITIALIZER { PTHREAD_MUTEX_INITIALIZER, 0, 0 }

static inline void* thread_store_get(thread_store_t* s) {
    return s->has_key ? pthread_getspecific(s->key) : NULL;
}
static inline void thread_store_set(thread_store_t* s, void* value, void (*destroy)(void*)) {
    pthread_mutex_lock(&s->lock);
    if (!s->has_key && pthread_key_create(&s->key, destroy) == 0) s->has_key = 1;
    pthread_mutex_unlock(&s->lock);
    pthread_setspecific(s->key, value);
}
