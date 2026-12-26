/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * rbzygisk.c — guest-side Zygisk loader shim (RetroBox).
 *
 * This library is preloaded into the guest zygote by the engine patch
 * (engine/rb/patches/0006-rb-zygisk-inject.patch): when the guest
 * execve()s app_process{,64} and GUEST_ZYGISK=1, QEMU adds
 * LD_PRELOAD=<this file> to the child environment, so the guest
 * linker maps it into zygote at exec time — the same place a ptrace
 * injection would land it on a real device, without ptrace.
 *
 * Stage 1 (this file): discover modules.  Scan the standard Magisk
 * layout /data/adb/modules/<id>/zygisk/*.so, dlopen each, and report
 * whether it exports zygisk_module_entry.  Calling the entry point
 * with a Zygisk API table and dispatching specialize callbacks is
 * stage 2 (needs the exact Magisk zygisk.hpp ABI).
 */
#include <dirent.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void rbz_log(const char *msg)
{
    FILE *f = fopen("/data/local/tmp/rbzygisk.log", "a");

    if (f) {
        fprintf(f, "%s pid=%d\n", msg, (int)getpid());
        fclose(f);
    }
}

static int rbz_ends_with(const char *s, const char *suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && !strcmp(s + a - b, suffix);
}

__attribute__((constructor)) static void rbz_init(void)
{
    DIR *d;
    struct dirent *de;
    char msg[512];

    rbz_log("rbzygisk shim loaded");
    d = opendir("/data/adb/modules");
    if (!d) {
        rbz_log("no /data/adb/modules directory");
        return;
    }
    while ((de = readdir(d)) != NULL) {
        char zdir[256];
        DIR *zd;
        struct dirent *ze;

        if (de->d_name[0] == '.') continue;
        snprintf(zdir, sizeof(zdir), "/data/adb/modules/%s/zygisk", de->d_name);
        zd = opendir(zdir);
        if (!zd) continue;
        while ((ze = readdir(zd)) != NULL) {
            char full[512];
            void *h, *sym;

            if (!rbz_ends_with(ze->d_name, ".so")) continue;
            snprintf(full, sizeof(full), "%s/%s", zdir, ze->d_name);
            h = dlopen(full, RTLD_NOW);
            if (!h) {
                snprintf(msg, sizeof(msg), "dlopen failed %s: %s", full, dlerror());
                rbz_log(msg);
                continue;
            }
            sym = dlsym(h, "zygisk_module_entry");
            snprintf(msg, sizeof(msg), "module %s entry=%s", full,
                     sym ? "found" : "MISSING");
            rbz_log(msg);
        }
        closedir(zd);
    }
    closedir(d);
}
