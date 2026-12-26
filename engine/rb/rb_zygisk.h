/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * rb_zygisk.h — Zygisk-style module loading by patch, not by ptrace.
 *
 * On a real device Zygisk injects its loader into zygote with ptrace.
 * Under QEMU user-mode that cannot work: the guest has no real memory
 * image on the host to write code into — QEMU itself is the loader of
 * every guest program.  So we do the injection where QEMU already is:
 * when the guest execve()s the zygote binary (app_process /
 * app_process64), the execve-reenter path adds
 * LD_PRELOAD=<shim> to the child QEMU's environment, the guest linker
 * maps the shim into zygote at exec time, and from there on it behaves
 * exactly like the ptrace-injected loader: forked app processes
 * inherit it, and the shim calls each module's entry point with a
 * Zygisk API table and dispatches the specialize callbacks.
 *
 * Gated by GUEST_ZYGISK=1 (set by core when the guest tree contains
 * Magisk modules with zygisk libraries).  Shim path overridable with
 * GUEST_ZYGISK_SHIM (guest path, default /system/lib64/rbzygisk.so).
 */
#ifndef RB_ZYGISK_H
#define RB_ZYGISK_H

#include <stdbool.h>

bool rb_zygisk_enabled(void);

/* If `exe` (guest path) is the zygote binary and the guest envp has no
 * LD_PRELOAD of its own, return a malloc'd "LD_PRELOAD=<shim>" string
 * for the child environment; otherwise NULL. */
char *rb_zygisk_env_for(const char *exe, char **envp, int envc);

#endif /* RB_ZYGISK_H */
