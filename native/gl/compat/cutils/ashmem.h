// libcutils 提供（2.3 與 4.x 都有）。
#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
int ashmem_create_region(const char* name, size_t size);
#ifdef __cplusplus
}
#endif
