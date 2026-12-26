/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * rb_zygisk.c — see rb_zygisk.h.
 */
#include "qemu/osdep.h"
#include "rb_zygisk.h"

static int rb_zygisk_cache = -1;

bool rb_zygisk_enabled(void)
{
    if (rb_zygisk_cache < 0) {
        const char *v = getenv("GUEST_ZYGISK");
        rb_zygisk_cache = (v && v[0] == '1') ? 1 : 0;
    }
    return rb_zygisk_cache == 1;
}

char *rb_zygisk_env_for(const char *exe, char **envp, int envc)
{
    const char *base, *shim;
    int k;

    if (!rb_zygisk_enabled() || !exe) {
        return NULL;
    }
    base = strrchr(exe, '/');
    base = base ? base + 1 : exe;
    if (strcmp(base, "app_process") != 0 &&
        strcmp(base, "app_process64") != 0) {
        return NULL;
    }
    /* The guest asked for its own preload (e.g. init setenv): respect it. */
    for (k = 0; k < envc; k++) {
        if (!strncmp(envp[k], "LD_PRELOAD=", 11)) {
            return NULL;
        }
    }
    shim = getenv("GUEST_ZYGISK_SHIM");
    if (!shim || !shim[0]) {
        shim = "/system/lib64/rbzygisk.so";
    }
    if (getenv("RB_ZYGISK_DEBUG")) {
        fprintf(stderr, "[rb-zygisk] %s -> LD_PRELOAD=%s\n", exe, shim);
    }
    return g_strdup_printf("LD_PRELOAD=%s", shim);
}
