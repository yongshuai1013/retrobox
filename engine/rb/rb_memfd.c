/*
 * RetroBox: memfd_create fallback for host kernels older than Linux 3.17.
 * Copyright (C) 2026 RetroBox contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * 很多 Android 7.1 手機的核心是 3.10，沒有 memfd_create。這裡覆蓋 libc 的
 * memfd_create：系統呼叫回 ENOSYS 時，改在 $GUEST_TMPDIR 建一個立即刪除的
 * 暫存檔。檔名固定以 "memfd:<name>" 開頭，引擎用 /proc/self/fd 的連結名稱
 * 辨認自己的區域（guest_ashmem.c），所以不用改。一般檔案不支援 seal，
 * ashmem 的唯讀限制改由引擎自己的表格把關（它原本就支援舊核心）。
 *
 * GUEST_NO_MEMFD=1 可在新核心上強制走後備路徑（測試用）。
 */
#include "qemu/osdep.h"
#include <sys/syscall.h>

int memfd_create(const char *name, unsigned int flags)
{
    const char *dir;
    char path[PATH_MAX];
    char safe[200];
    size_t i;
    int fd;

#ifdef __NR_memfd_create
    if (!getenv("GUEST_NO_MEMFD")) {
        fd = syscall(__NR_memfd_create, name, flags);
        if (fd >= 0 || errno != ENOSYS) {
            return fd;
        }
    }
#endif
    dir = getenv("GUEST_TMPDIR");
    if (!dir) {
        errno = ENOSYS;
        return -1;
    }
    for (i = 0; i + 1 < sizeof safe && name[i]; i++) {
        safe[i] = name[i] == '/' ? '_' : name[i];
    }
    safe[i] = '\0';
    snprintf(path, sizeof path, "%s/memfd:%s.XXXXXX", dir, safe);
    fd = mkostemp(path, (flags & 1u /* MFD_CLOEXEC */) ? O_CLOEXEC : 0);
    if (fd >= 0) {
        unlink(path);
    }
    return fd;
}
