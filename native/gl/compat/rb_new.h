// RetroBox：不連結 libstdc++／libc++，placement new 自己宣告。
#pragma once
#include <stddef.h>
#ifndef RB_HAVE_PLACEMENT_NEW
#define RB_HAVE_PLACEMENT_NEW
inline void* operator new(size_t, void* p) noexcept { return p; }
inline void operator delete(void*, void*) noexcept {}
#endif
