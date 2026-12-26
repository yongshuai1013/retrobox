// RetroBox：android_atomic_* 改用編譯器內建（語意相同：回傳舊值）。
#pragma once
#include <stdint.h>
static inline int32_t android_atomic_inc(volatile int32_t* a) { return __atomic_fetch_add(a, 1, __ATOMIC_SEQ_CST); }
static inline int32_t android_atomic_dec(volatile int32_t* a) { return __atomic_fetch_sub(a, 1, __ATOMIC_SEQ_CST); }
