/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * rbself.c — RetroBox native-mode runner (stage 1).
 *
 * Runs the guest's own arm64 programs directly on an arm64 Android
 * host: the guest keeps its own linker, libc and thread pointer, and
 * its code executes at full native speed.  A seccomp filter traps a
 * small set of syscalls (path family, execve, id family, ioctl,
 * mount family, mmap) — but only when the instruction pointer is
 * inside the guest address range, so host code in this process is
 * never trapped.  Trapped calls land in a SIGSYS handler that
 * redirects paths under the guest tree, services execve by loading
 * the new program, fakes the guest uid/gid, backs /dev/ashmem with a
 * memfd, and passes everything else through with a raw host svc.
 *
 * Guest address layout (one 2 GiB window starting at GUEST_BASE):
 *   [0,          256 MiB)  main image + its interp (linker64)
 *   [256 MiB,    1 GiB)   arena for guest mmap() calls (linker libs,
 *                          Dalvik JIT cache, guest malloc arenas)
 *   [1 GiB,      1 GiB+)  guest stacks (8 MiB each, bump-allocated)
 * The window reservation makes the IP-range check in the BPF filter
 * exact: guest code can only live inside it.
 *
 * Stage 1 limits (deliberate):
 * - mount() is a fake success; the virtual mount table used by the
 *   QEMU engine (engine/rb/rb_mount.c) is not consulted yet.
 * - virtual uid/gid and SELinux process-attr strings are per-process
 *   globals, not per-thread.
 * Binder ioctls are translated by rb_binder.c onto the same binderd
 * socket the QEMU engine uses.
 *
 * Usage: librbself.so <tree> -- <guest argv...>
 * Environment: the usual RetroBox guest environment (GUEST_BINDER…)
 * plus RBSELF_DEBUG=1 for trap logging to stderr.
 */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/xattr.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <ucontext.h>
#include <unistd.h>

#include "rb_binder.h"

/* Pin asm-generic aarch64 numbers: the sigaltstack/set_tid_address
 * trap + handler cases are #ifdef-guarded, so a build header missing
 * the macro would silently compile the virtualisation out and let a
 * guest sigaltstack reach the kernel and replace the host SIGSYS
 * altstack.  (The 8.0 native 139 once blamed on this was not
 * altstack at all: it was the trace path-copy treating mprotect
 * nr226 a0 as a string; see rb_sigsys_work.) */
#ifndef __NR_sigaltstack
#define __NR_sigaltstack 132
#endif
#ifndef __NR_set_tid_address
#define __NR_set_tid_address 96
#endif
#ifndef __NR_exit
#define __NR_exit 93
#endif
#ifndef __NR_exit_group
#define __NR_exit_group 94
#endif
/* madvise is used directly by the arena munmap bookkeeping below;
 * pin it for the same reason (a missing macro must not silently
 * turn that path into a plain munmap). */
#ifndef __NR_madvise
#define __NR_madvise 233
#endif
#ifndef MADV_DONTNEED
#define MADV_DONTNEED 4
#endif
/* Same pinning for the create_socket path family: if a build header
 * ever lacked __NR_fchmodat, both the trap-table entry and the
 * handler case would compile out silently and guest fchmodat would
 * reach the host's own /dev/socket (ENOENT, no log) -- exactly the
 * Build #35 property_service death shape.  Pin the asm-generic
 * aarch64 numbers so that can never be the explanation again. */
#ifndef __NR_fchmodat
#define __NR_fchmodat 53
#endif
#ifndef __NR_fchownat
#define __NR_fchownat 54
#endif
#ifndef __NR_unlinkat
#define __NR_unlinkat 35
#endif
#ifndef __NR_getsockname
#define __NR_getsockname 204
#endif

#define GUEST_BASE   (0x20ULL << 32)
#define GUEST_SPAN   (256UL << 20)            /* main + interp */
#define ARENA_START  (GUEST_BASE + (256UL << 20))
#define ARENA_END    (GUEST_BASE + 0x30000000ULL)   /* heap carve-out above */
#define STACK_START  (GUEST_BASE + (1UL << 30))
#define GUEST_END    (GUEST_BASE + (2UL << 30))
/* Static ET_EXEC images (init, ueventd…) carry baked absolute
 * pointers at their link vaddr (0x400000…), so they must run mapped
 * at that vaddr, not relocated into the window.  Traps therefore
 * cover two ranges: the window and this low exec range.  Host code
 * never runs below 256 MiB in an Android app process. */
#define RB_EXEC_LO   0x10000ULL
#define RB_EXEC_HI   0x20000000ULL
#define RB_HEAP_START (GUEST_BASE + 0x30000000ULL)
#define RB_HEAP_END   (GUEST_BASE + 0x38000000ULL)
#define STACK_SIZE   (8UL << 20)
#define PATH_MAX_RB  1024

static const char *rb_tree;                   /* host path of guest root */
static char rb_guest_cwd[PATH_MAX_RB] = "/";
static char *rb_guest_exe;                    /* guest-form argv[0] */
static char *rb_guest_cmdline;                /* argv joined with \0 */
static int rb_argc;
static char **rb_argv;                        /* host copies */
static uid_t v_uid, v_euid;
static gid_t v_gid, v_egid, v_sgid;
static uid_t v_suid;
/* Supplementary groups as the guest set them (setgroups/getgroups are
 * trapped; the host app's real groups must not leak through). */
static gid_t rb_groups[64];
static int rb_groups_count;
static uid_t rb_fsuid, rb_fsgid;
#define RB_CAP_SETGID 6
#define RB_CAP_SETUID 7
#define RB_CAP_SETPCAP 8
static unsigned int rb_cap_eff[2], rb_cap_perm[2], rb_cap_inh[2];
static unsigned int rb_cap_bset[2], rb_cap_amb[2];
static int rb_keepcaps;
static unsigned int rb_securebits; /* PR_SET_SECUREBITS record; SECBIT_KEEP_CAPS=1<<4 */
static int rb_no_new_privs;    /* PR_SET_NO_NEW_PRIVS model (opt 39 reads it back); survives exec */
static int rb_seccomp_mode;    /* PR_GET_SECCOMP model: 0 none, 1 strict, 2 filter; survives exec */
static int rb_trace_on;
struct rb_trace_ent { int32_t nr; int32_t pid; int32_t tid; long a0, a1, a2, a3, res; uintptr_t pc, lr; char path[96]; };
/* Main image extent as loaded (for the fake /proc/self/maps: parsers
 * that locate the stack or the exe mapping must see ranges that
 * actually contain sp / the entry point). */
static uintptr_t rb_img_lo, rb_img_hi;
static struct rb_trace_ent rb_trace[1024];
static volatile int rb_trace_pos;
static volatile int rb_hstk_owner;   /* handler-stack lock (defined early: execve child clears it) */
static volatile int rb_hstk_owner_pid;
static volatile int rb_hstk_depth;   /* nested entries by the owner thread */
static int rb_debug_on;
static uintptr_t rb_arena_next = ARENA_START;
static uintptr_t rb_heap_cur;
static uintptr_t rb_stack_next = STACK_START;

/* Exact-low ranges granted by the mmap trap (ART boot image at
 * 0x70000000, the PROT_NONE oat reservation after it, heap spaces).
 * A later guest MAP_FIXED fully inside one of these is the owner
 * replacing its own reservation — the ELF linker mapping boot.oat
 * segments into the oat reservation — and must be honored verbatim
 * at the exact address.  diag8new9: NOREPLACE failed EEXIST on our
 * own reservation, the segment slid into the arena while the oat
 * header points at 0x70d09000+, and zygote died SIGSEGV_ACCERR
 * executing the PROT_NONE reservation (0x71568070) x14.  MAP_FIXED
 * anywhere else keeps the NOREPLACE-then-slide behavior. */
#define RB_EXACT_RES_MAX 128
static struct { uintptr_t addr; size_t len; } rb_exact_res[RB_EXACT_RES_MAX];
static int rb_exact_res_n;
static void rb_exact_res_add(uintptr_t addr, size_t len)
{
    if (rb_exact_res_n < RB_EXACT_RES_MAX) {
        rb_exact_res[rb_exact_res_n].addr = addr;
        rb_exact_res[rb_exact_res_n].len = len;
        rb_exact_res_n++;
    }
}
static int rb_exact_res_contains(uintptr_t addr, size_t len)
{
    int i;
    for (i = 0; i < rb_exact_res_n; i++) {
        uintptr_t base = rb_exact_res[i].addr;
        size_t rlen = rb_exact_res[i].len;
        if (addr >= base && len <= rlen && addr - base <= rlen - len)
            return 1;
    }
    return 0;
}
static void rb_exact_res_forget(uintptr_t addr, size_t len)
{
    int i;
    for (i = 0; i < rb_exact_res_n; i++) {
        uintptr_t base = rb_exact_res[i].addr;
        size_t rlen = rb_exact_res[i].len;
        if (addr < base + rlen && base < addr + len) {
            rb_exact_res[i] = rb_exact_res[--rb_exact_res_n];
            i--;
        }
    }
}
static void rb_exact_res_reset(void) { rb_exact_res_n = 0; }

enum { FD_NONE = 0, FD_BINDER = 1, FD_ASHMEM = 2, FD_SOCKET = 3, FD_PROPS = 4, FD_SELINUX_NL = 5, FD_LOGDW = 6, FD_TOMBSTONED = 7, FD_TUN = 8, FD_NETLINK = 9 };
static int rb_fd_peer[4096]; /* sink peer fd+1, 0=none */
static unsigned char rb_fd_kind[4096];
static int rb_ashmem_watch_left = 100;  /* diag: cap ashmem watch logs */
/* libcutils __ashmem_open() fstat()s the fresh fd and requires a char
 * device with nonzero rdev, else it synthesizes ENOTTY and never
 * issues an ioctl (8.0 diag8new2: 700 opens hit our handler, 0 ioctls,
 * 2075 create_region failures).  Our /dev/ashmem is a memfd (S_IFREG);
 * present the char-device fiction in every stat flavor.  The rdev must
 * be identical across all ashmem fds (__ashmem_is_ashmem compares). */
#define RB_ASHMEM_RDEV_MAJOR 10
#define RB_ASHMEM_RDEV_MINOR 59
static void rb_ashmem_stat_force(struct stat *st)
{
    st->st_mode = (st->st_mode & ~S_IFMT) | S_IFCHR;
    st->st_rdev = ((dev_t)RB_ASHMEM_RDEV_MAJOR << 20) | RB_ASHMEM_RDEV_MINOR;
}
static void rb_ashmem_stat_fix(int fd, struct stat *st)
{
    if (fd >= 0 && fd < 4096 && rb_fd_kind[fd] == FD_ASHMEM)
        rb_ashmem_stat_force(st);
}
static int rb_fd_from_proc_fd_path(const char *ag)
{
    const char *s;
    char *e;
    long v;
    if (!ag || strncmp(ag, "/proc/self/fd/", 14)) return -1;
    s = ag + 14;
    v = strtol(s, &e, 10);
    if (e == s || *e) return -1;
    return (int)v;
}
/* /proc/self/attr/<name> write sinks: which attribute a memfd opened for
 * writing must be committed to on close (see rb_attr_apply). */
static unsigned char rb_fd_attr[4096];

/* Guest-world state for trapped syscalls (see handler): the host app uid
 * (files in the tree belong to it; the guest must see its own ids),
 * the abstract-socket namespace prefix (GUEST_ABSTRACT), the SELinux
 * context view, and the single property-area / exec-context files. */
static uid_t rb_real_uid;
static char rb_abstract_prefix[64];
static char rb_ctx[128] = "u:r:init:s0";
/* SELinux process attributes other than current (see the /proc attr
 * handling in the trap code).  Empty string = not set (kernel reads
 * back 0 bytes for exec/fscreate/keycreate/sockcreate then). */
static char rb_attr_exec[128];
static char rb_attr_fscreate[128];
static char rb_attr_keycreate[128];
static char rb_attr_sockcreate[128];
static char rb_props_host[PATH_MAX_RB];
static char rb_execctx_host[PATH_MAX_RB];
static char rb_rndbits_host[PATH_MAX_RB];
static char rb_rndcompat_host[PATH_MAX_RB];
static char rb_socks_dir[PATH_MAX_RB];

/* Defined further below, before their first callers. */
static void rb_cmdline_put(void);
static int rb_ids_get(int pid, uid_t *u, gid_t *g);


/* Guest init (Oreo second stage) dup2s /dev/null over 0/1/2 early
 * in main; rb_log on fd 2 would go silent exactly when it matters
 * (Build 29 exit(1) left no trace).  main() dups stderr to a high
 * fd before entering the guest and every rbself log write goes
 * there; guest close/dup2 onto that fd is refused in the trap
 * handler.  Forked guest services inherit it, so their traps log
 * to the same init.out. */
static int rb_log_fd = 2;

static long host_svc(long nr, long a1, long a2, long a3, long a4, long a5, long a6);

/* Handler-context logging must never issue a libc write: write is
 * a trapped nr, and a libc vdprintf/dprintf from inside the SIGSYS
 * handler is exactly the nested-entry shape that killed 8.0 init
 * (diag 20261227-2032, nested nr=64).  Format into a stack buffer
 * (vsnprintf issues no syscall) and emit via the raw host svc,
 * whose pc is host code and passes the filter. */
static void rb_log(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    int n;
    if (!rb_debug_on) return;
    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(buf) - 2) n = (int)sizeof(buf) - 2;
    buf[n++] = '\n';
    host_svc(__NR_write, rb_log_fd, (long)buf, n, 0, 0, 0);
}

/* Raw host syscall (executes for real: PCs making this call are never
 * inside the guest range, so the BPF filter lets it through).  noinline
 * is load-bearing: the filter's host-pc pass must see this one svc
 * site; an inlined copy at a new call site (rb_chain_log, diag8new11)
 * traps SIGSYS from inside the handler and the nested passthrough
 * recurses on its own HOST_CALL — 97k nested-entry lines and a wedged
 * logd. */
static __attribute__((noinline)) long host_svc(long nr, long a1, long a2, long a3, long a4, long a5, long a6)
{
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a1;
    register long x1 __asm__("x1") = a2;
    register long x2 __asm__("x2") = a3;
    register long x3 __asm__("x3") = a4;
    register long x4 __asm__("x4") = a5;
    register long x5 __asm__("x5") = a6;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
    return x0;
}

#define HOST_CALL(nr, ...) host_svc(nr, ##__VA_ARGS__)

/* /proc/self/maps line scan via raw host syscalls only.  The old
 * fopen/fgets/fclose form issued libc openat/read/close from
 * inside the SIGSYS handler -- trapped nrs all -- and only the
 * filter's host-pc exemption kept it from nesting.  Handler code
 * must not depend on that exemption (diag 20261227-2032).
 * cb returns nonzero to stop; that value is returned.  -1 on
 * open failure, 0 when the scan ran to EOF. */
typedef int (*rb_maps_cb)(char *line, void *ctx);
static int rb_maps_each(rb_maps_cb cb, void *ctx)
{
    long fd = HOST_CALL(__NR_openat, AT_FDCWD, (long)"/proc/self/maps",
                        O_RDONLY, 0, 0, 0);
    char chunk[4096], line[1024];
    int llen = 0, rc = 0;
    long n, i;
    if (fd < 0) return -1;
    while ((n = HOST_CALL(__NR_read, fd, (long)chunk,
                          (long)sizeof(chunk), 0, 0, 0)) > 0) {
        for (i = 0; i < n; i++) {
            char c = chunk[i];
            if (c == '\n' || llen >= (int)sizeof(line) - 1) {
                line[llen] = 0;
                rc = cb(line, ctx);
                llen = 0;
                if (rc) goto out;
                if (c != '\n' && llen < (int)sizeof(line) - 1)
                    line[llen++] = c;
            } else {
                line[llen++] = c;
            }
        }
    }
    if (llen > 0) {
        line[llen] = 0;
        rc = cb(line, ctx);
    }
out:
    HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
    return rc;
}

/* Host main-thread TPIDR_EL0, saved at startup.  The SIGSYS handler
 * runs host libc code on guest threads whose TPIDR_EL0 is the
 * guest's; swapping in this value (and restoring the guest's on the
 * way out) keeps host TLS (errno, malloc arenas) intact. */
static uintptr_t rb_host_tpidr;

/* Host altstack identity + SIGSYS trampoline breadcrumb.  The
 * breadcrumb is written by the naked trampoline before it touches
 * any stack, so rb_fault can name the delivery sp / syscall even
 * when death happens before rb_sigsys_work (trace ring empty). */
static void *rb_host_alt_sp;
static size_t rb_host_alt_size;
static long rb_host_tid;
__attribute__((used)) uintptr_t rb_entry_sp;
__attribute__((used)) uintptr_t rb_entry_info;
__attribute__((used)) uintptr_t rb_entry_uc;
__attribute__((used)) unsigned int rb_entry_syscall;

/* Last guest TPIDR_EL0 seen at a trap, for change logging: the first
 * traps of a fresh program should show 0 (kernel exec state) flipping
 * to the guest TCB once bionic sets TLS; a trap arriving with the
 * host value, or still 0 long after entry, is the smoking gun for a
 * TLS/canary abort.  Capped: many guest threads alternate TPIDRs. */
static uintptr_t rb_last_tpidr;
static int rb_last_tpidr_pid;
static int rb_tls_log_count;

/* Exec supervisor stub.  Fork-on-exec makes the new program a child
 * of the pid init/zygote recorded; if that pid exits at once, init
 * sees every service die instantly (8.0: 105x "exited with status
 * 0", critical servicemanager 4x -> panic, Build #40).  So the
 * parent stays alive as a stub mirroring the real child's lifetime
 * and death: wait for it, forward terminating signals init sends
 * to the recorded pid, then die the same way (same exit code, or
 * same signal).  Runs after sigreturn on a fresh stack with host
 * TLS -- never inside the SIGSYS handler, whose handler-stack lock
 * and altstack must be released first. */
static volatile int rb_sup_child;
static int rb_fake_pdeathsig; /* guest-visible PDEATHSIG; host one is the supervisor SIGKILL */
static void rb_sup_forward(int sig)
{
    if (rb_sup_child > 0)
        HOST_CALL(129 /* kill */, rb_sup_child, sig, 0, 0, 0, 0);
}
static void __attribute__((used, noreturn)) rb_exec_supervise(long child)
{
    static const int fwd[] = { SIGHUP, SIGINT, SIGQUIT, SIGUSR1,
                               SIGUSR2, SIGPIPE, SIGALRM, SIGTERM };
    rb_sup_child = (int)child;
    for (unsigned i = 0; i < sizeof(fwd) / sizeof(fwd[0]); i++) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = rb_sup_forward;
        sigemptyset(&sa.sa_mask);
        sigaction(fwd[i], &sa, NULL);
    }
    for (;;) {
        int status = 0;
        /* __WALL: also wait clone() children whose exit signal is
         * not SIGCHLD.  The fork-on-exec clone below now passes
         * SIGCHLD properly, but a plain wait4 on a flags=0 clone
         * child returns ECHILD while the child is still alive
         * (Build #43/#44: 105x status 70, services restarted 4x,
         * critical panic) -- __WALL makes that shape waitable
         * regardless, so this can never be the death again. */
        long w = HOST_CALL(260 /* wait4 */, child, (long)&status,
                           0x40000000 /* __WALL */, 0, 0, 0);
        if (w == child) {
            if ((status & 0x7f) == 0) {
                rb_log("exec supervisor: child %ld exited %d; stub exits same",
                       child, (status >> 8) & 0xff);
                HOST_CALL(__NR_exit_group, (status >> 8) & 0xff, 0, 0, 0, 0, 0);
            }
            int sig = status & 0x7f;
            rb_log("exec supervisor: child %ld killed by signal %d; stub re-raises",
                   child, sig);
            struct sigaction sa;
            memset(&sa, 0, sizeof(sa));
            sa.sa_handler = SIG_DFL;
            sigemptyset(&sa.sa_mask);
            sigaction(sig, &sa, NULL);
            sigset_t set;
            sigemptyset(&set);
            sigaddset(&set, sig);
            sigprocmask(SIG_UNBLOCK, &set, NULL);
            /* Raw getpid: libc getpid reads the pid cached in host
             * TLS, which is still init's (see execve fork below) --
             * kill(getpid()) would signal init, not this stub. */
            long self_pid = HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0);
            HOST_CALL(129 /* kill */, self_pid, sig, 0, 0, 0, 0);
            HOST_CALL(__NR_exit_group, 128 + sig, 0, 0, 0, 0, 0);
        }
        if (w != -EINTR) {
            /* ECHILD with a live child must not kill the stub:
             * init would restart the service while the real
             * program runs on as an orphan (the #43/#44 shape).
             * Probe: still alive -> poll until it really dies,
             * mirroring its lifetime even if its exit status is
             * unknowable; gone -> exit 70 as before. */
            long alive = HOST_CALL(129 /* kill */, child, 0, 0, 0, 0, 0);
            rb_log("exec supervisor: wait4 child %ld -> %ld, kill(child,0)=%ld%s",
                   child, w, alive,
                   alive == 0 ? "; child alive, polling" : "; stub exits 70");
            if (alive != 0)
                HOST_CALL(__NR_exit_group, 70, 0, 0, 0, 0, 0);
            while (HOST_CALL(129 /* kill */, child, 0, 0, 0, 0, 0) == 0) {
                struct timespec ts = { 0, 200 * 1000 * 1000 };
                HOST_CALL(101 /* nanosleep */, (long)&ts, 0, 0, 0, 0, 0);
            }
            rb_log("exec supervisor: child %ld gone after ECHILD poll; stub exits 0",
                   child);
            HOST_CALL(__NR_exit_group, 0, 0, 0, 0, 0, 0);
        }
    }
}

static const char *rb_tpidr_class(uintptr_t t)
{
    if (!t) return "zero";
    if (t == rb_host_tpidr) return "HOST";
    if ((t >= GUEST_BASE && t < GUEST_END) ||
        (t >= RB_EXEC_LO && t < RB_EXEC_HI)) return "guest";
    return "other";
}

uid_t rbself_uid(void) { return v_uid; }
gid_t rbself_gid(void) { return v_gid; }

static int rb_arena_lock;

/* End of the first mapping overlapping [hint, hint+len), or 0 if
 * none is listed.  Ground truth from /proc/self/maps, same shape
 * as rb_log_maps_range below; handler context (host TLS + private
 * handler stack), so libc is usable. */
struct rb_overlap_ctx { uintptr_t hint, end, hit; };
static int rb_overlap_cb(char *line, void *vctx)
{
    struct rb_overlap_ctx *c = vctx;
    unsigned long lo, hi;
    if (sscanf(line, "%lx-%lx", &lo, &hi) != 2) return 0;
    if (hi <= c->hint) return 0;
    if (lo >= c->end) return 2;
    c->hit = (uintptr_t)hi;
    return 1;
}
static uintptr_t rb_maps_overlap_end(uintptr_t hint, size_t len)
{
    struct rb_overlap_ctx c = { hint, hint + len, 0 };
    rb_maps_each(rb_overlap_cb, &c);
    return c.hit;
}

/* Bump-allocate [rb_arena_next, +len) in the guest arena.
 *
 * The guest asked for no exact address (NULL/low hint, or an exact
 * low address we slide into the arena), so a pre-existing mapping
 * at the bump pointer must not surface as -EEXIST: a real kernel
 * answering a NULL-hint mmap just picks another address.  The old
 * code returned the MAP_FIXED_NOREPLACE -EEXIST verbatim, and on
 * arena exhaustion it had already advanced rb_arena_next past
 * ARENA_END, poisoning every later allocation.  Here the bump
 * pointer only moves past ranges that are really mapped (the new
 * allocation, or an occupied range skipped via the maps probe:
 * explicit guest mappings inside the arena, leftovers of an
 * in-place exec reload, host mappings), never on failure, and
 * never backwards.  Holes left by munmap are still not reused —
 * that is the pre-existing bump bound (512 MiB of VA per guest
 * process image), not something this helper changes.
 * Caller strips MAP_FIXED; MAP_FIXED_NOREPLACE is added here. */
static long rb_arena_mmap_raw(size_t len, long prot, long flags,
                              int fd, long off)
{
    size_t rounded;
    long res;
    if (!len) return -EINVAL;
    rounded = (len + 0xfff) & ~(size_t)0xfff;
    if (rounded < len) return -ENOMEM;
    while (__sync_lock_test_and_set(&rb_arena_lock, 1)) { }
    for (;;) {
        uintptr_t hint = rb_arena_next;
        uintptr_t skip, next;
        if (hint < ARENA_START || hint >= ARENA_END ||
            rounded > ARENA_END - hint) {
            res = -ENOMEM;
            break;
        }
        res = HOST_CALL(__NR_mmap, (long)hint, (long)len, prot,
                        flags | MAP_FIXED_NOREPLACE, fd, off);
        if (res == (long)hint) {
            rb_arena_next = hint + rounded;
            break;
        }
        if (res != -EEXIST) break;   /* real failure: bump unmoved */
        skip = rb_maps_overlap_end(hint, rounded);
        next = skip > hint ? (skip + 0xfff) & ~(uintptr_t)0xfff
                           : hint + 0x1000;
        rb_log("arena mmap: %lx+%zu occupied, bump %lx -> %lx",
               (unsigned long)hint, rounded,
               (unsigned long)hint, (unsigned long)next);
        rb_arena_next = next;
    }
    __sync_lock_release(&rb_arena_lock);
    return res;
}

void *rbself_map_anon(size_t len)
{
    long r = rb_arena_mmap_raw(len, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    /* MAP_FAILED, not the raw -errno pointer: rb_binder's
     * target_mmap caller tests g == -1, so handing back (void *)-17
     * would be taken for a live mapping. */
    return r < 0 ? MAP_FAILED : (void *)(uintptr_t)r;
}

/* What backs [addr, addr+len) right now, for the munmap
 * bookkeeping in rb_sigsys_work: fully covered by private
 * anonymous VMAs, or not.  File-backed and shared ranges must go
 * through a real munmap (property area, linker segments, shm);
 * a hole means the guest is unmapping something already gone and
 * the kernel's own answer is the truth to return. */
enum rb_range_class {
    RB_RANGE_ANON, RB_RANGE_FILE, RB_RANGE_HOLE, RB_RANGE_UNKNOWN
};
struct rb_classify_ctx {
    uintptr_t cur, end;
    int saw;
    enum rb_range_class verdict;   /* set when cb stops the scan */
};
static int rb_classify_cb(char *line, void *vctx)
{
    struct rb_classify_ctx *c = vctx;
    unsigned long lo, hi;
    char perms[8];
    int n = 0;
    const char *path;
    if (sscanf(line, "%lx-%lx %7s %*s %*s %*s %n",
               &lo, &hi, perms, &n) != 3) return 0;
    if (hi <= c->cur) return 0;
    if (lo >= c->end) return 2;
    if (lo > c->cur) { c->verdict = RB_RANGE_HOLE; return 1; }
    path = line + n;
    while (*path == ' ') path++;
    if ((perms[3] != 'p') ||
        (path[0] && strncmp(path, "[anon", 5) != 0)) {
        c->verdict = RB_RANGE_FILE;
        return 1;
    }
    c->saw = 1;
    c->cur = (uintptr_t)hi;
    if (c->cur >= c->end) return 2;
    return 0;
}
static enum rb_range_class rb_classify_range(uintptr_t addr, size_t len)
{
    struct rb_classify_ctx c = { addr, addr + len, 0, RB_RANGE_UNKNOWN };
    int rc = rb_maps_each(rb_classify_cb, &c);
    if (rc < 0) return RB_RANGE_UNKNOWN;
    if (rc == 1) return c.verdict;
    return (c.saw && c.cur >= c.end) ? RB_RANGE_ANON : RB_RANGE_HOLE;
}

int rbself_unmap(void *addr, size_t len)
{
    long r = HOST_CALL(__NR_munmap, (long)addr, (long)len, 0, 0, 0, 0);
    return r < 0 ? -1 : 0;
}

/* ---------- path handling ---------- */

/* Textual normalisation of an absolute path.  Returns out or NULL. */
static const char *rb_norm(const char *in, char *out, size_t outsz)
{
    char tmp[PATH_MAX_RB];
    char *parts[64];
    int n = 0, i;
    char *save = NULL, *tok, *w;

    if (!in || in[0] != '/' || strlen(in) >= sizeof(tmp)) return NULL;
    snprintf(tmp, sizeof(tmp), "%s", in);
    for (tok = strtok_r(tmp, "/", &save); tok && n < 64; tok = strtok_r(NULL, "/", &save)) {
        if (!strcmp(tok, ".")) continue;
        if (!strcmp(tok, "..")) { if (n > 0) n--; continue; }
        parts[n++] = tok;
    }
    if (outsz < 2) return NULL;
    w = out;
    *w++ = '/';
    *w = '\0';
    for (i = 0; i < n; i++) {
        size_t len = strlen(parts[i]);
        if ((size_t)(w - out) + len + 2 > outsz) return NULL;
        memcpy(w, parts[i], len);
        w += len;
        *w++ = '/';
        *w = '\0';
    }
    if (w > out + 1) *--w = '\0';
    return out;
}

/* Make an absolute guest path out of `path` (absolute, or relative to
 * the guest cwd).  Returns normalized absolute guest path or NULL. */
static const char *rb_abs_guest(const char *path, char *out, size_t outsz)
{
    char joined[PATH_MAX_RB];
    if (!path || !path[0]) return NULL;
    if (path[0] == '/') {
        return rb_norm(path, out, outsz);
    }
    if (snprintf(joined, sizeof(joined), "%s/%s", rb_guest_cwd, path) >= (int)sizeof(joined))
        return NULL;
    return rb_norm(joined, out, outsz);
}

/* Follow absolute symlinks inside the tree back under the tree:
 * firmware links like /system/bin/sh -> /bin/sh must re-root at the
 * guest root instead of escaping to the host's own files.  Relative
 * links are left for the kernel.  Component walk restarts whenever
 * an absolute link is spliced in; bounded iterations. */
static void rb_resolve_links(char *hpath, size_t cap)
{
    size_t tl = strlen(rb_tree);
    int iter;
    for (iter = 0; iter < 24; iter++) {
        char tmp[PATH_MAX_RB], cur[PATH_MAX_RB], nxt[PATH_MAX_RB];
        char *p;
        bool again = false;
        if (strlen(hpath) < tl || strncmp(hpath, rb_tree, tl))
            return;
        snprintf(tmp, sizeof(tmp), "%s", hpath + tl);
        snprintf(cur, sizeof(cur), "%s", rb_tree);
        p = tmp;
        while (*p) {
            char comp[512];
            char *slash;
            size_t clen;
            struct stat st;
            while (*p == '/') p++;
            if (!*p) break;
            slash = strchr(p, '/');
            clen = slash ? (size_t)(slash - p) : strlen(p);
            if (clen >= sizeof(comp)) return;
            memcpy(comp, p, clen);
            comp[clen] = 0;
            if (snprintf(nxt, sizeof(nxt), "%s/%s", cur, comp) >= (int)sizeof(nxt))
                return;
            if (lstat(nxt, &st) == 0 && S_ISLNK(st.st_mode)) {
                char target[PATH_MAX_RB];
                ssize_t n = readlink(nxt, target, sizeof(target) - 1);
                if (n > 0) {
                    target[n] = 0;
                    if (target[0] == '/') {
                        char joined[PATH_MAX_RB], ng[PATH_MAX_RB];
                        const char *after = slash ? slash + 1 : "";
                        if (after[0])
                            snprintf(joined, sizeof(joined), "%s/%s", target, after);
                        else
                            snprintf(joined, sizeof(joined), "%s", target);
                        if (!rb_norm(joined, ng, sizeof(ng)))
                            return;
                        if (snprintf(hpath, cap, "%s%s", rb_tree, ng) >= (int)cap)
                            return;
                        again = true;
                        break;
                    }
                }
            }
            snprintf(cur, sizeof(cur), "%s", nxt);
            p = slash ? slash + 1 : p + clen;
        }
        if (!again)
            return;
    }
}

/* Host path under the tree for a guest path. */
static bool rb_under_tree(const char *guest_abs, char *out, size_t outsz)
{
    int n = snprintf(out, outsz, "%s%s", rb_tree, guest_abs);
    if (n < 0 || (size_t)n >= outsz)
        return false;
    rb_resolve_links(out, outsz);
    return true;
}

/* Convert a host path back to guest form; NULL when outside the tree. */
static const char *rb_to_guest(const char *host, char *out, size_t outsz)
{
    size_t tl = strlen(rb_tree);
    if (!strncmp(host, rb_tree, tl) && (host[tl] == '/' || host[tl] == '\0')) {
        const char *rest = host[tl] ? host + tl : "/";
        return rb_norm(rest, out, outsz);
    }
    return NULL;
}

/* ---------- ELF loading ---------- */

struct rb_loaded {
    uintptr_t entry;
    uintptr_t phdr;
    uint16_t phnum;
    uintptr_t interp_entry;
    uintptr_t interp_base;
    bool has_interp;
};

static bool rb_load_one(const char *host_path, uintptr_t bias,
                        uintptr_t *entry_out, uintptr_t *phdr_out,
                        uint16_t *phnum_out, char *interp_out, size_t interp_cap)
{
    int fd = open(host_path, O_RDONLY | O_CLOEXEC);
    Elf64_Ehdr eh;
    Elf64_Phdr *ph = NULL;
    int i;
    bool ok = false;

    *entry_out = 0;
    *phdr_out = 0;
    *phnum_out = 0;
    if (fd < 0) {
        rb_log("load %s: open failed errno=%d", host_path, errno);
        return false;
    }
    if (read(fd, &eh, sizeof(eh)) != (ssize_t)sizeof(eh) ||
        memcmp(eh.e_ident, ELFMAG, SELFMAG)) {
        rb_log("load %s: not an ELF image (errno=%d)", host_path, errno);
        goto out;
    }
    if (eh.e_ident[EI_CLASS] != ELFCLASS64) {
        /* diag8new6: 186 load failures (cameraserver, audioserver,
         * patchoat, iptables, ...) all died silently here — rbself
         * executes guest code natively on the arm64 host, so a
         * 32-bit ELF cannot run at all.  Log it: the count and the
         * class are the difference between "32-bit, give up" and a
         * loader bug. */
        rb_log("load %s: ELF class %d type %u — 32-bit guest binary, cannot run under rbself",
               host_path, eh.e_ident[EI_CLASS], eh.e_type);
        goto out;
    }
    ph = malloc(eh.e_phnum * sizeof(*ph));
    if (!ph) goto out;
    if (lseek(fd, eh.e_phoff, SEEK_SET) < 0) goto out;
    if (read(fd, ph, eh.e_phnum * sizeof(*ph)) != (ssize_t)(eh.e_phnum * sizeof(*ph))) goto out;

    /* load_bias maps the lowest PT_LOAD page to `bias`.  ET_EXEC
     * images (static /init starts at vaddr 0x400000) need AT_PHDR /
     * AT_ENTRY computed from this, not from bias directly — getting
     * AT_PHDR wrong by the min-vaddr offset makes bionic read PT_TLS
     * from unmapped memory and die before the first syscall. */
    uintptr_t min_vaddr = UINTPTR_MAX;
    for (i = 0; i < eh.e_phnum; i++) {
        if (ph[i].p_type == PT_LOAD) {
            uintptr_t v = ph[i].p_vaddr & ~0xfffULL;
            if (v < min_vaddr) min_vaddr = v;
        }
    }
    if (min_vaddr == UINTPTR_MAX) min_vaddr = 0;
    /* ET_EXEC: map at the linked vaddr (baked pointers).  ET_DYN:
     * relocate to the requested bias. */
    uintptr_t load_bias = (eh.e_type == ET_EXEC) ? 0 : bias - min_vaddr;

    /* Pass 1: map + copy every PT_LOAD.  The mapping starts at the
     * page below p_vaddr, so its length must include the in-page
     * offset: rounding p_memsz alone truncates the segment tail by
     * up to a page.  Static init's RW segment starts mid-page
     * (vaddr ...848) and its .bss tail landed in the truncated page
     * (native 8.0: FAULT addr=0x57f4d0 a few traps after entry).
     * Overlapping edge pages are handled in pass 2, not by letting a
     * later MAP_FIXED wipe an earlier segment's tail bytes: only
     * pages no earlier segment covers get a fresh anonymous map. */
    uintptr_t covered_lo = UINTPTR_MAX, covered_hi = 0;
    for (i = 0; i < eh.e_phnum; i++) {
        Elf64_Phdr *p = &ph[i];
        uintptr_t addr, end;
        if (p->p_type == PT_INTERP) {
            if (interp_out && p->p_filesz < interp_cap) {
                lseek(fd, p->p_offset, SEEK_SET);
                if (read(fd, interp_out, p->p_filesz) == (ssize_t)p->p_filesz)
                    interp_out[p->p_filesz] = '\0';
            }
            continue;
        }
        if (p->p_type == PT_TLS) {
            /* Guest TLS template: bionic's static-TLS layout reads this
             * from AT_PHDR; log it so a TLS/canary abort can be checked
             * against what the loader actually presented. */
            rb_log("load %s PT_TLS vaddr=%lx filesz=%lx memsz=%lx align=%lx",
                   host_path, (unsigned long)(load_bias + p->p_vaddr),
                   (unsigned long)p->p_filesz, (unsigned long)p->p_memsz,
                   (unsigned long)p->p_align);
            continue;
        }
        if (p->p_type != PT_LOAD) continue;
        addr = load_bias + (p->p_vaddr & ~0xfffULL);
        end = load_bias + ((p->p_vaddr + p->p_memsz + 0xfff) & ~0xfffULL);
        if (end <= addr) continue;
        /* map only the not-yet-covered head/tail ranges */
        if (addr < covered_lo) {
            uintptr_t hi = end < covered_lo ? end : covered_lo;
            if (mmap((void *)addr, hi - addr,
                     PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
                rb_log("load %s: seg mmap %lx+%lx failed errno=%d",
                       host_path, (unsigned long)addr,
                       (unsigned long)(hi - addr), errno);
                goto out;
            }
        }
        if (end > covered_hi) {
            uintptr_t lo = addr > covered_hi ? addr : covered_hi;
            if (mmap((void *)lo, end - lo,
                     PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
                rb_log("load %s: seg mmap %lx+%lx failed errno=%d",
                       host_path, (unsigned long)lo,
                       (unsigned long)(end - lo), errno);
                goto out;
            }
        }
        if (addr < covered_lo) covered_lo = addr;
        if (end > covered_hi) covered_hi = end;
        if (p->p_filesz) {
            uintptr_t done = 0;
            lseek(fd, p->p_offset, SEEK_SET);
            while (done < p->p_filesz) {
                ssize_t n = read(fd, (void *)(load_bias + p->p_vaddr + done),
                                 p->p_filesz - done);
                if (n <= 0) goto out;
                done += (uintptr_t)n;
            }
        }
        /* AT_PHDR is where the phdrs actually landed in memory: the
         * segment containing e_phoff, at its vaddr — not load_bias +
         * e_phoff (for ET_EXEC that is 0x40, unmapped). */
        if (eh.e_phoff >= p->p_offset &&
            eh.e_phoff < p->p_offset + p->p_filesz) {
            *phdr_out = load_bias + p->p_vaddr + (eh.e_phoff - p->p_offset);
            *phnum_out = eh.e_phnum;
        }
        rb_log("load %s seg vaddr=%lx memsz=%lx flags=%x",
               host_path, (unsigned long)(load_bias + p->p_vaddr),
               (unsigned long)p->p_memsz, p->p_flags);
    }
    /* Pass 2: W^X-ish tightening.  A page shared by two segments gets
     * the union of their protections. */
    {
        uintptr_t page;
        for (page = covered_lo; page < covered_hi; page += 0x1000) {
            int prot = 0;
            for (i = 0; i < eh.e_phnum; i++) {
                Elf64_Phdr *p = &ph[i];
                uintptr_t lo, hi;
                if (p->p_type != PT_LOAD) continue;
                lo = load_bias + (p->p_vaddr & ~0xfffULL);
                hi = load_bias + ((p->p_vaddr + p->p_memsz + 0xfff) & ~0xfffULL);
                if (page < lo || page >= hi) continue;
                if (p->p_flags & PF_R) prot |= PROT_READ;
                if (p->p_flags & PF_W) prot |= PROT_WRITE;
                if (p->p_flags & PF_X) prot |= PROT_EXEC;
            }
            mprotect((void *)page, 0x1000, prot);
        }
    }
    *entry_out = load_bias + eh.e_entry;
    if (interp_out) {   /* main image, not the interp */
        rb_img_lo = covered_lo;
        rb_img_hi = covered_hi;
    }
    rb_log("load %s type=%u entry=%lx phdr=%lx phnum=%u span=%lx-%lx",
           host_path, eh.e_type, (unsigned long)*entry_out,
           (unsigned long)*phdr_out, *phnum_out,
           (unsigned long)covered_lo, (unsigned long)covered_hi);
    ok = true;
out:
    free(ph);
    close(fd);
    return ok;
}

static bool rb_load_program(const char *host_path, struct rb_loaded *img)
{
    char interp[256] = "";
    char ipath[PATH_MAX_RB];
    uintptr_t entry = 0, phdr = 0;
    uint16_t phnum = 0;
    Elf64_Ehdr eh;
    int fd;

    memset(img, 0, sizeof(*img));
    /* Reserve the whole image span first (PROT_NONE), then map segments over it. */
    if (munmap((void *)GUEST_BASE, GUEST_SPAN) != 0 && errno != EINVAL) {
        /* not fatal: first load has nothing there */
    }
    if (mmap((void *)GUEST_BASE, GUEST_SPAN, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED)
        return false;

    fd = open(host_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    if (read(fd, &eh, sizeof(eh)) != (ssize_t)sizeof(eh)) { close(fd); return false; }
    close(fd);

    if (!rb_load_one(host_path, GUEST_BASE, &entry, &phdr, &phnum, interp, sizeof(interp)))
        return false;
    img->entry = entry;
    img->phdr = phdr;
    img->phnum = phnum;

    if (interp[0]) {
        Elf64_Ehdr ieh;
        uintptr_t ibias;
        /* interp bias: right after the main image, page aligned from its end.
         * The kernel would place it anywhere; we use a fixed slot. */
        ibias = GUEST_BASE + 0x4000000UL;   /* interp slot 64 MiB past the base */
        if (!rb_under_tree(interp, ipath, sizeof(ipath))) return false;
        if (!rb_load_one(ipath, ibias, &img->interp_entry, &phdr, &phnum, NULL, 0))
            return false;
        img->has_interp = true;
        img->interp_base = ibias;
        fd = open(ipath, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) { (void)fd; }
        (void)ieh;
    }
    rb_arena_next = ARENA_START;
    if (rb_heap_cur) {
        HOST_CALL(__NR_munmap, (long)RB_HEAP_START, (long)(RB_HEAP_END - RB_HEAP_START), 0, 0, 0, 0);
        rb_heap_cur = 0;
    }
    return true;
}

/* Guest stack: returns top-of-stack pointer. */
static uintptr_t rb_new_stack(void)
{
    uintptr_t base = rb_stack_next;
    void *p = mmap((void *)base, STACK_SIZE + 0x1000, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    if (p == MAP_FAILED) return 0;
    if (mmap((void *)(base + 0x1000), STACK_SIZE, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
        return 0;
    rb_stack_next += STACK_SIZE + 0x1000;
    return base + 0x1000 + STACK_SIZE;
}

/* Build the initial guest stack.  argv/envp are HOST-side copies of
 * the guest strings.  Returns sp (points at argc). */
static uintptr_t rb_setup_stack(uintptr_t top, const struct rb_loaded *img,
                                int argc, char **argv, char **envp, int envc,
                                const char *execfn)
{
    uintptr_t cur = top & ~15ULL;
    uintptr_t *tmp_argv = malloc((argc + 1) * sizeof(uintptr_t));
    uintptr_t *tmp_env = malloc((envc + 1) * sizeof(uintptr_t));
    uintptr_t execfn_addr, random_addr;
    uintptr_t *block, *a;
    int i;

    /* strings, top-down */
    cur -= strlen(execfn) + 1;
    memcpy((void *)cur, execfn, strlen(execfn) + 1);
    execfn_addr = cur;
    for (i = envc - 1; i >= 0; i--) {
        size_t len = strlen(envp[i]) + 1;
        cur -= len;
        memcpy((void *)cur, envp[i], len);
        tmp_env[i] = cur;
    }
    for (i = argc - 1; i >= 0; i--) {
        size_t len = strlen(argv[i]) + 1;
        cur -= len;
        memcpy((void *)cur, argv[i], len);
        tmp_argv[i] = cur;
    }
    /* AT_RANDOM: 16 bytes the kernel would have drawn from its RNG.
     * Bionic seeds __stack_chk_guard from the first 8, so these must
     * be real entropy (the old pid-derived pattern made the guest
     * canary predictable) and 8-aligned for that uintptr_t load. */
    cur = (cur - 16) & ~7ULL;
    random_addr = cur;
    {
        size_t got = 0;
        while (got < 16) {
            long n = HOST_CALL(278 /* __NR_getrandom */,
                               (long)(cur + got), (long)(16 - got), 0, 0, 0, 0);
            if (n <= 0) break;
            got += (size_t)n;
        }
        if (got < 16) {
            rb_log("auxv: getrandom short (%zu/16), padding AT_RANDOM", got);
            for (i = (int)got; i < 16; i++)
                ((unsigned char *)cur)[i] =
                    (unsigned char)(i * 31 + (int)getpid() + (int)(cur >> 4));
        }
    }
    /* rbself is itself kernel-exec'd, so its own auxv carries the
     * genuine AT_SYSINFO_EHDR (vdso), AT_PAGESZ, AT_HWCAP{,2},
     * AT_MINSIGSTKSZ and AT_CLKTCK.  Forward those verbatim and patch
     * only what describes the guest image / virtual ids — the shape
     * a native supervisor that re-execs itself per guest program
     * gets for free.  The old hand-built auxv omitted the vdso:
     * bionic then leaves __libc_globals.vdso null and every
     * clock_gettime/gettimeofday/getcpu falls back to a raw svc,
     * a state no real exec presents. */
#ifndef AT_SYSINFO_EHDR
#define AT_SYSINFO_EHDR 33
#endif
#ifndef AT_MINSIGSTKSZ
#define AT_MINSIGSTKSZ 51
#endif
    rb_log("auxv: sp-block phdr=%lx phnum=%u entry=%lx base=%lx "
           "hwcap=%lx hwcap2=%lx pagesz=%lx vdso=%lx minsigstksz=%lx "
           "clktck=%lx AT_RANDOM=%lx",
           (unsigned long)img->phdr, img->phnum,
           (unsigned long)img->entry,
           (unsigned long)(img->has_interp ? img->interp_base : 0),
           (unsigned long)getauxval(AT_HWCAP),
           (unsigned long)getauxval(26 /* AT_HWCAP2 */),
           (unsigned long)getauxval(AT_PAGESZ),
           (unsigned long)getauxval(AT_SYSINFO_EHDR),
           (unsigned long)getauxval(AT_MINSIGSTKSZ),
           (unsigned long)getauxval(AT_CLKTCK),
           (unsigned long)random_addr);

    /* contiguous block: [argc][argv..][NULL][envp..][NULL][auxv..] */
    {
        size_t nptrs = 1 + (size_t)(argc + 1) + (size_t)(envc + 1);
        size_t naux = 48;   /* 24 pairs; AUX list below uses <= 21 */
        block = (uintptr_t *)((cur - (nptrs + naux) * sizeof(uintptr_t)) & ~15ULL);
    }
    a = block;
    *a++ = (uintptr_t)argc;
    for (i = 0; i < argc; i++) *a++ = tmp_argv[i];
    *a++ = 0;
    for (i = 0; i < envc; i++) *a++ = tmp_env[i];
    *a++ = 0;
#define AUX(t, v) do { *a++ = (t); *a++ = (v); } while (0)
    AUX(AT_PHDR, img->phdr ? img->phdr : GUEST_BASE);
    AUX(AT_PHENT, sizeof(Elf64_Phdr));
    AUX(AT_PHNUM, img->phnum);
    AUX(AT_PAGESZ, getauxval(AT_PAGESZ) ? getauxval(AT_PAGESZ) : 4096);
    AUX(AT_BASE, img->has_interp ? img->interp_base : 0);
    AUX(AT_FLAGS, 0);
    AUX(AT_ENTRY, img->entry);
    AUX(AT_UID, v_uid);
    AUX(AT_EUID, v_euid);
    AUX(AT_GID, v_gid);
    AUX(AT_EGID, v_egid);
    AUX(AT_HWCAP, getauxval(AT_HWCAP));
    if (getauxval(26 /* AT_HWCAP2 */))
        AUX(26, getauxval(26));
    AUX(AT_CLKTCK, getauxval(AT_CLKTCK) ? getauxval(AT_CLKTCK) : 100);
    AUX(AT_SECURE, 0);
    AUX(AT_RANDOM, random_addr);
    AUX(AT_EXECFN, execfn_addr);
    if (getauxval(AT_SYSINFO_EHDR))
        AUX(AT_SYSINFO_EHDR, getauxval(AT_SYSINFO_EHDR));
    if (getauxval(AT_MINSIGSTKSZ))
        AUX(AT_MINSIGSTKSZ, getauxval(AT_MINSIGSTKSZ));
    AUX(AT_NULL, 0);
#undef AUX
    rb_log("auxv: sp=%lx argc=%d envc=%d sp_align=%lu aux_pairs=%ld",
           (unsigned long)block, argc, envc,
           (unsigned long)((uintptr_t)block & 15),
           (long)((a - block) - (1 + (argc + 1) + (envc + 1))) / 2);
    free(tmp_argv);
    free(tmp_env);
    return (uintptr_t)block;
}

static void rb_remember_argv(int argc, char **argv)
{
    size_t total = 1;
    int i;
    free(rb_argv);
    free(rb_guest_cmdline);
    rb_argv = calloc(argc + 1, sizeof(char *));
    for (i = 0; i < argc; i++) {
        rb_argv[i] = strdup(argv[i]);
        total += strlen(argv[i]) + 1;
    }
    rb_argc = argc;
    rb_guest_cmdline = malloc(total);
    if (rb_guest_cmdline) {
        char *w = rb_guest_cmdline;
        for (i = 0; i < argc; i++) {
            size_t len = strlen(argv[i]) + 1;
            memcpy(w, argv[i], len);
            w += len;
        }
    }
    free(rb_guest_exe);
    rb_guest_exe = strdup(argc ? argv[0] : "");
    /* Let other guest processes find this pid's cmdline under
     * /proc/<pid>/cmdline (see rb_open_pidfile below). */
    rb_cmdline_put();
}

/* ---------- fake /proc files ---------- */

static int rb_fake_fd(const char *content, size_t len)
{
    int fd = (int)HOST_CALL(__NR_memfd_create, (long)"rbself-fake", 0, 0, 0, 0, 0);
    if (fd < 0) return fd;
    HOST_CALL(__NR_write, fd, (long)content, (long)len, 0, 0, 0);
    HOST_CALL(__NR_lseek, fd, 0, SEEK_SET, 0, 0, 0);
    return fd;
}

static int rb_maps_content(char *buf, size_t cap)
{
    /* Ranges must contain what parsers look for: the exe mapping
     * contains the entry point (low exec range for static init, not
     * the window), and [stack] is the first guest stack exactly as
     * rb_new_stack mapped it — usable [STACK_START+0x1000, +STACK_SIZE)
     * above its guard page.  The old [stack] line ended one page
     * below the real top, so the initial sp fell outside it; a
     * main-thread stack-bounds parser (bionic pthread_getattr_np /
     * stack-guard setup) then finds no stack mapping at all. */
    uintptr_t lo = rb_img_lo ? rb_img_lo : GUEST_BASE;
    uintptr_t hi = rb_img_hi > lo ? rb_img_hi : lo + GUEST_SPAN;
    return snprintf(buf, cap,
        "%012lx-%012lx r-xp 00000000 00:00 0\n"
        "%012lx-%012lx rw-p 00000000 00:00 0\n"
        "%012lx-%012lx rw-p 00000000 00:00 0                            [heap]\n"
        "%012lx-%012lx rw-p 00000000 00:00 0                            [stack]\n",
        (unsigned long)lo, (unsigned long)hi,
        (unsigned long)ARENA_START, (unsigned long)ARENA_END,
        (unsigned long)RB_HEAP_START, (unsigned long)RB_HEAP_END,
        (unsigned long)(STACK_START + 0x1000),
        (unsigned long)(STACK_START + 0x1000 + STACK_SIZE));
}

static int rb_status_content(char *buf, size_t cap)
{
    const char *name = rb_guest_exe ? strrchr(rb_guest_exe, '/') : NULL;
    name = name ? name + 1 : "guest";
    return snprintf(buf, cap,
        "Name:\t%.32s\nState:\tR (running)\nPid:\t%d\nUid:\t%d\t%d\t%d\t%d\nGid:\t%d\t%d\t%d\t%d\n",
        name, (int)getpid(), v_uid, v_euid, v_uid, v_euid, v_gid, v_egid, v_sgid, v_egid);
}

/* /proc/self/stat (also task/<tid>/stat and /proc/<pid>/stat fiction):
 * bionic pthread_getattr_np on the main thread fopen()s this file and
 * __libc_fatals when it is missing -- Android 8.0 zygote64 aborted
 * right after heap init with "couldn't open /proc/self/stat" (diag
 * 20261228-8.0, repeated every respawn).  Field 28 (startstack) must
 * land inside the [stack] range rb_maps_content reports, i.e.
 * STACK_START+0x1000.  All other fields are plausible constants; the
 * sscanf in __get_main_stack_startstack skips most of them. */
static int rb_stat_content(char *buf, size_t cap, long pid, const char *name_src)
{
    char name[16];
    const char *src = name_src;
    size_t i;
    uintptr_t img_lo = rb_img_lo ? rb_img_lo : (uintptr_t)GUEST_BASE;
    uintptr_t img_hi = rb_img_hi > rb_img_lo ? rb_img_hi
                                              : img_lo + GUEST_SPAN;
    uintptr_t stack_lo = STACK_START + 0x1000;
    if (!src || !src[0]) {
        const char *b = rb_guest_exe ? strrchr(rb_guest_exe, '/') : NULL;
        src = b ? b + 1 : (rb_guest_exe ? rb_guest_exe : "guest");
    }
    for (i = 0; i < sizeof(name) - 1 && src[i]; i++)
        name[i] = (src[i] == ')' || src[i] == '(') ? '_' : src[i];
    name[i] = 0;
    if (!name[0]) { name[0] = 'g'; name[1] = 0; }
    return snprintf(buf, cap,
        "%ld (%s) R %ld %ld %ld %ld %ld "
        "%lu %lu %lu %lu %lu %lu %lu "
        "%ld %ld %ld %ld %ld %ld "
        "%lu %lu %lu %lu %lu %lu %lu %lu %lu "
        "%lu %lu %lu %lu %lu %lu %lu "
        "%ld %ld %ld %ld "
        "%lu %lu %lu %lu %lu %lu %lu %lu %lu %lu "
        "%ld\n",
        pid, name,
        1L, pid, pid, 0L, 0L,
        0UL, 0UL, 0UL, 0UL, 0UL, 0UL, 0UL,
        0L, 0L, 20L, 0L, 1L, 0L,
        0UL,
        (unsigned long)(GUEST_END - GUEST_BASE) + STACK_SIZE,
        1024UL,
        281474976710655UL,
        (unsigned long)img_lo,
        (unsigned long)img_hi,
        (unsigned long)stack_lo,
        (unsigned long)(stack_lo + STACK_SIZE - 0x1000),
        0UL,
        0UL, 0UL, 0UL, 0UL, 0UL, 0UL, 0UL,
        17L, 0L, 0L, 0L,
        0UL, 0UL, 0UL,
        (unsigned long)img_lo,
        (unsigned long)img_hi,
        (unsigned long)RB_HEAP_START,
        (unsigned long)(stack_lo + STACK_SIZE - 0x800),
        (unsigned long)(stack_lo + STACK_SIZE - 0x600),
        (unsigned long)(stack_lo + STACK_SIZE - 0x600),
        (unsigned long)(stack_lo + STACK_SIZE - 0x400),
        0L);
}


/* ---------- /proc/<pid>/cmdline for other guest processes ----------
 * Guest pid == host pid in native mode (fork-on-exec children are
 * host processes), but the host /proc/<pid>/cmdline would show the
 * librbself invocation, not the guest argv.  rb_cmdline_put records
 * each guest process's argv under <run>/cmdline/<pid> at exec time
 * (same place rb_ids_put keeps uids), and the readers below serve
 * /proc/<pid>/{cmdline,status,exe} from it. */

static void rb_cmdline_put(void)
{
    char dir[PATH_MAX_RB], path[PATH_MAX_RB];
    const char *slash;
    long fd;
    size_t total = 0;
    int i;
    if (!rb_guest_cmdline || !rb_socks_dir[0]) return;
    slash = strrchr(rb_socks_dir, '/');
    if (!slash || slash == rb_socks_dir) return;
    snprintf(dir, sizeof(dir), "%.*s/cmdline", (int)(slash - rb_socks_dir), rb_socks_dir);
    HOST_CALL(__NR_mkdirat, AT_FDCWD, (long)dir, 0755, 0, 0, 0);
    snprintf(path, sizeof(path), "%s/%ld", dir,
             (long)HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0));
    for (i = 0; i < rb_argc; i++) total += strlen(rb_argv[i]) + 1;
    fd = HOST_CALL(__NR_openat, AT_FDCWD, (long)path,
                   O_WRONLY | O_CREAT | O_TRUNC, 0644, 0, 0);
    if (fd >= 0) {
        if (total)
            HOST_CALL(__NR_write, fd, (long)rb_guest_cmdline, (long)total, 0, 0, 0);
        HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
    }
}

static bool rb_cmdline_path_for(long pid, char *out, size_t outsz)
{
    const char *slash;
    if (!rb_socks_dir[0]) return false;
    slash = strrchr(rb_socks_dir, '/');
    if (!slash || slash == rb_socks_dir) return false;
    snprintf(out, outsz, "%.*s/cmdline/%ld", (int)(slash - rb_socks_dir), rb_socks_dir, pid);
    return true;
}

enum { RB_PID_CMDLINE = 1, RB_PID_STATUS = 2, RB_PID_EXE = 3, RB_PID_STAT = 4 };

/* "/proc/<pid>/cmdline|status|exe" (numeric pid only; the /proc/self
 * forms keep their existing handling). */
static bool rb_parse_pid_file(const char *ag, long *pid_out, int *what_out)
{
    const char *s;
    char *end;
    long pid;
    int what;
    if (!ag || strncmp(ag, "/proc/", 6)) return false;
    s = ag + 6;
    if (*s < '0' || *s > '9') return false;
    pid = strtol(s, &end, 10);
    if (pid <= 0) return false;
    if (!strcmp(end, "/cmdline")) what = RB_PID_CMDLINE;
    else if (!strcmp(end, "/status")) what = RB_PID_STATUS;
    else if (!strcmp(end, "/exe")) what = RB_PID_EXE;
    else if (!strcmp(end, "/stat")) what = RB_PID_STAT;
    else return false;
    *pid_out = pid;
    *what_out = what;
    return true;
}

/* Host backing file for a /proc/<pid>/cmdline|status path (the argv
 * file doubles as the existence/size source for stat). */
static bool rb_pid_file_hostpath(const char *ag, char *out, size_t outsz)
{
    long pid;
    int what;
    if (!rb_parse_pid_file(ag, &pid, &what) || what == RB_PID_EXE) return false;
    return rb_cmdline_path_for(pid, out, outsz);
}

static long rb_read_cmdline_memfd(long pid)
{
    char path[PATH_MAX_RB];
    char buf[1024];
    long fd, out, n;
    if (!rb_cmdline_path_for(pid, path, sizeof(path))) return -1;
    fd = HOST_CALL(__NR_openat, AT_FDCWD, (long)path, O_RDONLY, 0, 0, 0);
    if (fd < 0) return -1;
    out = HOST_CALL(__NR_memfd_create, (long)"rbself-cmdline", 0, 0, 0, 0, 0);
    if (out < 0) {
        HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
        return -1;
    }
    while ((n = HOST_CALL(__NR_read, fd, (long)buf, (long)sizeof(buf), 0, 0, 0)) > 0)
        HOST_CALL(__NR_write, out, (long)buf, n, 0, 0, 0);
    HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
    HOST_CALL(__NR_lseek, out, 0, SEEK_SET, 0, 0, 0);
    return out;
}

/* Full recorded argv[0] for a pid (the guest exe path). */
static bool rb_pid_argv0_full(long pid, char *out, size_t outsz)
{
    char path[PATH_MAX_RB];
    long fd, n;
    size_t len;
    if (!rb_cmdline_path_for(pid, path, sizeof(path))) return false;
    fd = HOST_CALL(__NR_openat, AT_FDCWD, (long)path, O_RDONLY, 0, 0, 0);
    if (fd < 0) return false;
    n = HOST_CALL(__NR_read, fd, (long)out, (long)outsz - 1, 0, 0, 0);
    HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
    if (n <= 0) return false;
    len = strnlen(out, (size_t)n);
    out[len] = 0;
    return len > 0;
}


/* /proc/self/exe|thread-self/exe|<pid>/exe target (guest form).
 * Build51: readlink answered but stat fell through to tree ENOENT
 * 63x ("unable to stat /proc/self/exe"). */
static bool rb_exe_target(const char *ag, char *out, size_t outsz)
{
    long pid; int what;
    if (!ag) return false;
    if (!strcmp(ag, "/proc/self/exe") || !strcmp(ag, "/proc/thread-self/exe")) {
        if (!rb_guest_exe || !rb_guest_exe[0]) return false;
        snprintf(out, outsz, "%s", rb_guest_exe); return true;
    }
    if (rb_parse_pid_file(ag, &pid, &what) && what == RB_PID_EXE) {
        if (pid == HOST_CALL(__NR_getpid,0,0,0,0,0,0)) {
            if (!rb_guest_exe || !rb_guest_exe[0]) return false;
            snprintf(out, outsz, "%s", rb_guest_exe); return true;
        }
        return rb_pid_argv0_full(pid, out, outsz);
    }
    return false;
}

/* Dump logdw/tombstoned payload to init.out synchronously:
 * abort writes then dies; a drain thread may never run. */
static void rb_dump_payload(const char *tag, long fd, const void *buf, size_t len)
{
    char head[128]; char line[4200]; size_t i, n = len > 4096 ? 4096 : len;
    int hl = snprintf(head, sizeof(head), "[rbself %s pid=%ld fd=%ld len=%zu] ",
                      tag, HOST_CALL(__NR_getpid,0,0,0,0,0,0), fd, len);
    if (hl > 0) HOST_CALL(__NR_write, rb_log_fd, (long)head, hl, 0,0,0);
    for (i = 0; i < n; i++) {
        unsigned char c = ((const unsigned char *)buf)[i];
        line[i] = (c >= 32 && c < 127) ? (char)c : '.';
    }
    line[n] = '\n';
    HOST_CALL(__NR_write, rb_log_fd, (long)line, (long)n + 1, 0,0,0);
}
static void rb_dump_iov(const char *tag, long fd, const struct iovec *iov, int cnt)
{
    int i; for (i = 0; i < cnt; i++) if (iov[i].iov_len)
        rb_dump_payload(tag, fd, iov[i].iov_base, iov[i].iov_len);
}
static const char *rb_fd_tag_name(long fd)
{
    if (fd < 0 || fd >= 4096) return NULL;
    if (rb_fd_kind[fd] == FD_LOGDW) return "logdw";
    if (rb_fd_kind[fd] == FD_TOMBSTONED) return "tombstoned";
    return NULL;
}

static bool rb_pid_argv0(long pid, char *out, size_t outsz)
{
    char path[PATH_MAX_RB];
    char buf[PATH_MAX_RB];
    long fd, n;
    const char *base;
    size_t len;
    if (!rb_cmdline_path_for(pid, path, sizeof(path))) return false;
    fd = HOST_CALL(__NR_openat, AT_FDCWD, (long)path, O_RDONLY, 0, 0, 0);
    if (fd < 0) return false;
    n = HOST_CALL(__NR_read, fd, (long)buf, (long)sizeof(buf) - 1, 0, 0, 0);
    HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
    if (n <= 0) return false;
    buf[n] = 0;
    base = strrchr(buf, '/');
    base = base ? base + 1 : buf;
    len = strnlen(base, outsz - 1);
    memcpy(out, base, len);
    out[len] = 0;
    return len > 0;
}

static int rb_status_for_pid(long pid, char *buf, size_t cap)
{
    char name[64];
    uid_t u, g;
    if (pid == (long)getpid()) return rb_status_content(buf, cap);
    if (!rb_pid_argv0(pid, name, sizeof(name))) snprintf(name, sizeof(name), "guest");
    u = v_uid;
    g = v_gid;
    rb_ids_get((int)pid, &u, &g);
    return snprintf(buf, cap,
        "Name:\t%.32s\nState:\tR (running)\nPid:\t%ld\nUid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\n",
        name, pid, (unsigned)u, (unsigned)u, (unsigned)u, (unsigned)u,
        (unsigned)g, (unsigned)g, (unsigned)g, (unsigned)g);
}

/* ---------- SELinux process attributes (/proc/.../attr/<name>) ----------
 * libselinux reads and writes these constantly: init calls setcon /
 * setexeccon / setfscreatecon / setsockcreatecon for every service,
 * and getcon feeds is_selinux_enabled and the property-service
 * access check.  Writes land in a memfd sink tagged in rb_fd_attr
 * and are committed on close (rb_attr_apply); reads answer from the
 * per-process strings.  Paths covered: /proc/self/attr/<name>,
 * /proc/thread-self/attr/<name>, /proc/<pid>/attr/<name> and the task/ forms
 * libselinux walks through.  For another pid only current is
 * readable (we cannot see its later setcon calls — the same fiction
 * the QEMU engine uses, SENSES patch 0086). */

enum {
    RB_ATTR_NONE = 0, RB_ATTR_CURRENT = 1, RB_ATTR_EXEC = 2,
    RB_ATTR_FSCREATE = 3, RB_ATTR_KEYCREATE = 4, RB_ATTR_SOCKCREATE = 5,
    RB_ATTR_PREV = 6,
};

static bool rb_parse_proc_attr(const char *ag, bool *is_self, int *kind_out)
{
    const char *p = NULL;
    bool self = false;
    int kind = RB_ATTR_NONE;
    if (!ag) return false;
    if (!strncmp(ag, "/proc/self/attr/", 16)) {
        p = ag + 16;
        self = true;
    } else if (!strncmp(ag, "/proc/thread-self/attr/", 23)) {
        p = ag + 23;
        self = true;
    } else if (!strncmp(ag, "/proc/self/task/", 16)) {
        const char *t = strchr(ag + 16, '/');
        if (!t || strncmp(t, "/attr/", 6)) return false;
        p = t + 6;
        self = true;
    } else if (!strncmp(ag, "/proc/", 6) && ag[6] >= '0' && ag[6] <= '9') {
        char *end;
        long pid = strtol(ag + 6, &end, 10);
        if (pid <= 0) return false;
        if (!strncmp(end, "/attr/", 6)) {
            p = end + 6; /* "/attr/" is 6 chars; +7 ate the first letter
         * ("urrent") and /proc/<pid>/attr/current ENOENTed,
         * hwservicemanager could not get its own context
         * (diag 20261227-1556). */
        } else if (!strncmp(end, "/task/", 6)) {
            const char *t = strchr(end + 6, '/');
            if (!t || strncmp(t, "/attr/", 6)) return false;
            p = t + 6;
        } else {
            return false;
        }
        self = (pid == (long)getpid());
    } else {
        return false;
    }
    if (!p || !*p || strchr(p, '/')) return false;
    if (!strcmp(p, "current")) kind = RB_ATTR_CURRENT;
    else if (!strcmp(p, "exec")) kind = RB_ATTR_EXEC;
    else if (!strcmp(p, "fscreate")) kind = RB_ATTR_FSCREATE;
    else if (!strcmp(p, "keycreate")) kind = RB_ATTR_KEYCREATE;
    else if (!strcmp(p, "sockcreate")) kind = RB_ATTR_SOCKCREATE;
    else if (!strcmp(p, "prev")) kind = RB_ATTR_PREV;
    else return false;
    *is_self = self;
    *kind_out = kind;
    return true;
}

static const char *rb_attr_value(int kind)
{
    switch (kind) {
    case RB_ATTR_CURRENT:
    case RB_ATTR_PREV: return rb_ctx;
    case RB_ATTR_EXEC: return rb_attr_exec;
    case RB_ATTR_FSCREATE: return rb_attr_fscreate;
    case RB_ATTR_KEYCREATE: return rb_attr_keycreate;
    case RB_ATTR_SOCKCREATE: return rb_attr_sockcreate;
    default: return "";
    }
}

/* Commit a finished attr write: strip trailing NUL/space/newline,
 * ignore malformed contexts, empty write clears exec/fscreate/
 * keycreate/sockcreate (and is refused for current by the kernel). */
static void rb_attr_apply(int kind, const char *buf, size_t len)
{
    char tmp[128];
    char *dst = NULL;
    while (len > 0 && (buf[len - 1] == '\0' || buf[len - 1] == '\n' || buf[len - 1] == ' '))
        len--;
    if (kind == RB_ATTR_CURRENT || kind == RB_ATTR_PREV) dst = rb_ctx;
    else if (kind == RB_ATTR_EXEC) dst = rb_attr_exec;
    else if (kind == RB_ATTR_FSCREATE) dst = rb_attr_fscreate;
    else if (kind == RB_ATTR_KEYCREATE) dst = rb_attr_keycreate;
    else if (kind == RB_ATTR_SOCKCREATE) dst = rb_attr_sockcreate;
    if (!dst || kind == RB_ATTR_PREV) return;
    if (len == 0) {
        if (kind != RB_ATTR_CURRENT) dst[0] = 0;
        return;
    }
    if (len >= sizeof(tmp)) len = sizeof(tmp) - 1;
    memcpy(tmp, buf, len);
    tmp[len] = 0;
    if (!strchr(tmp, ':')) return;    /* not context-shaped: keep old */
    snprintf(dst, 128, "%s", tmp);
}

/* Early-init fake files: native mode has no fwinit synthesising
 * /proc, /sys/fs/selinux or /dev/kmsg the way the QEMU engine does,
 * so 8.0 init's first probes (kmsg logging, cmdline, selinuxfs)
 * hit ENOENT in the tree and it aborts before mounting anything.
 * Answer those paths from here.  Returns length or -1. */
static int rb_fake_content(const char *ag, char *buf, size_t cap)
{
    const char *c = NULL;
    bool attr_self;
    int attr_kind;
    if (rb_parse_proc_attr(ag, &attr_self, &attr_kind)) {
        const char *v = rb_attr_value(attr_kind);
        int n;
        if (!attr_self && attr_kind != RB_ATTR_CURRENT && attr_kind != RB_ATTR_PREV)
            v = "";
        n = snprintf(buf, cap, "%s", v);
        return v[0] ? n + 1 : n;    /* kernel attr reads carry a NUL */
    }
    if (!strcmp(ag, "/dev/kmsg") || !strcmp(ag, "/dev/console"))
        c = "";
    else if (!strcmp(ag, "/proc/cmdline")) {
        const char *cl = getenv("GUEST_CMDLINE");
        return snprintf(buf, cap, "%s\n", cl ? cl :
            "androidboot.hardware=retrobox androidboot.console=null "
            "androidboot.serialno=retrobox androidboot.mode=normal "
            "androidboot.baseband=retrobox androidboot.bootloader=retrobox "
            "androidboot.revision=0 androidboot.bootdevice=retrobox "
            "androidboot.verifiedbootstate=orange");
    } else if (!strcmp(ag, "/proc/device-tree/firmware/android/compatible")) {
        /* 8.0 init process_kernel_dt 先讀這支確認是 android DT，
         * ENOENT 時整段跳過（Build #32 日誌 -2 後直接 cmdline）。
         * DT compatible 是 NUL 分隔字串表，內容帶尾 NUL，長度
         * 含 NUL 回報，snprintf 形狀會截掉。cap 小（is_fake
         * 探測用 8）時只複製 cap 字節、長度照實回。 */
        static const char compat[] = "android,firmware";
        size_t n = sizeof(compat); /* 含尾 NUL */
        if (cap) memcpy(buf, compat, cap < n ? cap : n);
        return (int)n;
    } else if (!strcmp(ag, "/proc/filesystems"))
        c = "nodev\tproc\nnodev\tsysfs\nnodev\ttmpfs\nnodev\tdevpts\n"
            "nodev\tpipefs\nnodev\tsockfs\n\text4\n\tvfat\nnodev\tfuse\n"
            "nodev\tselinuxfs\n";
    else if (!strcmp(ag, "/proc/mounts") || !strcmp(ag, "/proc/self/mounts"))
        c = "proc /proc proc rw,relatime 0 0\n"
            "sysfs /sys sysfs rw,relatime 0 0\n"
            "selinuxfs /sys/fs/selinux selinuxfs rw,relatime 0 0\n"
            "tmpfs /dev tmpfs rw,relatime 0 0\n"
            "/dev/block/system /system ext4 ro,relatime 0 0\n"
            "/dev/block/data /data ext4 rw,relatime 0 0\n";
    else if (!strcmp(ag, "/sys/fs/selinux/enforce") ||
             !strcmp(ag, "/sys/fs/selinux/checkreqprot") ||
             !strcmp(ag, "/sys/fs/selinux/mls") ||
             !strcmp(ag, "/sys/fs/selinux/deny_unknown"))
        c = "0\n";
    else if (!strcmp(ag, "/proc/sys/kernel/kptr_restrict"))
        /* 8.0 init set_kptr_restrict: read first, panic
         * ("Security failure") if unreadable or below adequate.
         * Report 2 (adequate) so it neither writes nor panics;
         * Build #39 died here after coldboot was fixed. */
        c = "2\n";
    else if (!strcmp(ag, "/proc/sys/kernel/sysrq") ||
             !strcmp(ag, "/proc/1/oom_score_adj"))
        /* early-init write_file targets; memfd eats the write. */
        c = "0\n";
    else if (!strcmp(ag, "/proc/sys/vm/overcommit_memory"))
        /* Android init writes 1 (always overcommit) here at boot; the
         * guest has no host /proc to write to, so report the value it
         * would have set.  Writes land in the memfd and are dropped. */
        c = "1\n";
    else if (!strcmp(ag, "/proc/sys/vm/mmap_rnd_bits") ||
             !strcmp(ag, "/proc/sys/vm/mmap_rnd_compat_bits"))
        /* 7.0+ init raises these to its arch minimum and verifies by
         * reading back: a missing file or a failed write is the
         * fatal "Security failure; rebooting into recovery" path.
         * Open goes to a persistent backing file (see openat) so the
         * verify-what-you-wrote sequence sees the guest's own value;
         * stat/access land here and report the starting value. */
        c = "28\n";
    else if (!strcmp(ag, "/proc/mountinfo") || !strcmp(ag, "/proc/self/mountinfo"))
        c = "1 0 0:1 / /proc rw,relatime - proc proc rw\n"
            "2 0 0:2 / /sys rw,relatime - sysfs sysfs rw\n"
            "3 0 0:3 / /sys/fs/selinux rw,relatime - selinuxfs selinuxfs rw\n"
            "4 0 0:4 / /dev rw,relatime - tmpfs tmpfs rw\n"
            "5 0 98:0 / /system ro,relatime - ext4 /dev/block/system ro\n"
            "6 0 98:1 / /data rw,relatime - ext4 /dev/block/data rw\n";
    else if (!strcmp(ag, "/sys/fs/selinux/policyvers"))
        c = "30\n";
    else if (!strcmp(ag, "/proc/self/stat") ||
             !strcmp(ag, "/proc/thread-self/stat"))
        /* bionic pthread_getattr_np __libc_fatals without this file
         * (8.0 zygote64 boot abort); see rb_stat_content. */
        return rb_stat_content(buf, cap, (long)getpid(), NULL);
    else if (!strncmp(ag, "/sys/fs/selinux/", 16))
        c = "";
    if (!c) return -1;
    return snprintf(buf, cap, "%s", c);
}
static int rb_is_fake_path(const char *ag)
{
    char buf[8];
    return ag && rb_fake_content(ag, buf, sizeof(buf)) >= 0;
}

/* Host character devices passed through verbatim: the tree has no
 * device nodes, so guest entropy (bionic arc4random seeding, init,
 * keystore) must come from the host's own /dev/random + urandom.
 * The guest path is already the host path for these two. */
static int rb_is_host_random(const char *ag)
{
    /* Host character devices passed through verbatim.  /dev/null,
     * /dev/zero and /dev/full join the entropy nodes: the tree has
     * no device nodes, so guest opens of /dev/null hit ENOENT in
     * the tree (8.0 diag 20261227-1259, repeated openat -2) and
     * services that dup it over stdio or probe it fail for no
     * guest-visible reason.  Guest path == host path for all. */
    return ag && (!strcmp(ag, "/dev/urandom") || !strcmp(ag, "/dev/random") ||
                  !strcmp(ag, "/dev/hw_random") ||
                  !strcmp(ag, "/dev/null") || !strcmp(ag, "/dev/zero") ||
                  !strcmp(ag, "/dev/full"));
}
/* Host path for a host-random guest path (hw_random has no host node). */
static const char *rb_host_random_path(const char *ag)
{
    return !strcmp(ag, "/dev/hw_random") ? "/dev/urandom" : ag;
}

/* /dev/__properties__ and every per-context name under it map to the
 * one shared property-area file (see openat).  stat/access must
 * answer for that same file, not for a nonexistent tree path. */
static int rb_is_props_path(const char *ag)
{
    return ag && (!strcmp(ag, "/dev/__properties__") ||
                  !strncmp(ag, "/dev/__properties__/", 20));
}

/* Property-area backing shape (bionic prop_area, Android 8.0):
 * PA_SIZE file, 128-byte header {bytes_used, serial, magic, version,
 * reserved[28]}, then data_: root prop_bt (20 bytes) plus the
 * PROP_VALUE_MAX dirty-backup block, so a fresh area reports
 * bytes_used = 20 + 92 = 112, serial = 0.  The old backing was a
 * 0-byte file: a reader mmap'ing it before init's area_init ran got
 * a valid mapping over an empty file (SIGBUS on the magic check, or
 * a magic/version mismatch), and a previous boot's area survived
 * untouched because openat strips O_TRUNC.  Seed the real shape:
 * main() resets it (fresh-boot tmpfs semantics; rbself is launched
 * once per boot for /init), and ensure() only repairs a short file
 * so it never races init's own memset/header rewrite of a full-size
 * area. */
#define RB_PA_SIZE  (128 * 1024)
#define RB_PA_MAGIC 0x504f5250u
#define RB_PA_VERSION 0xfc6ed0abu
#define RB_PA_HDR   128
#define RB_PA_BYTES_USED_INIT 112

static void rb_props_log_header(const char *when, long fd)
{
    /* fstat+pread only: never lseek a guest fd, its offset is the
     * guest's state, not ours to move for a log line. */
    unsigned int hdr[4] = {0, 0, 0, 0};
    struct stat st;
    long size = HOST_CALL(__NR_fstat, fd, (long)&st, 0, 0, 0, 0) == 0
                    ? (long)st.st_size : -1;
    long n = HOST_CALL(__NR_pread64, fd, (long)hdr, sizeof(hdr), 0, 0, 0);
    rb_log("props: %s size=%ld hdr_read=%ld bytes_used=%u serial=%u "
           "magic=%08x version=%08x", when, size, n,
           hdr[0], hdr[1], hdr[2], hdr[3]);
}

static void rb_props_seed_path(const char *path, int reset)
{
    long fd;
    if (!path || !path[0]) return;
    fd = HOST_CALL(__NR_openat, AT_FDCWD, (long)path,
                   O_RDWR | O_CREAT, 0644, 0, 0);
    if (fd < 0) {
        rb_log("props: seed open failed res=%ld", fd);
        return;
    }
    long size = HOST_CALL(__NR_lseek, fd, 0, SEEK_END, 0, 0, 0);
    if (reset || size < RB_PA_SIZE) {
        unsigned char buf[RB_PA_HDR + RB_PA_BYTES_USED_INIT];
        memset(buf, 0, sizeof(buf));
        ((unsigned int *)buf)[0] = RB_PA_BYTES_USED_INIT;
        ((unsigned int *)buf)[2] = RB_PA_MAGIC;
        ((unsigned int *)buf)[3] = RB_PA_VERSION;
        /* Truncate to 0 first: ftruncate to the same size would keep
         * a previous area's trie bytes beyond the seeded header. */
        HOST_CALL(__NR_ftruncate, fd, 0, 0, 0, 0, 0);
        HOST_CALL(__NR_ftruncate, fd, RB_PA_SIZE, 0, 0, 0, 0);
        HOST_CALL(__NR_pwrite64, fd, (long)buf, sizeof(buf), 0, 0, 0);
        rb_log("props: seeded fresh area (reset=%d old_size=%ld)", reset, size);
    }
    if (reset)
        rb_props_log_header("after seed", fd);
    HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
}

/* /dev/__properties__ is a real directory (Oreo bionic is_dir()
 * splits serialized vs split contexts on it; a plain file there is
 * a state real devices never present and AreaInit fatals on it).
 * Each per-context name is its own seeded area file under it. */
static const char *rb_props_host_for(const char *ag, char *buf, size_t n)
{
    const char *name;
    if (!ag || !strcmp(ag, "/dev/__properties__")) return rb_props_host;
    name = ag + 20; /* after /dev/__properties__/ */
    if (!*name || strchr(name, '/')) return rb_props_host;
    snprintf(buf, n, "%s/%s", rb_props_host, name);
    return buf;
}

static void rb_props_ensure_path(const char *host)
{
    if (host && strcmp(host, rb_props_host)) rb_props_seed_path(host, 0);
}

/* ---------- SELinux selinuxfs transaction files ----------
 * /sys/fs/selinux/{access,context,create,relabel,member,user} are
 * write-a-query/read-the-answer transactions in the kernel
 * (simple_transaction).  A plain memfd cannot answer: the answer
 * depends on the query the guest writes after open.  Trap read/write
 * is not an option (it would serialise every guest I/O on the
 * handler stack, and block forever behind a blocking read), so each
 * transaction fd is one end of a socketpair and a small host thread
 * (untrapped: host PC) reads queries and writes computed answers on
 * the other end.  This mirrors the QEMU engine's fwinit selinuxfs
 * (SENSES patches 0084/0085): access allows everything, context
 * echoes the query, create computes the new context, user answers
 * empty (EOF).  The guest-visible fiction is "SELinux on, permissive
 * to everyone", exactly like GUEST_SELINUX=1 in QEMU mode.
 * Without it, 8.0 property_service's selinux_check_access read EOF
 * where the kernel answer belongs and services lost their exec
 * domains at the first security_compute_create. */

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0x4000
#endif

enum { RB_TXN_NONE = 0, RB_TXN_ACCESS = 1, RB_TXN_CONTEXT = 2, RB_TXN_CREATE = 3, RB_TXN_USER = 4 };

static int rb_selinux_txn_kind(const char *ag)
{
    if (!ag) return RB_TXN_NONE;
    if (!strcmp(ag, "/sys/fs/selinux/access")) return RB_TXN_ACCESS;
    if (!strcmp(ag, "/sys/fs/selinux/context")) return RB_TXN_CONTEXT;
    if (!strcmp(ag, "/sys/fs/selinux/create") ||
        !strcmp(ag, "/sys/fs/selinux/relabel") ||
        !strcmp(ag, "/sys/fs/selinux/member")) return RB_TXN_CREATE;
    if (!strcmp(ag, "/sys/fs/selinux/user")) return RB_TXN_USER;
    return RB_TXN_NONE;
}

struct rb_txn_arg { int fd; int kind; };

static void rb_ctx_parts(const char *ctx, char *u, size_t usz, char *r, size_t rsz,
                         char *t, size_t tsz, char *l, size_t lsz)
{
    const char *c1 = strchr(ctx, ':');
    const char *c2, *c3;
    if (!c1) {
        snprintf(u, usz, "%s", ctx);
        r[0] = t[0] = l[0] = 0;
        return;
    }
    c2 = strchr(c1 + 1, ':');
    if (!c2) {
        snprintf(u, usz, "%.*s", (int)(c1 - ctx), ctx);
        snprintf(r, rsz, "%s", c1 + 1);
        t[0] = l[0] = 0;
        return;
    }
    c3 = strchr(c2 + 1, ':');
    snprintf(u, usz, "%.*s", (int)(c1 - ctx), ctx);
    snprintf(r, rsz, "%.*s", (int)(c2 - (c1 + 1)), c1 + 1);
    if (c3) {
        snprintf(t, tsz, "%.*s", (int)(c3 - (c2 + 1)), c2 + 1);
        snprintf(l, lsz, "%s", c3 + 1);
    } else {
        snprintf(t, tsz, "%s", c2 + 1);
        l[0] = 0;
    }
}

/* Returns bytes to send back, 0 = close without answering. */
static int rb_txn_respond(int kind, const char *q, size_t n, char *resp, size_t cap)
{
    if (kind == RB_TXN_ACCESS) {
        static const char ans[] = "ffffffff ffffffff 0 ffffffff 1 0";
        size_t len = strlen(ans);
        if (len > cap) len = cap;
        memcpy(resp, ans, len);
        return (int)len;
    }
    if (kind == RB_TXN_USER) return 0;
    if (kind == RB_TXN_CONTEXT) {
        if (!n) return 0;
        if (n > cap) n = cap;
        memcpy(resp, q, n);
        return (int)n;
    }
    /* create / relabel / member: "<src> <tgt> <class>" */
    {
        char src[256], tgt[256], cls[32];
        char su[64], sr[64], st[64], sl[64], tu[64], tr[64], tt[96], tl[64];
        int classnum, len;
        bool is_process;
        src[0] = tgt[0] = cls[0] = 0;
        if (sscanf(q, "%255s %255s %31s", src, tgt, cls) < 1) return 0;
        rb_ctx_parts(src, su, sizeof(su), sr, sizeof(sr), st, sizeof(st), sl, sizeof(sl));
        rb_ctx_parts(tgt[0] ? tgt : src, tu, sizeof(tu), tr, sizeof(tr), tt, sizeof(tt), tl, sizeof(tl));
        classnum = atoi(cls);
        is_process = (classnum == 2) || !strcmp(cls, "process");
        if (is_process) {
            char type[96];
            size_t tl2 = strlen(tt);
            if (tl2 > 5 && !strcmp(tt + tl2 - 5, "_exec")) {
                memcpy(type, tt, tl2 - 5);
                type[tl2 - 5] = 0;
            } else if (tgt[0]) {
                snprintf(type, sizeof(type), "%s", st);
            } else {
                snprintf(type, sizeof(type), "%s", st);
            }
            len = snprintf(resp, cap, "%s:%s:%s%s%s", su, sr, type, sl[0] ? ":" : "", sl);
        } else {
            len = snprintf(resp, cap, "%s:object_r:%s%s%s", su, tt, tl[0] ? ":" : "", tl);
        }
        if (len < 0) return 0;
        if ((size_t)len >= cap) len = (int)cap - 1;
        return len + 1;    /* kernel answers with a trailing NUL */
    }
}

static void *rb_txn_thread(void *p)
{
    struct rb_txn_arg *a = (struct rb_txn_arg *)p;
    char q[2048];
    char resp[2048];
    for (;;) {
        ssize_t n = recv(a->fd, q, sizeof(q), 0);
        int rn, off;
        bool bad = false;
        if (n <= 0) break;
        rn = rb_txn_respond(a->kind, q, (size_t)n, resp, sizeof(resp));
        if (rn <= 0) break;
        for (off = 0; off < rn;) {
            ssize_t w = send(a->fd, resp + off, (size_t)(rn - off), MSG_NOSIGNAL);
            if (w <= 0) { bad = true; break; }
            off += (int)w;
        }
        if (bad) break;
    }
    close(a->fd);
    free(a);
    return NULL;
}

static long rb_open_selinux_txn(int kind)
{
    int sv[2];
    long r = HOST_CALL(__NR_socketpair, AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0,
                       (long)sv, 0, 0);
    if (r == 0) {
        struct rb_txn_arg *a = malloc(sizeof(*a));
        pthread_t th;
        if (a) {
            a->fd = sv[1];
            a->kind = kind;
            if (pthread_create(&th, NULL, rb_txn_thread, a) == 0) {
                pthread_detach(th);
                if (sv[0] >= 0 && sv[0] < 4096) rb_fd_kind[sv[0]] = FD_SOCKET;
                return sv[0];
            }
            free(a);
        }
        HOST_CALL(__NR_close, sv[0], 0, 0, 0, 0, 0);
        HOST_CALL(__NR_close, sv[1], 0, 0, 0, 0, 0);
    }
    /* Fallback when no helper thread can be spawned: a prefilled
     * memfd still answers access (the offset-after-write lands
     * inside a repeating all-allow answer); the rest read empty. */
    if (kind == RB_TXN_ACCESS) {
        char buf[4096];
        static const char pat[] = "ffffffff ffffffff 0 ffffffff 1 0 ";
        size_t pl = strlen(pat), i;
        for (i = 0; i < sizeof(buf); i++) buf[i] = pat[i % pl];
        return rb_fake_fd(buf, sizeof(buf));
    }
    return rb_fake_fd("", 0);
}

/* Open-time special paths shared by openat and openat2: proc attr
 * files, the persistent mmap_rnd_bits backing files, selinuxfs
 * transactions and /proc/<pid>/{cmdline,status}.  Sets *handled
 * when the path was answered here. */
static long rb_try_open_special(const char *ag, long flags, bool *handled)
{
    bool is_self;
    int akind;
    long pid;
    int what;
    const char *rnd = NULL;
    int tk;
    *handled = false;
    if (!ag) return 0;
    if (rb_parse_proc_attr(ag, &is_self, &akind)) {
        long acc = flags & O_ACCMODE;
        long fd;
        *handled = true;
        if (is_self && acc == O_RDONLY) {
            const char *v = rb_attr_value(akind);
            fd = v[0] ? rb_fake_fd(v, strlen(v) + 1) : rb_fake_fd("", 0);
        } else if (is_self) {
            fd = rb_fake_fd("", 0);
            if (fd >= 0 && fd < 4096) rb_fd_attr[fd] = (unsigned char)akind;
        } else if (acc == O_RDONLY && (akind == RB_ATTR_CURRENT || akind == RB_ATTR_PREV)) {
            fd = rb_fake_fd(rb_ctx, strlen(rb_ctx) + 1);
        } else {
            fd = rb_fake_fd("", 0);
            if (fd >= 0 && fd < 4096) rb_fd_attr[fd] = 7;    /* discard sink */
        }
        if (fd >= 0 && fd < 4096) rb_fd_kind[fd] = FD_NONE;
        return fd;
    }
    if (!strcmp(ag, "/proc/sys/vm/mmap_rnd_bits")) rnd = rb_rndbits_host;
    else if (!strcmp(ag, "/proc/sys/vm/mmap_rnd_compat_bits")) rnd = rb_rndcompat_host;
    if (rnd && rnd[0]) {
        long fd;
        *handled = true;
        fd = HOST_CALL(__NR_openat, AT_FDCWD, (long)rnd, flags, 0644, 0, 0);
        if (fd >= 0 && fd < 4096) rb_fd_kind[fd] = FD_NONE;
        return fd;
    }
    tk = rb_selinux_txn_kind(ag);
    if (tk) {
        *handled = true;
        return rb_open_selinux_txn(tk);
    }
    if (rb_parse_pid_file(ag, &pid, &what) && what != RB_PID_EXE) {
        long fd;
        *handled = true;
        if (what == RB_PID_CMDLINE) {
            fd = rb_read_cmdline_memfd(pid);
            if (fd >= 0 && fd < 4096) rb_fd_kind[fd] = FD_NONE;
            return fd;
        }
        if (what == RB_PID_STAT) {
            long cfd = rb_read_cmdline_memfd(pid);
            char buf[512];
            char nm[128];
            const char *b;
            int len;
            if (cfd < 0) return -ENOENT;
            HOST_CALL(__NR_close, cfd, 0, 0, 0, 0, 0);
            if (rb_pid_argv0_full(pid, nm, sizeof(nm))) {
                b = strrchr(nm, '/');
                len = rb_stat_content(buf, sizeof(buf), pid, b ? b + 1 : nm);
            } else
                len = rb_stat_content(buf, sizeof(buf), pid, NULL);
            fd = rb_fake_fd(buf, len > 0 ? (size_t)len : 0);
            if (fd >= 0 && fd < 4096) rb_fd_kind[fd] = FD_NONE;
            return fd;
        }
        fd = rb_read_cmdline_memfd(pid);
        if (fd < 0) return -ENOENT;
        HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
        {
            char buf[512];
            int len = rb_status_for_pid(pid, buf, sizeof(buf));
            fd = rb_fake_fd(buf, len > 0 ? (size_t)len : 0);
            if (fd >= 0 && fd < 4096) rb_fd_kind[fd] = FD_NONE;
            return fd;
        }
    }
    return 0;
}


/* ---------- guest VPN (native mode) ----------
 *
 * Parity with the QEMU engine (engine/rb/rb_vpn.c + radiod): /dev/tun
 * becomes a SEQPACKET connection to radiod's tun.sock, tun* iface
 * ioctls and netd's fwmark route/rule programming (4.4 forks
 * /system/bin/ip for RTM_NEWROUTE/NEWRULE, 5.0+ netd sends netlink
 * itself) are translated to radiod ctl commands, SO_MARK is absorbed
 * (host setsockopt(SO_MARK) is EPERM without CAP_NET_ADMIN, and on
 * 5.0+ fwmarkd marks every app socket through it -- an EPERM there
 * fails the app's connect), and routed connect/sendto traffic is
 * redirected to radiod's proxy ports with peer addresses restored on
 * recv/getpeername.  Everything is gated on GUEST_VPN (rb_vpn_dir):
 * unset means the old passthrough behaviour, untouched.
 *
 * Handler safety: only HOST_CALL raw syscalls and pure-computation
 * libc (snprintf/memcpy/inet_ntop/inet_pton) -- the rb_log rules.
 */

#define RB_TUN_INDEX 20        /* tunN guest ifindex (radiod agrees) */
#define RB_PROXY_FIRST 24000   /* radiod TCP/UDP proxy port ranges */
#define RB_PROXY_LAST 27999
/* RB_RT_TABLE_MAIN etc. are numeric below (avoids rtnetlink.h). */

static char rb_vpn_dir[PATH_MAX_RB];  /* GUEST_VPN; "" = VPN off */
static uint32_t rb_fd_mark[4096];
static unsigned char rb_fd_mark_set[4096];
static unsigned char rb_fd_protect[4096];  /* protect mark / non-tun bind */
static uint32_t rb_fd_nlpid[4096];
static char rb_fd_tunname[4096][16];

static void rb_fd_state_fresh(int fd)
{
    if (fd < 0 || fd >= 4096) return;
    rb_fd_mark[fd] = 0;
    rb_fd_mark_set[fd] = 0;
    rb_fd_protect[fd] = 0;
    rb_fd_nlpid[fd] = 0;
    rb_fd_tunname[fd][0] = 0;
}

static void rb_fd_state_clear(int fd)
{
    if (fd < 0 || fd >= 4096) return;
    if (rb_fd_kind[fd] == FD_NETLINK && rb_fd_peer[fd]) {
        HOST_CALL(__NR_close, rb_fd_peer[fd] - 1, 0, 0, 0, 0, 0);
        rb_fd_peer[fd] = 0;
    }
    rb_fd_state_fresh(fd);
}

static void rb_fd_state_copy(int dst, int src)
{
    if (dst < 0 || dst >= 4096 || src < 0 || src >= 4096) return;
    rb_fd_mark[dst] = rb_fd_mark[src];
    rb_fd_mark_set[dst] = rb_fd_mark_set[src];
    rb_fd_protect[dst] = rb_fd_protect[src];
    rb_fd_nlpid[dst] = rb_fd_nlpid[src];
    memcpy(rb_fd_tunname[dst], rb_fd_tunname[src],
           sizeof(rb_fd_tunname[dst]));
}

static void rb_vpn_fd_reset_all(void)
{
    memset(rb_fd_mark, 0, sizeof(rb_fd_mark));
    memset(rb_fd_mark_set, 0, sizeof(rb_fd_mark_set));
    memset(rb_fd_protect, 0, sizeof(rb_fd_protect));
    memset(rb_fd_nlpid, 0, sizeof(rb_fd_nlpid));
    memset(rb_fd_tunname, 0, sizeof(rb_fd_tunname));
}

static bool rb_tun_name(const char *n)
{
    return !strncmp(n, "tun", 3) && n[3] >= '0' && n[3] <= '9';
}

static bool rb_tun_by_index(int index, char name[16])
{
    if (index < RB_TUN_INDEX || index >= RB_TUN_INDEX + 32) return false;
    snprintf(name, 16, "tun%d", index - RB_TUN_INDEX);
    return true;
}

/* protect 的 mark 形狀：5.0+ fwmark bit17；4.4 的 PROTECT_MARK=1。 */
static bool rb_mark_is_protect(uint32_t mark)
{
    return (mark & (1u << 17)) || mark == 1;
}

static volatile int rb_vpn_spin;

static void rb_vpn_lock(void)
{
    while (__atomic_exchange_n((int *)&rb_vpn_spin, 1, __ATOMIC_ACQUIRE))
        __asm__ volatile("yield" ::: "memory");
}

static void rb_vpn_unlock(void)
{
    __atomic_store_n((int *)&rb_vpn_spin, 0, __ATOMIC_RELEASE);
}

static int rb_sock_int(int fd, int opt)
{
    int v = 0;
    socklen_t l = sizeof(v);

    if (HOST_CALL(__NR_getsockopt, fd, SOL_SOCKET, opt, (long)&v,
                  (long)&l, 0) == 0)
        return v;
    return 0;
}

/* Dial <rb_vpn_dir>/<name> (SEQPACKET); -1 on failure. */
static int rb_vpn_dial(const char *name, int nonblock, int cloexec)
{
    struct sockaddr_un sa;
    int fd;
    long r;

    if (!rb_vpn_dir[0]) return -1;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (snprintf(sa.sun_path, sizeof(sa.sun_path), "%s/%s", rb_vpn_dir, name)
        >= (int)sizeof(sa.sun_path))
        return -1;
    fd = (int)HOST_CALL(__NR_socket, AF_UNIX,
                        SOCK_SEQPACKET | (nonblock ? SOCK_NONBLOCK : 0) |
                        (cloexec ? SOCK_CLOEXEC : 0), 0, 0, 0, 0);
    if (fd < 0) return -1;
    r = HOST_CALL(__NR_connect, fd, (long)&sa, sizeof(sa), 0, 0, 0);
    if (r < 0) {
        HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
        return -1;
    }
    return fd;
}

/* poll (<=3 s total) then one read; keeps retrying on EAGAIN/EINTR. */
static long rb_vpn_wait_read(int fd, char *buf, size_t cap)
{
    long waited = 0;

    for (;;) {
        struct pollfd pfd;
        struct timespec ts;
        long pr;

        ts.tv_sec = 0;
        ts.tv_nsec = 250000000;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        pr = HOST_CALL(__NR_ppoll, (long)&pfd, 1, (long)&ts, 0, 0, 0);
        if (pr > 0) {
            long n = HOST_CALL(__NR_read, fd, (long)buf, cap - 1, 0, 0, 0);
            if (n >= 0) return n;
            if (n != -EAGAIN && n != -EINTR) return n;
        } else if (pr < 0 && pr != -EINTR) {
            return pr;
        }
        waited += 250;
        if (waited >= 3000) return -1;
    }
}

/* One ctl.sock question/answer (fresh connection, closes after). */
static bool rb_vpn_ask(char *reply, size_t cap, const char *fmt, ...)
{
    char req[256];
    va_list ap;
    int fd;
    long n;

    va_start(ap, fmt);
    vsnprintf(req, sizeof(req), fmt, ap);
    va_end(ap);
    fd = rb_vpn_dial("ctl.sock", 0, 1);
    if (fd < 0) return false;
    n = HOST_CALL(__NR_write, fd, (long)req, strlen(req), 0, 0, 0);
    if (n >= 0) {
        n = rb_vpn_wait_read(fd, reply, cap);
        if (n > 0) reply[n] = 0;
    }
    HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
    return n > 0;
}

static bool rb_vpn_up(void)
{
    char path[PATH_MAX_RB];

    if (!rb_vpn_dir[0]) return false;
    snprintf(path, sizeof(path), "%s/up", rb_vpn_dir);
    return HOST_CALL(__NR_faccessat, AT_FDCWD, (long)path, F_OK, 0, 0, 0) == 0;
}

static long rb_vpn_reply_status(bool ok, const char *reply)
{
    if (!ok || !strcmp(reply, "nodev")) return -ENODEV;
    return strcmp(reply, "err") ? 0 : -EINVAL;
}

static long rb_open_tun(long flags)
{
    int fd = rb_vpn_dial("tun.sock",
                         (flags & O_NONBLOCK) != 0,
                         (flags & O_CLOEXEC) != 0);

    if (fd < 0) return -ENOENT;
    if (fd < 4096) {
        rb_fd_state_fresh(fd);
        rb_fd_kind[fd] = FD_TUN;
    }
    return fd;
}

/* TUNSETIFF：把 IF 請求送到 radiod（在這個 fd 本體上），名字寫回。 */
static long rb_tun_setiff(int fd, void *ifr)
{
    char name[16], reply[16], req[64];
    uint16_t flags;
    long n;

    if (!ifr || fd < 0 || fd >= 4096) return -EFAULT;
    flags = *(uint16_t *)((char *)ifr + 16);
    if ((flags & 0x0f) != 1 /* IFF_TUN */) return -EINVAL;
    memcpy(name, ifr, 15);
    name[15] = 0;
    snprintf(req, sizeof(req), "IF %s %u", name[0] ? name : "-", flags);
    if (HOST_CALL(__NR_write, fd, (long)req, strlen(req), 0, 0, 0) < 0)
        return -EBUSY;
    n = rb_vpn_wait_read(fd, reply, sizeof(reply));
    if (n <= 0) return -EBUSY;
    reply[n] = 0;
    memset(ifr, 0, 16);
    if (strlen(reply) < 15)
        memcpy(ifr, reply, strlen(reply));
    else
        memcpy(ifr, reply, 15);
    snprintf(rb_fd_tunname[fd], sizeof(rb_fd_tunname[fd]), "%s", reply);
    return 0;
}

static long rb_tun_getiff(int fd, void *ifr)
{
    const char *name = "tun0";

    if (!ifr) return -EFAULT;
    if (fd >= 0 && fd < 4096 && rb_fd_tunname[fd][0])
        name = rb_fd_tunname[fd];
    memset(ifr, 0, 18);
    memcpy(ifr, name, strlen(name) < 15 ? strlen(name) : 15);
    *(uint16_t *)((char *)ifr + 16) = 1 | 0x1000;  /* IFF_TUN | IFF_NO_PI */
    return 0;
}

/* ---------------------------------------------------------- 路由導向 */

typedef struct {
    bool set;
    bool v6;
    uint16_t port;
    uint8_t addr[16];
} RbDstN;

static RbDstN rb_vpn_dsts[RB_PROXY_LAST - RB_PROXY_FIRST + 1];

static const uint8_t rb_mapped_loopback[16] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 127, 0, 0, 1
};

static bool rb_ask_via(char *reply, size_t cap, char kind, const char *ip,
                       unsigned port)
{
    static struct {
        char key[64];
        char reply[32];
        long until_ms;
    } cache[4];
    static unsigned next;
    struct timespec ts;
    long now_ms;
    char key[64];
    int i;
    bool hit = false;

    HOST_CALL(__NR_clock_gettime, CLOCK_MONOTONIC, (long)&ts, 0, 0, 0, 0);
    now_ms = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    snprintf(key, sizeof(key), "%c %s %u", kind, ip, port);
    rb_vpn_lock();
    for (i = 0; i < 4; i++) {
        if (cache[i].until_ms > now_ms && !strcmp(cache[i].key, key)) {
            snprintf(reply, cap, "%s", cache[i].reply);
            hit = true;
            break;
        }
    }
    rb_vpn_unlock();
    if (hit) return true;
    if (!rb_vpn_ask(reply, cap, "via %s", key)) return false;
    rb_vpn_lock();
    i = next++ % 4;
    snprintf(cache[i].key, sizeof(cache[i].key), "%s", key);
    snprintf(cache[i].reply, sizeof(cache[i].reply), "%s", reply);
    cache[i].until_ms = now_ms + 2000;
    rb_vpn_unlock();
    return true;
}

/* 0=direct（不變） 1=routed（addr 已改成代理埠） 2=protected <0 errno */
static int rb_vpn_route_inet(int fd, void *addr, size_t len)
{
    struct sockaddr_in *in = addr;
    struct sockaddr_in6 *in6 = addr;
    char ip[INET6_ADDRSTRLEN], reply[32];
    const uint8_t *a4 = NULL;
    int family, type, proto;
    unsigned local;
    uint16_t port;

    if (!rb_vpn_dir[0] || fd < 0 || fd >= 4096 || !addr ||
        len < sizeof(sa_family_t))
        return 0;
    family = ((struct sockaddr *)addr)->sa_family;
    if (family == AF_INET && len >= sizeof(*in)) {
        a4 = (const uint8_t *)&in->sin_addr;
        port = ntohs(in->sin_port);
    } else if (family == AF_INET6 && len >= sizeof(*in6)) {
        if (IN6_IS_ADDR_LOOPBACK(&in6->sin6_addr) ||
            IN6_IS_ADDR_UNSPECIFIED(&in6->sin6_addr))
            return 0;
        if (IN6_IS_ADDR_V4MAPPED(&in6->sin6_addr))
            a4 = in6->sin6_addr.s6_addr + 12;
        port = ntohs(in6->sin6_port);
    } else {
        return 0;
    }
    /* 本機與虛擬區網直通；protect 的 socket 直連；VPN 沒在跑也直通。 */
    if (port == 0 || (a4 && (a4[0] == 127 || !(a4[0] | a4[1] | a4[2] | a4[3]))))
        return 0;
    if (rb_fd_protect[fd]) return 2;
    if (!rb_vpn_up()) return 0;
    type = rb_sock_int(fd, SO_TYPE);
    proto = rb_sock_int(fd, SO_PROTOCOL);
    if (!((type == SOCK_STREAM && proto == IPPROTO_TCP) ||
          (type == SOCK_DGRAM && proto == IPPROTO_UDP)))
        return 0;
    if (a4)
        inet_ntop(AF_INET, a4, ip, sizeof(ip));
    else
        inet_ntop(AF_INET6, &in6->sin6_addr, ip, sizeof(ip));
    if (!rb_ask_via(reply, sizeof(reply), type == SOCK_STREAM ? 't' : 'u',
                    ip, port))
        return 0;
    if (!strcmp(reply, "unreach")) return -ENETUNREACH;
    if (sscanf(reply, "port %u", &local) != 1 ||
        local < RB_PROXY_FIRST || local > RB_PROXY_LAST)
        return 0;
    rb_vpn_lock();
    {
        RbDstN *d = &rb_vpn_dsts[local - RB_PROXY_FIRST];

        d->v6 = !a4;
        d->port = port;
        memset(d->addr, 0, 16);
        if (a4)
            memcpy(d->addr, a4, 4);
        else
            memcpy(d->addr, &in6->sin6_addr, 16);
        d->set = true;
    }
    rb_vpn_unlock();
    if (family == AF_INET) {
        in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        in->sin_port = htons(local);
    } else {
        memcpy(&in6->sin6_addr, rb_mapped_loopback, 16);
        in6->sin6_port = htons(local);
        in6->sin6_scope_id = 0;
    }
    return 1;
}

static bool rb_vpn_lookup_dst(unsigned local, RbDstN *out)
{
    bool have = false;

    rb_vpn_lock();
    if (rb_vpn_dsts[local - RB_PROXY_FIRST].set) {
        *out = rb_vpn_dsts[local - RB_PROXY_FIRST];
        have = true;
    }
    rb_vpn_unlock();
    if (have) return true;
    {
        char reply[128], ip[INET6_ADDRSTRLEN];
        unsigned port;

        if (!rb_vpn_ask(reply, sizeof(reply), "who %u", local) ||
            sscanf(reply, "%45s %u", ip, &port) != 2)
            return false;
        rb_vpn_lock();
        {
            RbDstN *d = &rb_vpn_dsts[local - RB_PROXY_FIRST];

            d->v6 = strchr(ip, ':') != NULL;
            memset(d->addr, 0, 16);
            if (inet_pton(d->v6 ? AF_INET6 : AF_INET, ip, d->addr) != 1) {
                rb_vpn_unlock();
                return false;
            }
            d->port = port;
            d->set = true;
            *out = *d;
        }
        rb_vpn_unlock();
        return true;
    }
}

static bool rb_vpn_restore_inet(void *addr, size_t len)
{
    struct sockaddr_in *in = addr;
    struct sockaddr_in6 *in6 = addr;
    int family;
    unsigned local;
    RbDstN d;

    if (!rb_vpn_dir[0] || !addr || len < sizeof(*in)) return false;
    family = ((struct sockaddr *)addr)->sa_family;
    if (family == AF_INET && ntohl(in->sin_addr.s_addr) == INADDR_LOOPBACK) {
        local = ntohs(in->sin_port);
    } else if (family == AF_INET6 && len >= sizeof(*in6) &&
               !memcmp(&in6->sin6_addr, rb_mapped_loopback, 16)) {
        local = ntohs(in6->sin6_port);
    } else {
        return false;
    }
    if (local < RB_PROXY_FIRST || local > RB_PROXY_LAST ||
        !rb_vpn_lookup_dst(local, &d))
        return false;
    if (family == AF_INET) {
        if (d.v6) return false;
        memcpy(&in->sin_addr, d.addr, 4);
        in->sin_port = htons(d.port);
    } else {
        if (d.v6) {
            memcpy(&in6->sin6_addr, d.addr, 16);
        } else {
            memcpy(&in6->sin6_addr, rb_mapped_loopback, 12);
            memcpy(in6->sin6_addr.s6_addr + 12, d.addr, 4);
        }
        in6->sin6_port = htons(d.port);
    }
    return true;
}

/* ---------------------------------------------------- tun* 介面 ioctl */

static bool rb_vpn_route_ioctl(int fd, unsigned cmd, uintptr_t arg,
                               long *res)
{
    bool add = cmd == 0x890B;      /* SIOCADDRT */
    int domain = rb_sock_int(fd, SO_DOMAIN);
    char name[16], ip[INET6_ADDRSTRLEN], reply[16];
    const uint8_t *rt;
    int prefix;

    if (!arg) return false;
    rt = (const uint8_t *)(uintptr_t)arg;
    if (domain == AF_INET6) {          /* in6_rtmsg (LP64): len@52, ifindex@76 */
        if (!rb_tun_by_index(*(const int *)(rt + 76), name)) return false;
        inet_ntop(AF_INET6, rt, ip, sizeof(ip));
        prefix = *(const uint16_t *)(rt + 52);
    } else {                           /* rtentry 兩種版位（同 rb_vpn.c） */
        static const struct { int dev, dst, mask; } layouts[] = {
            { 88, 12, 44 }, { 80, 4, 36 },
        };
        bool found = false;
        size_t i;

        for (i = 0; i < 2 && !found; i++) {
            uintptr_t dev = *(const uintptr_t *)(rt + layouts[i].dev);
            const char *s = dev ? (const char *)(uintptr_t)dev : NULL;

            if (s && rb_tun_name(s)) {
                snprintf(name, sizeof(name), "%s", s);
                inet_ntop(AF_INET, rt + layouts[i].dst, ip, sizeof(ip));
                prefix = __builtin_popcount(
                    *(const uint32_t *)(rt + layouts[i].mask));
                found = true;
            }
        }
        if (!found) return false;
    }
    *res = rb_vpn_reply_status(
        rb_vpn_ask(reply, sizeof(reply), "route %s %s %s/%d",
                   add ? "add" : "del", name, ip, prefix), reply);
    return true;
}

static bool rb_vpn_iface_ioctl(int fd, unsigned cmd, uintptr_t arg, long *res)
{
    char name[16], value[INET6_ADDRSTRLEN], addr[16], mask[16], reply[128];
    int index, mtu, prefix;
    unsigned flags;
    uint8_t *ifr;
    char *colon;

    switch (cmd) {
    case 0x890B: case 0x890C:          /* SIOCADDRT / SIOCDELRT */
        return rb_vpn_route_ioctl(fd, cmd, arg, res);
    case 0x8913: case 0x8914:          /* SIOC[GS]IFFLAGS */
    case 0x8915: case 0x8916:          /* SIOC[GS]IFADDR */
    case 0x8917: case 0x8918:          /* SIOC[GS]IFDSTADDR */
    case 0x8919: case 0x891A:          /* SIOC[GS]IFBRDADDR */
    case 0x891B: case 0x891C:          /* SIOC[GS]IFNETMASK */
    case 0x8921: case 0x8922:          /* SIOC[GS]IFMTU */
    case 0x8927:                       /* SIOCGIFHWADDR */
    case 0x8933:                       /* SIOCGIFINDEX */
    case 0x8936:                       /* SIOCDIFADDR */
        break;
    default:
        return false;
    }
    if (!arg) return false;
    ifr = (uint8_t *)(uintptr_t)arg;
    if (cmd == 0x8916 && rb_sock_int(fd, SO_DOMAIN) == AF_INET6) {
        /* in6_ifreq：addr@0、prefixlen@16、ifindex@20 */
        if (!rb_tun_by_index(*(const int *)(ifr + 20), name)) return false;
        inet_ntop(AF_INET6, ifr, value, sizeof(value));
        prefix = *(const int *)(ifr + 16);
        *res = rb_vpn_reply_status(
            rb_vpn_ask(reply, sizeof(reply), "if %s addr6 %s/%d",
                       name, value, prefix), reply);
        return true;
    }
    memcpy(name, ifr, 15);
    name[15] = 0;
    colon = strchr(name, ':');         /* tun0:1 別名 */
    if (colon) *colon = 0;
    if (!rb_tun_name(name)) return false;

    switch (cmd) {
    case 0x8914:
        *res = rb_vpn_reply_status(
            rb_vpn_ask(reply, sizeof(reply), "if %s flags %u", name,
                       *(const uint16_t *)(ifr + 16)), reply);
        break;
    case 0x8922:
        *res = rb_vpn_reply_status(
            rb_vpn_ask(reply, sizeof(reply), "if %s mtu %d", name,
                       *(const int *)(ifr + 16)), reply);
        break;
    case 0x8916: case 0x891C:
        inet_ntop(AF_INET, ifr + 20, value, sizeof(value));
        *res = rb_vpn_reply_status(
            rb_vpn_ask(reply, sizeof(reply), "if %s %s %s", name,
                       cmd == 0x8916 ? "addr" : "mask", value), reply);
        break;
    case 0x8918: case 0x891A: case 0x8936:
        *res = 0;
        break;
    default:
        if (!rb_vpn_ask(reply, sizeof(reply), "if %s get", name) ||
            sscanf(reply, "ok %d %u %d %15s %15s", &index, &flags, &mtu,
                   addr, mask) != 5) {
            *res = -ENODEV;
            break;
        }
        *res = 0;
        memset(ifr + 16, 0, 16);
        if (cmd == 0x8913) {
            *(uint16_t *)(ifr + 16) = (uint16_t)flags;
        } else if (cmd == 0x8921) {
            *(int *)(ifr + 16) = mtu;
        } else if (cmd == 0x8933) {
            *(int *)(ifr + 16) = index;
        } else if (cmd == 0x8927) {
            *(uint16_t *)(ifr + 16) = 65534;   /* ARPHRD_NONE */
        } else {
            *(uint16_t *)(ifr + 16) = AF_INET;
            if (cmd != 0x8919)   /* 點對點介面沒有廣播位址 */
                inet_pton(AF_INET, cmd == 0x891B ? mask : addr, ifr + 20);
        }
        break;
    }
    return true;
}

/* ------------------------------------------- netlink 路由翻譯
 * （engine/rb/rb_vpn.c 的 rb_vpn_netlink 移植；原則見那邊的註解。）
 */

#define RB_NL_MAX_TABLES 16
#define RB_NL_MAX_PENDING 16
#define RB_RT_TABLE_UNSPEC_N 0
#define RB_RT_TABLE_DEFAULT_N 253
#define RB_RT_TABLE_MAIN_N 254
#define RB_RT_TABLE_LOCAL_N 255

typedef struct {
    char text[96];
} RbNlActionN;

typedef struct {
    uint32_t table;
    char iface[16];
} RbNlTableN;

typedef struct {
    bool set;
    bool add;
    uint32_t table;
    int family;
    int prefix;
    int addrlen;
    uint8_t addr[16];
} RbNlPendingN;

static RbNlTableN rb_nl_tables[RB_NL_MAX_TABLES];
static unsigned rb_nl_table_next;
static RbNlPendingN rb_nl_pending[RB_NL_MAX_PENDING];
static unsigned rb_nl_pending_next;

static uint16_t rb_nl_rd16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static uint32_t rb_nl_rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

typedef struct {
    const uint8_t *dst;
    int dstlen;
    const uint8_t *addr;
    int addrlen;
    uint32_t oif;
    bool has_oif;
    uint32_t table_attr;
    bool has_table;
    uint32_t fwmark;
    bool has_fwmark;
} RbNlAttrsN;

static void rb_nl_collect(const uint8_t *a, size_t len, RbNlAttrsN *o)
{
    memset(o, 0, sizeof(*o));
    while (len >= 4) {
        uint16_t alen = rb_nl_rd16(a);
        uint16_t type = rb_nl_rd16(a + 2);
        const uint8_t *data;
        int dlen;
        size_t step;

        if (alen < 4 || alen > len) break;
        data = a + 4;
        dlen = alen - 4;
        switch (type) {
        case 1:                  /* RTA_DST／FRA_DST／IFA_ADDRESS */
            o->dst = data;
            o->dstlen = dlen;
            if (!o->addr) {
                o->addr = data;
                o->addrlen = dlen;
            }
            break;
        case 2:                  /* IFA_LOCAL */
            if (!o->addr) {
                o->addr = data;
                o->addrlen = dlen;
            }
            break;
        case 4:                  /* RTA_OIF */
            if (dlen >= 4) {
                o->oif = rb_nl_rd32(data);
                o->has_oif = true;
            }
            break;
        case 10:                 /* FRA_FWMARK */
            if (dlen >= 4) {
                o->fwmark = rb_nl_rd32(data);
                o->has_fwmark = true;
            }
            break;
        case 15:                 /* RTA_TABLE／FRA_TABLE */
            if (dlen >= 4) {
                o->table_attr = rb_nl_rd32(data);
                o->has_table = true;
            }
            break;
        default:
            break;
        }
        step = (alen + 3u) & ~3u;
        if (step >= len) break;
        a += step;
        len -= step;
    }
}

static void rb_nl_act(RbNlActionN *acts, int *n, int max, const char *fmt, ...)
{
    va_list ap;

    if (*n >= max) return;
    va_start(ap, fmt);
    vsnprintf(acts[*n].text, sizeof(acts[*n].text), fmt, ap);
    va_end(ap);
    (*n)++;
}

static void rb_nl_format_ip(char *out, size_t cap, int family,
                            const uint8_t *bytes, int len)
{
    uint8_t tmp[16] = { 0 };

    if (bytes && len > 0)
        memcpy(tmp, bytes, len < 16 ? len : 16);
    inet_ntop(family == AF_INET6 || len > 4 ? AF_INET6 : AF_INET,
              tmp, out, cap);
}

static bool rb_nl_map_get(uint32_t table, char name[16])
{
    int i;

    for (i = 0; i < RB_NL_MAX_TABLES; i++) {
        if (rb_nl_tables[i].table == table && rb_nl_tables[i].iface[0]) {
            snprintf(name, 16, "%s", rb_nl_tables[i].iface);
            return true;
        }
    }
    return false;
}

static void rb_nl_map_set(uint32_t table, const char *iface)
{
    int i;

    for (i = 0; i < RB_NL_MAX_TABLES; i++) {
        if ((rb_nl_tables[i].table == table && rb_nl_tables[i].iface[0]) ||
            !rb_nl_tables[i].iface[0]) {
            rb_nl_tables[i].table = table;
            snprintf(rb_nl_tables[i].iface,
                     sizeof(rb_nl_tables[i].iface), "%s", iface);
            return;
        }
    }
    i = rb_nl_table_next++ % RB_NL_MAX_TABLES;
    rb_nl_tables[i].table = table;
    snprintf(rb_nl_tables[i].iface, sizeof(rb_nl_tables[i].iface),
             "%s", iface);
}

static void rb_nl_map_del(uint32_t table)
{
    int i;

    for (i = 0; i < RB_NL_MAX_TABLES; i++)
        if (rb_nl_tables[i].table == table)
            rb_nl_tables[i].iface[0] = 0;
}

static void rb_nl_pending_add(uint32_t table, bool add, int family,
                              int prefix, const uint8_t *bytes, int len)
{
    RbNlPendingN *p =
        &rb_nl_pending[rb_nl_pending_next++ % RB_NL_MAX_PENDING];

    p->set = true;
    p->table = table;
    p->add = add;
    p->family = family;
    p->prefix = prefix;
    p->addrlen = len;
    memset(p->addr, 0, sizeof(p->addr));
    if (bytes && len > 0)
        memcpy(p->addr, bytes, len < 16 ? len : 16);
}

static void rb_nl_pending_flush(uint32_t table, const char *iface,
                                RbNlActionN *acts, int *n, int max)
{
    int i;

    for (i = 0; i < RB_NL_MAX_PENDING; i++) {
        RbNlPendingN *p = &rb_nl_pending[i];
        char ip[INET6_ADDRSTRLEN];

        if (!p->set || p->table != table) continue;
        rb_nl_format_ip(ip, sizeof(ip), p->family, p->addr, p->addrlen);
        rb_nl_act(acts, n, max, "route %s %s %s/%d", p->add ? "add" : "del",
                  iface, ip, p->prefix);
        p->set = false;
    }
}

static int rb_nl_translate(const uint8_t *m, size_t len, RbNlActionN *acts,
                           int max)
{
    const uint8_t *pay = m + 16;
    size_t paylen = len - 16;
    uint16_t type = rb_nl_rd16(m + 4);
    int n = 0;

    rb_vpn_lock();
    switch (type) {
    case 24:                     /* RTM_NEWROUTE */
    case 25: {                   /* RTM_DELROUTE */
        RbNlAttrsN a;
        char name[16], ip[INET6_ADDRSTRLEN];
        uint32_t table;
        bool add = type == 24, secondary;

        if (paylen < 12) break;
        table = pay[4];
        rb_nl_collect(pay + 12, paylen - 12, &a);
        if (a.has_table) table = a.table_attr;
        if (!a.has_oif || !rb_tun_by_index((int)a.oif, name)) break;
        secondary = table != RB_RT_TABLE_UNSPEC_N &&
                    table != RB_RT_TABLE_DEFAULT_N &&
                    table != RB_RT_TABLE_MAIN_N &&
                    table != RB_RT_TABLE_LOCAL_N;
        if (secondary && add) rb_nl_map_set(table, name);
        rb_nl_format_ip(ip, sizeof(ip), pay[0], a.dst, a.dstlen);
        rb_nl_act(acts, &n, max, "route %s %s %s/%d", add ? "add" : "del",
                  name, ip, pay[1]);
        if (secondary) {
            if (add)
                rb_nl_pending_flush(table, name, acts, &n, max);
            else
                rb_nl_map_del(table);
        }
        break;
    }
    case 32:                     /* RTM_NEWRULE */
    case 33: {                   /* RTM_DELRULE */
        RbNlAttrsN a;
        char ip[INET6_ADDRSTRLEN], name[16];
        uint32_t table;
        bool add = type == 32;

        if (paylen < 12 || pay[7] != 1 /* FR_ACT_TO_TBL */) break;
        table = pay[4];
        rb_nl_collect(pay + 12, paylen - 12, &a);
        if (a.has_table) table = a.table_attr;
        if (pay[1] == 0 || !a.dst) break;
        rb_nl_format_ip(ip, sizeof(ip), pay[0], a.dst, a.dstlen);
        if (table == RB_RT_TABLE_MAIN_N && !a.has_fwmark) {
            rb_nl_act(acts, &n, max, "exempt %s %s/%d", add ? "add" : "del",
                      ip, pay[1]);
        } else if (rb_nl_map_get(table, name)) {
            rb_nl_act(acts, &n, max, "route %s %s %s/%d",
                      add ? "add" : "del", name, ip, pay[1]);
        } else if (table != RB_RT_TABLE_MAIN_N) {
            rb_nl_pending_add(table, add, pay[0], pay[1], a.dst, a.dstlen);
        }
        break;
    }
    case 20:                     /* RTM_NEWADDR */
    case 21: {                   /* RTM_DELADDR */
        RbNlAttrsN a;
        char name[16], ip[INET6_ADDRSTRLEN];
        bool add = type == 20;

        if (paylen < 8 ||
            !rb_tun_by_index((int)rb_nl_rd32(pay + 4), name))
            break;
        rb_nl_collect(pay + 8, paylen - 8, &a);
        if (!a.addr) break;
        rb_nl_format_ip(ip, sizeof(ip), pay[0], a.addr, a.addrlen);
        if (pay[0] == AF_INET6) {
            rb_nl_act(acts, &n, max, "if %s %s %s/%d", name,
                      add ? "addr6" : "deladdr6", ip, pay[1]);
        } else {
            rb_nl_act(acts, &n, max, "if %s %s %s", name,
                      add ? "addr" : "deladdr", ip);
        }
        break;
    }
    default:
        break;
    }
    rb_vpn_unlock();
    return n;
}

static void rb_vpn_netlink_translate(const uint8_t *m, size_t len)
{
    RbNlActionN acts[8];
    char reply[16];
    int n, i;

    n = rb_nl_translate(m, len, acts, 8);
    for (i = 0; i < n; i++)
        rb_vpn_ask(reply, sizeof(reply), "%s", acts[i].text);
}

/* ---------------------------------------- 假 netlink 的回覆組裝
 * （engine/senses/src/guest_net.c 的 make_* 對應版：guest0 + tun0–3
 *  的 LINK dump、guest0 位址、ACK 與 DONE，讓 libnetlink 的
 *  rtnl_talk／ll_init_map 與 netd 的 NetlinkClient 都能走完。） */

static size_t rb_nl_put_attr(uint8_t *msg, size_t len, uint16_t type,
                             const void *val, size_t n)
{
    uint8_t *a = msg + ((len + 3) & ~3u);
    size_t alen = 4 + n, total = (alen + 3) & ~3u;

    *(uint16_t *)a = (uint16_t)alen;
    *(uint16_t *)(a + 2) = type;
    if (n) memcpy(a + 4, val, n);
    if (total > alen) memset(a + alen, 0, total - alen);
    return total;
}

static void rb_nl_head(uint8_t *h, uint16_t type, uint16_t flags,
                       uint32_t seq, uint32_t pid, size_t payload)
{
    memset(h, 0, 16);
    *(uint32_t *)h = (uint32_t)(16 + payload);
    *(uint16_t *)(h + 4) = type;
    *(uint16_t *)(h + 6) = flags;
    *(uint32_t *)(h + 8) = seq;
    *(uint32_t *)(h + 12) = pid;
}

static size_t rb_nl_make_link(uint8_t *buf, uint32_t seq, uint32_t pid,
                              int index, const char *name, size_t namelen,
                              uint16_t type, uint32_t flags)
{
    uint8_t *ifi;
    size_t len = 32;    /* hdr 16 + ifinfomsg 16 */

    rb_nl_head(buf, 16 /* RTM_NEWLINK */, 2 /* NLM_F_MULTI */, seq, pid, 16);
    ifi = buf + 16;
    memset(ifi, 0, 16);
    *(uint16_t *)(ifi + 2) = type;
    *(int *)(ifi + 4) = index;
    *(uint32_t *)(ifi + 8) = flags;
    *(uint32_t *)(ifi + 12) = 0xffffffffu;
    len += rb_nl_put_attr(buf, len, 3 /* IFLA_IFNAME */, name, namelen);
    return len;
}

static size_t rb_nl_make_addr(uint8_t *buf, uint32_t seq, uint32_t pid)
{
    static const uint8_t ip[4] = { 10, 0, 2, 15 };
    uint8_t *ifa;
    size_t len = 24;    /* hdr 16 + ifaddrmsg 8 */

    rb_nl_head(buf, 20 /* RTM_NEWADDR */, 2, seq, pid, 8);
    ifa = buf + 16;
    memset(ifa, 0, 8);
    ifa[0] = 2;         /* AF_INET */
    ifa[1] = 24;        /* prefixlen */
    ifa[2] = 0x80;      /* IFA_F_PERMANENT */
    *(int *)(ifa + 4) = 1;
    len += rb_nl_put_attr(buf, len, 1 /* IFA_ADDRESS */, ip, 4);
    len += rb_nl_put_attr(buf, len, 2 /* IFA_LOCAL */, ip, 4);
    len += rb_nl_put_attr(buf, len, 3 /* IFA_LABEL */, "guest0", 7);
    return len;
}

static size_t rb_nl_make_done(uint8_t *buf, uint32_t seq, uint32_t pid)
{
    rb_nl_head(buf, 3 /* NLMSG_DONE */, 2, seq, pid, 4);
    *(int *)(buf + 16) = 0;
    return 20;
}

static size_t rb_nl_make_ack(uint8_t *buf, const uint8_t *req, uint32_t pid)
{
    rb_nl_head(buf, 2 /* NLMSG_ERROR */, 0, rb_nl_rd32(req + 8), pid, 20);
    *(int *)(buf + 16) = 0;
    memcpy(buf + 20, req, 16);
    return 36;
}

/* 收下客體的 netlink 訊息：先翻譯寫入、再把回覆寫進 peer（socketpair
 * 的另一端，客體 recv 時讀得到）。一則一則處理、DGRAM 保邊界。 */
static void rb_vpn_netlink_answer(int fd, const uint8_t *msg, size_t len)
{
    int peer;
    uint32_t pid;
    size_t off = 0;

    if (fd < 0 || fd >= 4096) return;
    peer = rb_fd_peer[fd] - 1;
    if (peer < 0) return;
    pid = rb_fd_nlpid[fd];
    while (off + 16 <= len) {
        uint32_t mlen = rb_nl_rd32(msg + off);
        uint16_t type, flags;
        uint32_t seq;
        uint8_t buf[1024];
        size_t n = 0;
        int t;

        if (mlen < 16 || off + mlen > len) break;
        type = rb_nl_rd16(msg + off + 4);
        flags = rb_nl_rd16(msg + off + 6);
        seq = rb_nl_rd32(msg + off + 8);
        if (flags & 1 /* NLM_F_REQUEST */)
            rb_vpn_netlink_translate(msg + off, mlen);
        if ((flags & 0x300) == 0x300) {          /* NLM_F_DUMP */
            if (type == 18) {                    /* RTM_GETLINK */
                n += rb_nl_make_link(buf + n, seq, pid, 1, "guest0", 7,
                                     1, 0x11043);
                for (t = 0; t < 4; t++) {
                    char name[8];

                    snprintf(name, sizeof(name), "tun%d", t);
                    n += rb_nl_make_link(buf + n, seq, pid,
                                         RB_TUN_INDEX + t, name,
                                         strlen(name) + 1, 65534, 0x10051);
                }
            } else if (type == 22) {             /* RTM_GETADDR */
                n += rb_nl_make_addr(buf + n, seq, pid);
            }
            n += rb_nl_make_done(buf + n, seq, pid);
        } else {
            n = rb_nl_make_ack(buf, msg + off, pid);
        }
        HOST_CALL(__NR_sendto, peer, (long)buf, n, MSG_DONTWAIT, 0, 0);
        off += (mlen + 3) & ~3u;
    }
}

static size_t rb_gather_iov(const struct iovec *iov, int iovlen,
                            uint8_t *buf, size_t cap)
{
    size_t n = 0;
    int i;

    for (i = 0; i < iovlen && n < cap; i++) {
        size_t l = iov[i].iov_len;

        if (l > cap - n) l = cap - n;
        memcpy(buf + n, iov[i].iov_base, l);
        n += l;
    }
    return n;
}


/* ---------- syscall handler ---------- */

/* ---------- virtual file ownership ----------
 * Every file in the tree belongs to the host app uid; the guest
 * expects its own system files to belong to root.  stat results for
 * the app uid are rewritten (recorded owner from the user.rbown
 * xattr when fchown was called, else 0), and fchown only records. */
#define RB_OWN_ATTR "user.rbown"

static void rb_own_read(const unsigned int v[2], uid_t *u, gid_t *g)
{
    if (v[0] != 0xffffffffu) *u = v[0];
    if (v[1] != 0xffffffffu) *g = v[1];
}

static void rb_fix_owner(uid_t *u, gid_t *g, const char *hostpath, int fd)
{
    unsigned int v[2] = {0xffffffffu, 0xffffffffu};
    bool have = false;
    if (*u != rb_real_uid && *g != rb_real_uid)
        return;
    if (hostpath) {
        have = lgetxattr(hostpath, RB_OWN_ATTR, v, sizeof(v)) == (ssize_t)sizeof(v);
        if (!have)
            have = getxattr(hostpath, RB_OWN_ATTR, v, sizeof(v)) == (ssize_t)sizeof(v);
    } else if (fd >= 0) {
        have = fgetxattr(fd, RB_OWN_ATTR, v, sizeof(v)) == (ssize_t)sizeof(v);
    }
    if (*u == rb_real_uid) {
        uid_t nu = 0;
        gid_t ng = *g;
        if (have) rb_own_read(v, &nu, &ng);
        *u = nu;
    }
    if (*g == rb_real_uid) {
        gid_t ng = 0;
        uid_t nu = *u;
        if (have) rb_own_read(v, &nu, &ng);
        *g = ng;
    }
}

static void rb_own_set_path(const char *hostpath, int nofollow, uid_t u, gid_t g)
{
    unsigned int v[2] = {0xffffffffu, 0xffffffffu};
    uid_t cu = (uid_t)-1;
    gid_t cg = (gid_t)-1;
    ssize_t n = nofollow ? lgetxattr(hostpath, RB_OWN_ATTR, v, sizeof(v))
                         : getxattr(hostpath, RB_OWN_ATTR, v, sizeof(v));
    if (n == (ssize_t)sizeof(v))
        rb_own_read(v, &cu, &cg);
    if (u != (uid_t)-1) v[0] = (unsigned int)u;
    else if (cu != (uid_t)-1) v[0] = (unsigned int)cu;
    if (g != (gid_t)-1) v[1] = (unsigned int)g;
    else if (cg != (gid_t)-1) v[1] = (unsigned int)cg;
    if (v[0] == 0xffffffffu && v[1] == 0xffffffffu)
        return;
    if (nofollow)
        lsetxattr(hostpath, RB_OWN_ATTR, v, sizeof(v), 0);
    else
        setxattr(hostpath, RB_OWN_ATTR, v, sizeof(v), 0);
}

static void rb_own_set_fd(int fd, uid_t u, gid_t g)
{
    unsigned int v[2] = {0xffffffffu, 0xffffffffu};
    uid_t cu = (uid_t)-1;
    gid_t cg = (gid_t)-1;
    if (fgetxattr(fd, RB_OWN_ATTR, v, sizeof(v)) == (ssize_t)sizeof(v))
        rb_own_read(v, &cu, &cg);
    if (u != (uid_t)-1) v[0] = (unsigned int)u;
    else if (cu != (uid_t)-1) v[0] = (unsigned int)cu;
    if (g != (gid_t)-1) v[1] = (unsigned int)g;
    else if (cg != (gid_t)-1) v[1] = (unsigned int)cg;
    if (v[0] == 0xffffffffu && v[1] == 0xffffffffu)
        return;
    fsetxattr(fd, RB_OWN_ATTR, v, sizeof(v), 0);
}

/* After a guest writes its upcoming context to /proc/self/attr/exec,
 * the next program starts with that context (used for the
 * /proc/self/attr/current view). */
static void rb_apply_exec_ctx(void)
{
    char buf[128];
    int fd;
    long n;
    /* In-memory exec context first (written via /proc/self/attr/exec
     * and committed on close, like the kernel).  The on-disk file is
     * only a fallback for a write that bypassed the attr sink. */
    if (rb_attr_exec[0]) {
        snprintf(rb_ctx, sizeof(rb_ctx), "%s", rb_attr_exec);
    } else if ((fd = (int)HOST_CALL(__NR_openat, AT_FDCWD, (long)rb_execctx_host, O_RDONLY, 0, 0, 0)) >= 0) {
        n = HOST_CALL(__NR_read, fd, (long)buf, sizeof(buf) - 1, 0, 0, 0);
        HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
        if (n > 0) {
            while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\0' || buf[n - 1] == ' '))
                n--;
            if (n > 0) {
                buf[n] = 0;
                snprintf(rb_ctx, sizeof(rb_ctx), "%s", buf);
            }
        }
    }
    /* exec/fscrate/keycreate/sockcreate do not survive execve. */
    rb_attr_exec[0] = 0;
    rb_attr_fscreate[0] = 0;
    rb_attr_keycreate[0] = 0;
    rb_attr_sockcreate[0] = 0;
    fd = (int)HOST_CALL(__NR_openat, AT_FDCWD, (long)rb_execctx_host, O_WRONLY | O_TRUNC, 0, 0, 0);
    if (fd >= 0)
        HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
}

/* ---------- unix socket address translation ----------
 * Filesystem sockets are re-rooted under the tree (or a short run dir
 * when the tree path would overflow sun_path); abstract sockets get
 * this guest's private prefix so host services are never touched. */
#define RB_PASS (-10000L)

static long rb_unix_to_host(const void *addr, long len,
                         struct sockaddr_un *out, socklen_t *outlen)
{
    const struct sockaddr_un *sa = (const struct sockaddr_un *)addr;
    size_t pathoff = offsetof(struct sockaddr_un, sun_path);
    size_t total;
    if (!sa || len < (long)pathoff + 1)
        return RB_PASS;
    if (sa->sun_family != AF_UNIX)
        return RB_PASS;
    total = (size_t)len - pathoff;
    if (sa->sun_path[0] == '\0') {
        size_t plen = strlen(rb_abstract_prefix);
        size_t name_len = total - 1;
        if (!plen)
            return RB_PASS;
        if (1 + plen + name_len >= sizeof(out->sun_path))
            return -ENAMETOOLONG;
        out->sun_family = AF_UNIX;
        out->sun_path[0] = '\0';
        memcpy(out->sun_path + 1, rb_abstract_prefix, plen);
        memcpy(out->sun_path + 1 + plen, sa->sun_path + 1, name_len);
        *outlen = (socklen_t)(pathoff + 1 + plen + name_len);
        return 1;
    }
    if (sa->sun_path[0] != '/')
        return RB_PASS;
    {
        char gbuf[PATH_MAX_RB], gabs[PATH_MAX_RB], hbuf[PATH_MAX_RB];
        size_t glen = total;
        const char *ag;
        if (glen && sa->sun_path[total - 1] == '\0')
            glen--;
        if (glen >= sizeof(gbuf))
            return -ENAMETOOLONG;
        memcpy(gbuf, sa->sun_path, glen);
        gbuf[glen] = 0;
        ag = rb_abs_guest(gbuf, gabs, sizeof(gabs));
        if (!ag)
            return RB_PASS;
        if (!rb_under_tree(ag, hbuf, sizeof(hbuf)))
            return -ENAMETOOLONG;
        if (strlen(hbuf) >= sizeof(out->sun_path) && rb_socks_dir[0]) {
            const char *base = strrchr(ag, '/');
            base = base ? base + 1 : ag;
            if (snprintf(hbuf, sizeof(hbuf), "%s/%s.sock", rb_socks_dir, base) >= (int)sizeof(hbuf))
                return -ENAMETOOLONG;
        }
        if (strlen(hbuf) >= sizeof(out->sun_path))
            return -ENAMETOOLONG;
        /* The parent dir must exist on the host or bind() dies
         * ENOENT: guest /dev is a fresh tmpfs every boot and the
         * first stage that would mkdir /dev/socket is bypassed in
         * native mode.  prepareRuntime seeds tree/dev/socket, but
         * do not rely on it alone (Build #34: init second stage
         * reached start_property_service and died on
         * fchmodat '/dev/socket/property_service' ENOENT).
         * mkdir -p the host parent of the final socket path;
         * EEXIST at every level is the normal case. */
        {
            char parent[PATH_MAX_RB];
            char *slash;
            snprintf(parent, sizeof(parent), "%s", hbuf);
            slash = strrchr(parent, '/');
            if (slash && slash != parent) {
                char *p;
                *slash = '\0';
                for (p = parent + 1; *p; p++) {
                    if (*p == '/') {
                        *p = '\0';
                        HOST_CALL(__NR_mkdirat, AT_FDCWD, (long)parent, 0755, 0, 0, 0);
                        *p = '/';
                    }
                }
                HOST_CALL(__NR_mkdirat, AT_FDCWD, (long)parent, 0755, 0, 0, 0);
            }
        }
        out->sun_family = AF_UNIX;
        memcpy(out->sun_path, hbuf, strlen(hbuf) + 1);
        *outlen = (socklen_t)(pathoff + strlen(hbuf) + 1);
        return 1;
    }
}

/* Alternate host location of a guest /dev/socket/<name> socket when
 * the tree path overflowed sun_path and bind() was re-rooted into
 * rb_socks_dir as <name>.sock.  Path-based calls on the guest name
 * (fchmodat/unlinkat in init's create_socket) translate to the tree
 * path, where no file exists in that case, so they retry here. */
static bool rb_socket_fallback(const char *ag, char *out, size_t outsz)
{
    const char *base;
    if (!ag || !rb_socks_dir[0])
        return false;
    if (strncmp(ag, "/dev/socket/", 12) || !ag[12] || strchr(ag + 12, '/'))
        return false;
    base = ag + 12;
    return snprintf(out, outsz, "%s/%s.sock", rb_socks_dir, base) < (int)outsz;
}

/* Basenames of filesystem sockets bind() actually created for the
 * guest, in creation order.  init's create_socket chmods the socket
 * right after a successful bind; if that fchmodat still cannot find
 * the file through our path translation, the miss is our alignment,
 * not a guest error, and the basename match is the proof. */
static char rb_bound_socks[64][128];
static int rb_bound_socks_n;

static void rb_note_bound_socket(const char *host_path)
{
    const char *base = strrchr(host_path, '/');
    int i;
    base = base ? base + 1 : host_path;
    if (!base[0] || strlen(base) >= sizeof(rb_bound_socks[0]))
        return;
    for (i = 0; i < rb_bound_socks_n; i++)
        if (!strcmp(rb_bound_socks[i], base))
            return;
    if (rb_bound_socks_n < 64)
        snprintf(rb_bound_socks[rb_bound_socks_n++],
                 sizeof(rb_bound_socks[0]), "%s", base);
}

static bool rb_is_bound_socket_base(const char *base)
{
    int i;
    if (!base || !base[0])
        return false;
    for (i = 0; i < rb_bound_socks_n; i++)
        if (!strcmp(rb_bound_socks[i], base))
            return true;
    return false;
}

/* Absolute guest path for an *at-family call: absolute paths and
 * AT_FDCWD go through the guest cwd as before, but a relative path
 * with a real dirfd must resolve against that fd's directory, not
 * the cwd.  Build #35: bind created tree/dev/socket/property_service
 * yet the following fchmodat died ENOENT with neither fallback log
 * line -- the shape that fits is dirfd=<fd of /dev/socket> plus
 * raw="property_service", which cwd-joining turned into
 * /property_service (no /dev/socket/ prefix, no fallback, no log).
 * Guest fd numbers are host fd numbers here, so /proc/self/fd/<n>
 * names the real directory; map it back to guest form and join. */
static const char *rb_abs_guest_at(long dirfd, const char *path,
                                   char *out, size_t outsz)
{
    char linkpath[64], hostdir[PATH_MAX_RB], guestdir[PATH_MAX_RB];
    char joined[PATH_MAX_RB];
    const char *gd;
    ssize_t n;
    size_t hl;

    if (!path || !path[0])
        return NULL;
    if (path[0] == '/' || dirfd == AT_FDCWD)
        return rb_abs_guest(path, out, outsz);
    snprintf(linkpath, sizeof(linkpath), "/proc/self/fd/%ld", dirfd);
    n = HOST_CALL(__NR_readlinkat, AT_FDCWD, (long)linkpath,
                  (long)hostdir, sizeof(hostdir) - 1, 0, 0);
    if (n <= 0)
        return rb_abs_guest(path, out, outsz);
    hostdir[n] = 0;
    hl = strlen(hostdir);
    if (hl > 10 && !strcmp(hostdir + hl - 10, " (deleted)"))
        hostdir[hl - 10] = 0;
    gd = rb_to_guest(hostdir, guestdir, sizeof(guestdir));
    if (!gd && rb_socks_dir[0] && !strcmp(hostdir, rb_socks_dir))
        gd = "/dev/socket";
    if (!gd)
        return rb_abs_guest(path, out, outsz);
    if (snprintf(joined, sizeof(joined), "%s/%s", gd, path) >= (int)sizeof(joined))
        return NULL;
    return rb_norm(joined, out, outsz);
}

static long rb_unix_addr(long nr, long fd, const void *addr, long len,
                         struct sockaddr_un *out, socklen_t *outlen)
{
    long t = rb_unix_to_host(addr, len, out, outlen);
    if (t == 1) {
        long res = HOST_CALL(nr, fd, (long)out, (long)*outlen, 0, 0, 0);
#ifdef __NR_bind
        if (nr == __NR_bind && out->sun_path[0] == '/') {
            rb_log("bind %s -> %ld", out->sun_path, res);
            if (res == 0)
                rb_note_bound_socket(out->sun_path);
        }
#endif
        return res;
    }
    return t;   /* RB_PASS or -errno */
}

static void rb_sockaddr_to_guest(struct sockaddr_un *sa, socklen_t *lenp)
{
    size_t pathoff = offsetof(struct sockaddr_un, sun_path);
    size_t total = *lenp > pathoff ? (size_t)*lenp - pathoff : 0;
    if (!total)
        return;
    if (sa->sun_path[0] == '\0') {
        size_t plen = strlen(rb_abstract_prefix);
        size_t name_len = total - 1;
        if (plen && name_len > plen && !memcmp(sa->sun_path + 1, rb_abstract_prefix, plen)) {
            memmove(sa->sun_path + 1, sa->sun_path + 1 + plen, name_len - plen);
            *lenp = (socklen_t)(pathoff + 1 + (name_len - plen));
        }
        return;
    }
    if (sa->sun_path[0] == '/' && rb_socks_dir[0]) {
        size_t sl = strlen(rb_socks_dir);
        if (!strncmp(sa->sun_path, rb_socks_dir, sl) && sa->sun_path[sl] == '/') {
            const char *b = sa->sun_path + sl + 1;
            size_t bl = strlen(b);
            if (bl > 5 && !strcmp(b + bl - 5, ".sock")) {
                char base[128];
                if (bl - 5 < sizeof(base)) {
                    memcpy(base, b, bl - 5);
                    base[bl - 5] = 0;
                    if (snprintf(sa->sun_path, sizeof(sa->sun_path), "/dev/socket/%s", base) < (int)sizeof(sa->sun_path)) {
                        *lenp = (socklen_t)(pathoff + strlen(sa->sun_path) + 1);
                        return;
                    }
                }
            }
        }
    }
    if (sa->sun_path[0] == '/') {
        char g[PATH_MAX_RB];
        if (rb_to_guest(sa->sun_path, g, sizeof(g))) {
            size_t gl = strlen(g);
            if (pathoff + gl + 1 <= sizeof(sa->sun_path)) {
                memcpy(sa->sun_path, g, gl + 1);
                *lenp = (socklen_t)(pathoff + gl + 1);
            }
        }
    }
}

static bool rb_is_guest_pc(uintptr_t pc)
{
    return (pc >= GUEST_BASE && pc < GUEST_END) ||
           (pc >= RB_EXEC_LO && pc < RB_EXEC_HI);
}


/* ---------- capability / identity model (guest-visible fiction) ---------- */
static void rb_cap_reset(void)
{
    int i;
    for (i = 0; i < 2; i++) {
        rb_cap_eff[i] = 0xffffffffu;
        rb_cap_perm[i] = 0xffffffffu;
        rb_cap_bset[i] = 0xffffffffu;
        rb_cap_inh[i] = 0;
        rb_cap_amb[i] = 0;
    }
    rb_keepcaps = 0;
    rb_fsuid = v_euid;
    rb_fsgid = v_egid;
    v_suid = v_euid;
}

/* execve: permitted = (inheritable & bounding) | ambient, plus the
 * bounding set for root; effective = ambient (or permitted for root). */
static void rb_cap_exec(void)
{
    int i;
    for (i = 0; i < 2; i++) {
        unsigned int p = (rb_cap_inh[i] & rb_cap_bset[i]) | rb_cap_amb[i];
        if (v_euid == 0) {
            rb_cap_perm[i] = p | rb_cap_bset[i];
            rb_cap_eff[i] = rb_cap_perm[i];
        } else {
            rb_cap_perm[i] = p;
            rb_cap_eff[i] = rb_cap_amb[i];
        }
        rb_cap_amb[i] = 0;
    }
    rb_fsuid = v_euid;
    rb_fsgid = v_egid;
}

static int rb_cap_eff_has(int c) { return (int)((rb_cap_eff[c >> 5] >> (c & 31)) & 1u); }
static int rb_cap_perm_has(int c) { return (int)((rb_cap_perm[c >> 5] >> (c & 31)) & 1u); }

/* Android's rule (and the kernel's with the caps the framework grants):
 * system-range ids and holders of CAP_SETUID/SETGID may set ids freely;
 * anyone else may only name ids it already has. */
static int rb_uid_priv(void)
{
    return v_euid == 0 || v_euid < 10000 ||
           rb_cap_eff_has(RB_CAP_SETUID) || rb_cap_perm_has(RB_CAP_SETUID);
}
static int rb_gid_priv(void)
{
    return v_egid == 0 || v_egid < 10000 ||
           rb_cap_eff_has(RB_CAP_SETGID) || rb_cap_perm_has(RB_CAP_SETGID);
}

static void rb_cap_on_euid_change(uid_t old_e, uid_t new_e)
{
    if (old_e == new_e) return;
    if (old_e == 0 && new_e != 0) {
        rb_cap_eff[0] = rb_cap_eff[1] = 0;
        rb_cap_amb[0] = rb_cap_amb[1] = 0;
        if (!rb_keepcaps) rb_cap_perm[0] = rb_cap_perm[1] = 0;
    } else if (old_e != 0 && new_e == 0) {
        rb_cap_eff[0] = rb_cap_perm[0];
        rb_cap_eff[1] = rb_cap_perm[1];
    }
}

/* Per-pid virtual ids for SO_PEERCRED: <run>/ids/<pid> = "<euid> <egid>". */
static void rb_ids_dir(char *out, size_t outsz)
{
    const char *slash;
    out[0] = 0;
    if (!rb_socks_dir[0]) return;
    slash = strrchr(rb_socks_dir, '/');
    if (!slash) return;
    snprintf(out, outsz, "%.*s/ids", (int)(slash - rb_socks_dir), rb_socks_dir);
}

static void rb_ids_put(void)
{
    char dir[PATH_MAX_RB], path[PATH_MAX_RB], buf[48];
    long fd;
    int n;
    rb_ids_dir(dir, sizeof(dir));
    if (!dir[0]) return;
    HOST_CALL(__NR_mkdirat, AT_FDCWD, (long)dir, 0755, 0, 0, 0);
    snprintf(path, sizeof(path), "%s/%ld", dir,
             (long)HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0));
    n = snprintf(buf, sizeof(buf), "%u %u\n", (unsigned)v_euid, (unsigned)v_egid);
    fd = HOST_CALL(__NR_openat, AT_FDCWD, (long)path,
                   O_WRONLY | O_CREAT | O_TRUNC, 0644, 0, 0);
    if (fd >= 0) {
        HOST_CALL(__NR_write, fd, (long)buf, (long)n, 0, 0, 0);
        HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
    }
}

static int rb_ids_get(int pid, uid_t *u, gid_t *g)
{
    char dir[PATH_MAX_RB], path[PATH_MAX_RB], buf[64];
    long fd, n;
    rb_ids_dir(dir, sizeof(dir));
    if (!dir[0] || pid <= 0) return 0;
    snprintf(path, sizeof(path), "%s/%d", dir, pid);
    fd = HOST_CALL(__NR_openat, AT_FDCWD, (long)path, O_RDONLY, 0, 0, 0);
    if (fd < 0) return 0;
    n = HOST_CALL(__NR_read, fd, (long)buf, (long)sizeof(buf) - 1, 0, 0, 0);
    HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
    if (n <= 0) return 0;
    buf[n] = 0;
    return sscanf(buf, "%u %u", (unsigned *)u, (unsigned *)g) == 2;
}

/* ---- virtual sigaltstack / set_tid_address ----
 * Both used to pass through to the host kernel.  That is fatal for
 * sigaltstack: main() installs a 1 MiB host alternate stack and the
 * SIGSYS + fault handlers run SA_ONSTACK on it, but the guest
 * bionic's main-thread init installs its own (small) alternate
 * stack, replacing the host one for that thread; the old-ss query
 * also leaked the host stack to the guest.  The next trap or fault
 * then builds its kernel sigframe on the guest stack instead --
 * and if the trap fires while already on that stack (a guest
 * SA_ONSTACK handler making a trapped call), the frame plus the
 * trampoline pushes overrun it and delivery itself faults: exit
 * 139 with the fault logger on the same exhausted stack.  A guest
 * SS_DISABLE likewise removed the host stack outright.  (AE-Plus's
 * native supervisor avoids this differently: it never traps
 * sigaltstack, installs no host altstack and runs its lean,
 * buffer-pool SIGSYS handler without SA_ONSTACK on whatever stack
 * the guest thread has.  Our handler is heavy host libc code that
 * needs its private stack, so we keep the host altstack and
 * virtualise the guest's instead.)
 * set_tid_address passthrough likewise overwrote the host main
 * thread's clear_child_tid with a guest TCB address that the
 * execve emulation then unmaps/remaps under it.
 * So both are recorded per guest thread and answered from the
 * record; the host kernel state is never touched.  The record is
 * a tid-keyed table, not __thread: the handler runs with the host
 * main thread's TPIDR swapped in, so C TLS would alias every
 * guest thread onto the main thread's slot.  Handler entry is
 * serialised by the rb_hstk lock, so the table needs no lock.
 * Limits of the fiction: guest SA_ONSTACK handlers are delivered
 * on the host altstack (main thread) or the normal stack (cloned
 * threads, which have no host altstack), not on the recorded
 * guest stack, and SS_AUTODISARM is recorded but not acted on.
 * pthread_join still works: clone's CLONE_CHILD_CLEARTID (not
 * trapped) keeps the kernel clear+wake on the same tid address
 * bionic re-registers via set_tid_address. */
#ifndef SS_ONSTACK
#define SS_ONSTACK 1
#endif
#ifndef SS_DISABLE
#define SS_DISABLE 2
#endif
#ifndef SS_AUTODISARM
#define SS_AUTODISARM (1U << 31)
#endif
#ifndef AT_MINSIGSTKSZ
#define AT_MINSIGSTKSZ 51
#endif
#define RB_VTHREAD_MAX 512
struct rb_vthread {
    int tid;                 /* 0 = free slot */
    int pid;
    uintptr_t tpidr;         /* guest TPIDR_EL0 at registration */
    void *ss_sp;
    int ss_flags;            /* SS_DISABLE, or 0 / SS_AUTODISARM */
    size_t ss_size;
    int *tid_addr;
};
static struct rb_vthread rb_vthreads[RB_VTHREAD_MAX];
static int rb_vthread_rr;

static void rb_vthreads_reset(void)
{
    memset(rb_vthreads, 0, sizeof(rb_vthreads));
    rb_vthread_rr = 0;
}

/* This thread's record, created disabled (the kernel-exec / fresh
 * clone state) on first use.  A guest fork is not trapped, so the
 * child inherits the table copy with the forking thread's record
 * under its old tid/pid: adopt it by guest TPIDR (unique per
 * thread, carried across fork) when the pid differs, which is
 * exactly the kernel's fork-inherits-altstack rule.  Same-pid
 * TPIDR reuse by a later thread must not adopt, hence the pid
 * check.  A recycled tid whose TPIDR changed is a new thread:
 * reset its record rather than resurrect the dead one's. */
static struct rb_vthread *rb_vthread_self(uintptr_t guest_tpidr)
{
    long tid = HOST_CALL(__NR_gettid, 0, 0, 0, 0, 0, 0);
    long pid = HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0);
    struct rb_vthread *free_ent = NULL, *adopt = NULL;
    int i;
    for (i = 0; i < RB_VTHREAD_MAX; i++) {
        struct rb_vthread *e = &rb_vthreads[i];
        if (!e->tid) {
            if (!free_ent) free_ent = e;
            continue;
        }
        if (e->tid == (int)tid && e->pid == (int)pid) {
            if (e->tpidr && guest_tpidr && e->tpidr != guest_tpidr) {
                memset(e, 0, sizeof(*e));
                e->tid = (int)tid;
                e->pid = (int)pid;
                e->ss_flags = SS_DISABLE;
            }
            if (!e->tpidr) e->tpidr = guest_tpidr;
            return e;
        }
        if (!adopt && guest_tpidr && e->tpidr == guest_tpidr &&
            e->pid != (int)pid)
            adopt = e;
    }
    if (adopt) {
        adopt->tid = (int)tid;
        adopt->pid = (int)pid;
        return adopt;
    }
    if (!free_ent) {
        /* Full: evict a record from another process image (fork
         * leftovers) or a dead thread, else round-robin. */
        for (i = 0; i < RB_VTHREAD_MAX && !free_ent; i++) {
            struct rb_vthread *e = &rb_vthreads[i];
            if (e->pid != (int)pid ||
                HOST_CALL(__NR_tgkill, e->pid, e->tid, 0, 0, 0, 0) < 0)
                free_ent = e;
        }
        if (!free_ent)
            free_ent = &rb_vthreads[rb_vthread_rr++ % RB_VTHREAD_MAX];
    }
    memset(free_ent, 0, sizeof(*free_ent));
    free_ent->tid = (int)tid;
    free_ent->pid = (int)pid;
    free_ent->tpidr = guest_tpidr;
    free_ent->ss_flags = SS_DISABLE;
    return free_ent;
}

/* Kernel sigaltstack semantics against the record: old stack is
 * reported first (even when the new one is then rejected), a
 * NULL ss is a pure query, SS_DISABLE clears, unknown flag bits
 * are EINVAL, a too-small stack is ENOMEM, and changing the
 * stack while running on it is EPERM. */
static long rb_do_sigaltstack(long ss_arg, long oss_arg,
                              uintptr_t sp, uintptr_t guest_tpidr)
{
    const stack_t *ss = (const stack_t *)(uintptr_t)ss_arg;
    stack_t *oss = (stack_t *)(uintptr_t)oss_arg;
    struct rb_vthread *vt = rb_vthread_self(guest_tpidr);
    int onstack = vt->ss_sp && sp >= (uintptr_t)vt->ss_sp &&
                  sp - (uintptr_t)vt->ss_sp < vt->ss_size;
    if (oss) {
        oss->ss_sp = vt->ss_sp;
        oss->ss_size = vt->ss_size;
        oss->ss_flags = vt->ss_flags == SS_DISABLE
                            ? SS_DISABLE
                            : vt->ss_flags | (onstack ? SS_ONSTACK : 0);
    }
    if (!ss) return 0;
    if (ss->ss_flags == SS_DISABLE) {
        if (onstack) return -EPERM;
        vt->ss_sp = NULL;
        vt->ss_size = 0;
        vt->ss_flags = SS_DISABLE;
        return 0;
    }
    if (ss->ss_flags & ~(int)SS_AUTODISARM) return -EINVAL;
    {
        unsigned long minsz = getauxval(AT_MINSIGSTKSZ);
        if (!minsz) minsz = 5120;   /* arm64 kernel MINSIGSTKSZ */
        if (ss->ss_size < minsz) return -ENOMEM;
    }
    if (onstack) return -EPERM;
    vt->ss_sp = ss->ss_sp;
    vt->ss_size = ss->ss_size;
    vt->ss_flags = ss->ss_flags & (int)SS_AUTODISARM;
    return 0;
}

/* Record only, return the tid exactly as the kernel does.  The
 * kernel clear+wake on thread exit still happens for pthread
 * threads via clone's CLONE_CHILD_CLEARTID (see above); a guest
 * relying on set_tid_address alone for that wake would hang. */
static long rb_do_set_tid_address(long addr, uintptr_t guest_tpidr)
{
    struct rb_vthread *vt = rb_vthread_self(guest_tpidr);
    vt->tid_addr = (int *)(uintptr_t)addr;
    return HOST_CALL(__NR_gettid, 0, 0, 0, 0, 0, 0);
}

/* If the kernel altstack no longer matches the host's, a guest
 * sigaltstack reached the kernel somehow; restore ours so the next
 * SIGSYS/fault delivery lands on the 1 MiB host stack, not the
 * guest's 12 KiB one.  Main thread only: cloned threads never had
 * the host altstack and must not share it. */
static void rb_reassert_host_altstack(void)
{
    stack_t cur;
    if (!rb_host_alt_sp) return;
    if (HOST_CALL(__NR_gettid, 0, 0, 0, 0, 0, 0) != rb_host_tid) return;
    if (HOST_CALL(__NR_sigaltstack, 0, (long)&cur, 0, 0, 0, 0) == 0 &&
        (cur.ss_sp != rb_host_alt_sp || cur.ss_size != rb_host_alt_size)) {
        stack_t ss;
        rb_log("altstack: kernel ss_sp=%p size=%zu flags=%x != host %p/%zu, reasserting",
               cur.ss_sp, cur.ss_size, cur.ss_flags,
               rb_host_alt_sp, rb_host_alt_size);
        ss.ss_sp = rb_host_alt_sp;
        ss.ss_size = rb_host_alt_size;
        ss.ss_flags = 0;
        HOST_CALL(__NR_sigaltstack, (long)&ss, 0, 0, 0, 0, 0);
    }
}

/* Authoritative protection of the mapping containing addr, from
 * /proc/self/maps (pread on /proc/self/mem cannot distinguish
 * PROT_NONE from RW).  Handler context: host TLS + hstk, libc ok. */
struct rb_logmaps_ctx { uintptr_t addr; int found; };
static int rb_logmaps_cb(char *line, void *vctx)
{
    struct rb_logmaps_ctx *c = vctx;
    unsigned long lo, hi;
    if (sscanf(line, "%lx-%lx", &lo, &hi) == 2 &&
        c->addr >= lo && c->addr < hi) {
        rb_log("maps: %lx in %s", (unsigned long)c->addr, line);
        c->found = 1;
        return 1;
    }
    return 0;
}
static void rb_log_maps_range(uintptr_t addr)
{
    struct rb_logmaps_ctx c = { addr, 0 };
    if (rb_maps_each(rb_logmaps_cb, &c) < 0) {
        rb_log("maps: open failed");
        return;
    }
    if (!c.found)
        rb_log("maps: %lx not in any mapping", (unsigned long)addr);
}

/* Per-(pid,tid) SIGSYS nesting depth.  The old single global
 * counter false-positived on fork: a guest fork is not trapped,
 * so a child forked while another thread sat in the handler
 * inherited depth=1 in its memory copy, and its first trapped
 * call read as nested entry and _exit(70)ed (8.0 init, diag
 * 20261227-2032: nested nr=64 at flash_recovery start).  Keying
 * by pid+tid gives the fork child a fresh slot at depth 0; only
 * the same thread re-entering counts as nesting.  Handler entry
 * is serialised by the hstk lock, so the table needs no lock of
 * its own beyond the atomic depth bump. */
#define RB_DEPTH_MAX 512
struct rb_depth_ent {
    int tid, pid, depth;
    long outer_nr;
    uintptr_t outer_pc;
};
static struct rb_depth_ent rb_depth_tab[RB_DEPTH_MAX];
static int rb_depth_rr;
static struct rb_depth_ent *rb_depth_self(void)
{
    long tid = HOST_CALL(__NR_gettid, 0, 0, 0, 0, 0, 0);
    long pid = HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0);
    struct rb_depth_ent *free_ent = NULL;
    int i;
    for (i = 0; i < RB_DEPTH_MAX; i++) {
        struct rb_depth_ent *e = &rb_depth_tab[i];
        if (e->tid == (int)tid && e->pid == (int)pid) return e;
        if (!e->tid && !free_ent) free_ent = e;
    }
    if (!free_ent) {
        for (i = 0; i < RB_DEPTH_MAX && !free_ent; i++) {
            struct rb_depth_ent *e = &rb_depth_tab[i];
            if (e->depth == 0 &&
                (e->pid != (int)pid ||
                 HOST_CALL(__NR_tgkill, e->pid, e->tid, 0, 0, 0, 0) < 0))
                free_ent = e;
        }
        if (!free_ent)
            free_ent = &rb_depth_tab[rb_depth_rr++ % RB_DEPTH_MAX];
    }
    memset(free_ent, 0, sizeof(*free_ent));
    free_ent->tid = (int)tid;
    free_ent->pid = (int)pid;
    return free_ent;
}

/* Manual number formatting for pre-TLS-swap handler entry logs:
 * no libc (guest TLS still installed), raw write only. */
static int rb_buf_adds(char *buf, int n, int cap, const char *s)
{
    while (*s && n < cap) buf[n++] = *s++;
    return n;
}
static int rb_buf_adddec(char *buf, int n, int cap, long v)
{
    char tmp[20]; int ti = 0;
    unsigned long u;
    if (v < 0) { n = rb_buf_adds(buf, n, cap, "-"); u = (unsigned long)-v; }
    else u = (unsigned long)v;
    if (!u) tmp[ti++] = '0';
    while (u) { tmp[ti++] = '0' + (u % 10); u /= 10; }
    while (ti > 0 && n < cap) buf[n++] = tmp[--ti];
    return n;
}
static int rb_buf_addhex(char *buf, int n, int cap, unsigned long v)
{
    char tmp[20]; int ti = 0;
    if (!v) tmp[ti++] = '0';
    while (v) {
        int d = v & 15;
        tmp[ti++] = d < 10 ? '0' + d : 'a' + d - 10;
        v >>= 4;
    }
    while (ti > 0 && n < cap) buf[n++] = tmp[--ti];
    return n;
}

/* ---- fault-handler chaining (diag) ----
 * The guest replaces rb_fault with its sigchain/crash handlers, after
 * which a fatal fault leaves only bionic's "Fatal signal" line — no
 * pc anywhere (diag8new10 zygote SIGSEGV addr 0).  When the
 * rt_sigaction trap sees the guest install SIGSEGV/SIGBUS/SIGILL with
 * a real handler, the host disposition becomes the naked wrapper
 * below instead: it logs (sig,info,ctx) via rb_chain_log (raw
 * syscalls only; TPIDR_EL0 is the guest thread's at delivery), then
 * branches to the guest's real handler with x0-x2, x29/x30 and sp
 * restored and lr still holding the guest restorer, so the guest
 * handler runs exactly as if the kernel called it directly.  The
 * trap passes the guest act through otherwise (the kernel writes
 * the true previous disposition into the guest's oldact) and records
 * the real handler in rb_chain_target[sig]. */
#if defined(__has_attribute) && __has_attribute(no_stack_protector)
#define RB_NSP __attribute__((no_stack_protector))
#else
#define RB_NSP
#endif
static uintptr_t rb_chain_target[65];
__attribute__((used)) uintptr_t rb_chain_log(int sig, siginfo_t *info, void *ctxv);
/* Forward decl: the trap handler (below) peeks guest strings for
 * thread-name / ashmem-name logging (diag8new13 follow-up); the
 * definition sits with rb_fault further down. */
static RB_NSP long rb_peek(uintptr_t addr, void *buf, size_t len);
__attribute__((naked)) static void rb_chain_wrap(void)
{
    __asm__ volatile(
        "stp x29, x30, [sp, #-112]!\n"
        "stp x0, x1, [sp, #16]\n"
        "str x2, [sp, #32]\n"
        "bl rb_chain_log\n"
        "mov x16, x0\n"
        "ldp x0, x1, [sp, #16]\n"
        "ldr x2, [sp, #32]\n"
        "ldp x29, x30, [sp], #112\n"
        "br x16\n");
}

static void __attribute__((used)) rb_sigsys_work(int sig, siginfo_t *info, void *ctxv)
{
    ucontext_t *uc = (ucontext_t *)ctxv;
    greg_t *r = (greg_t *)uc->uc_mcontext.regs;
    long nr = (long)info->si_syscall;
    long res;

    uintptr_t saved_tpidr;
    struct rb_depth_ent *dent = rb_depth_self();
    (void)sig;
    /* 159 無誌診斷（diag 20261227-1854）：入口先記 depth 與首見
     * nr。depth 已改 per-(pid,tid)（見 rb_depth_tab）：fork 子
     * 行程拿新格、不再假巢狀；同 thread 真巢狀才 depth>1，入誌
     * 補 outer nr/pc、pid/tid、fd 分清來源。巢狀 write/writev
     * 到 log fd 與 host-pc 巢狀（宿主 code 被 trap）直接
     * passthrough 回外層，不殺 init；其餘真巢狀翻譯錯誤仍
     * 入誌後 _exit(70)，不吞。 */
    {
        static unsigned char rb_entry_seen[512];
        int depth = __sync_add_and_fetch(&dent->depth, 1);
        if (depth > 1) {
            char buf[320]; int n = 0;
            /* 巢狀 write/writev 任意 fd passthrough（#80 diag：
             * outer=34 mkdirat、fd=6 非 log fd 被 _exit(70)，
             * 死得比 #70 早只 6 服務）。fd 是宿主真 fd、write
             * 不需路徑翻譯，直接 HOST_CALL 回外層；來源多半是
             * handler 內 libc write（rb_fake_fd 等）或客體 log
             * fd，兩者 passthrough 都正確。 */
            int log_write = (nr == 64 || nr == 66);
            int host_pc = !rb_is_guest_pc((uintptr_t)uc->uc_mcontext.pc);
            /* arm64emu-user 形狀：可回 -ENOSYS 走 fallback 的只有
             * 無路徑/fd/記憶體語意的探測類（prctl/getcpu/rseq/
             * membarrier/affinity/tid/robust/cap/sysinfo/times）：
             * libc 收到 ENOSYS 會降級，不丟資料。翻譯路徑類
             * （openat/read/write/mmap/mprotect/clone/execve/
             * futex/ioctl/socket…）盲回 ENOSYS 等於靜默弄壞
             * init，真巢狀仍入誌 _exit(70) 可判，不冒充修好。 */
            int enosys_ok = (nr == 167 || nr == 168 || nr == 293 ||
                             nr == 283 || nr == 123 || nr == 122 ||
                             nr == 96 || nr == 99 || nr == 100 ||
                             nr == 90 || nr == 179 || nr == 165 ||
                             nr == 153 || nr == 219);
            n = rb_buf_adds(buf, n, 300, "rbself: SIGSYS nested entry nr=");
            n = rb_buf_adddec(buf, n, 300, nr);
            n = rb_buf_adds(buf, n, 300, " outer_nr=");
            n = rb_buf_adddec(buf, n, 300, dent->outer_nr);
            n = rb_buf_adds(buf, n, 300, " outer_pc=0x");
            n = rb_buf_addhex(buf, n, 300, (unsigned long)dent->outer_pc);
            n = rb_buf_adds(buf, n, 300, " pc=0x");
            n = rb_buf_addhex(buf, n, 300,
                              (unsigned long)uc->uc_mcontext.pc);
            n = rb_buf_adds(buf, n, 300, " pid=");
            n = rb_buf_adddec(buf, n, 300, dent->pid);
            n = rb_buf_adds(buf, n, 300, " tid=");
            n = rb_buf_adddec(buf, n, 300, dent->tid);
            n = rb_buf_adds(buf, n, 300, " fd=");
            n = rb_buf_adddec(buf, n, 300, (long)r[0]);
            n = rb_buf_adds(buf, n, 300,
                            log_write ? " passthrough=write\n" :
                            host_pc ? " passthrough=host-pc\n" :
                            enosys_ok ? " enosys-fallback\n" :
                                      " fatal=true-nested\n");
            HOST_CALL(__NR_write, rb_log_fd, (long)buf, (long)n, 0, 0, 0);
            /* diag8new18: our tgkill trap's passthrough HOST_CALL
             * delivers SIGABRT synchronously, so ART's guest abort
             * handler runs INSIDE the outer trap and its first
             * trapped call (rt_sigaction) hit fatal=true-nested
             * _exit(70), pre-empting the handler's own dump.  When
             * the outer trap is kill/tgkill, pass nested calls
             * through like writes: the guest handler then runs to
             * completion (and re-raises) exactly as untrapped. */
            {
                int outer_raise = 0;
#ifdef __NR_tgkill
                if (dent->outer_nr == __NR_tgkill) outer_raise = 1;
#endif
#ifdef __NR_kill
                if (dent->outer_nr == __NR_kill) outer_raise = 1;
#endif
                if (outer_raise) {
                    r[0] = HOST_CALL(nr, r[0], r[1], r[2], r[3], r[4], r[5]);
                    __sync_sub_and_fetch(&dent->depth, 1);
                    return;
                }
            }
            if (log_write || host_pc) {
                r[0] = HOST_CALL(nr, r[0], r[1], r[2], r[3], r[4], r[5]);
                __sync_sub_and_fetch(&dent->depth, 1);
                return;
            }
            if (enosys_ok) {
                r[0] = -38; /* -ENOSYS */
                __sync_sub_and_fetch(&dent->depth, 1);
                return;
            }
            _exit(70);
        }
        dent->outer_nr = nr;
        dent->outer_pc = (uintptr_t)uc->uc_mcontext.pc;
        if (nr >= 0 && nr < 512 && !rb_entry_seen[nr]) {
            rb_entry_seen[nr] = 1;
            char buf[160]; int n = 0;
            const char *pre = "rbself: SIGSYS entry nr=";
            long vals[3]; const char *names[3] = { "", " pc=0x", " call=0x" };
            int vi;
            vals[0] = nr; vals[1] = (long)uc->uc_mcontext.pc;
            vals[2] = *(long *)((char *)info + 32); /* si_call_addr offset */
            while (pre[n]) { buf[n] = pre[n]; n++; }
            for (vi = 0; vi < 3; vi++) {
                const char *nm = names[vi];
                unsigned long v = (unsigned long)vals[vi];
                char tmp[20]; int ti = 0;
                while (*nm && n < 140) buf[n++] = *nm++;
                if (vi > 0) {
                    if (!v) tmp[ti++] = '0';
                    while (v) { int d = v & 15; tmp[ti++] = d < 10 ? '0' + d : 'a' + d - 10; v >>= 4; }
                } else {
                    if (!v) tmp[ti++] = '0';
                    while (v) { tmp[ti++] = '0' + (v % 10); v /= 10; }
                }
                while (ti > 0 && n < 150) buf[n++] = tmp[--ti];
            }
            buf[n++] = '\n';
            HOST_CALL(__NR_write, rb_log_fd, (long)buf, (long)n, 0, 0, 0);
        }
    }
    if (!rb_is_guest_pc((uintptr_t)uc->uc_mcontext.pc)) {
        /* init 本體死亡入誌（diag 20261227-1629：init 結束 159
         * =128+SIGSYS，init.out 卻無死因行）。host pc 的 SIGSYS
         * （宿主 app seccomp 攔到 host 路徑的 syscall）以前在這裡
         * 靜默 _exit(70)。TLS 還沒換、不能用 libc：raw write
         * 寫 sig/nr/pc/lr/sp/pid/tid 再退，下一場直接判。 */
        char buf[256];
        int n = 0;
        const char *pre = "rbself: SIGSYS host-pc death sig=";
        while (pre[n]) { buf[n] = pre[n]; n++; }
        {
            long vals[7];
            const char *names[7] = { "", " nr=", " pc=0x", " lr=0x",
                                     " sp=0x", " pid=", " tid=" };
            int vi;
            vals[0] = sig; vals[1] = nr;
            vals[2] = (long)uc->uc_mcontext.pc; vals[3] = (long)r[30];
            vals[4] = (long)uc->uc_mcontext.sp;
            vals[5] = HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0);
            vals[6] = HOST_CALL(__NR_gettid, 0, 0, 0, 0, 0, 0);
            for (vi = 0; vi < 7; vi++) {
                const char *nm = names[vi];
                unsigned long v = (unsigned long)vals[vi];
                char tmp[20]; int ti = 0;
                while (*nm && n < 240) buf[n++] = *nm++;
                if (vi >= 2 && vi <= 4) {
                    if (!v) tmp[ti++] = '0';
                    while (v) { int d = v & 15; tmp[ti++] = d < 10 ? '0' + d : 'a' + d - 10; v >>= 4; }
                } else {
                    if (!v) tmp[ti++] = '0';
                    while (v) { tmp[ti++] = '0' + (v % 10); v /= 10; }
                }
                while (ti > 0 && n < 250) buf[n++] = tmp[--ti];
            }
        }
        if (n < 255) buf[n++] = '\n';
        HOST_CALL(__NR_write, rb_log_fd, (long)buf, (long)n, 0, 0, 0);
        _exit(70);
    }
    /* Swap host TLS in: everything below is host libc code, and the
     * guest may have overwritten TPIDR_EL0 with its own TLS block. */
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(saved_tpidr));
    __asm__ volatile("msr tpidr_el0, %0" :: "r"(rb_host_tpidr) : "memory");

    int trace_slot = __sync_fetch_and_add(&rb_trace_pos, 1) & 1023;
    rb_trace[trace_slot].nr = (int32_t)nr;
    rb_trace[trace_slot].pid = (int32_t)HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0);
    rb_trace[trace_slot].tid = (int32_t)HOST_CALL(__NR_gettid, 0, 0, 0, 0, 0, 0);
    rb_trace[trace_slot].a0 = r[0];
    rb_trace[trace_slot].a1 = r[1];
    rb_trace[trace_slot].a2 = r[2];
    rb_trace[trace_slot].a3 = r[3];
    rb_trace[trace_slot].res = 0xdeadbeefL;   /* not-run sentinel: rb_fault must not print a fake "-> 0" */
    rb_trace[trace_slot].pc = (uintptr_t)uc->uc_mcontext.pc;
    rb_trace[trace_slot].lr = (uintptr_t)r[30];
    rb_trace[trace_slot].path[0] = 0;
    if (nr == __NR_sigaltstack || nr == __NR_set_tid_address) {
        stack_t cur;
        long q = HOST_CALL(__NR_sigaltstack, 0, (long)&cur, 0, 0, 0, 0);
        rb_log("trap nr=%ld pc=%lx sp=%lx a0=%lx a1=%lx kernel_altstack q=%ld sp=%p size=%zu flags=%x",
               nr, (unsigned long)uc->uc_mcontext.pc,
               (unsigned long)uc->uc_mcontext.sp,
               (unsigned long)r[0], (unsigned long)r[1], q,
               cur.ss_sp, cur.ss_size, cur.ss_flags);
    }
    if ((saved_tpidr != rb_last_tpidr ||
         rb_trace[trace_slot].pid != rb_last_tpidr_pid) &&
        rb_tls_log_count < 64) {
        rb_tls_log_count++;
        rb_log("tls: pid=%d nr=%ld pc=%lx tpidr %lx(%s) -> %lx(%s)%s",
               rb_trace[trace_slot].pid, nr,
               (unsigned long)uc->uc_mcontext.pc,
               (unsigned long)rb_last_tpidr, rb_tpidr_class(rb_last_tpidr),
               (unsigned long)saved_tpidr, rb_tpidr_class(saved_tpidr),
               rb_tls_log_count == 64 ? " [tls log capped]" : "");
        rb_last_tpidr = saved_tpidr;
        rb_last_tpidr_pid = rb_trace[trace_slot].pid;
    }
    {
        const char *tp = NULL;
        switch (nr) {
        case 56: case 48: case 79: case 291: case 35: case 34:
        case 276: case 37: case 53: case 54: case 78:
            tp = (const char *)(uintptr_t)r[1]; break;   /* *at family */
        /* a0-path family: mount/statfs/truncate/chdir/execve.
         * NOT 226: that is mprotect, whose a0 is an address, and
         * snprintf("%s") on it faulted the host handler on the
         * still-PROT_NONE bionic_tls carve-out (8.0 init 139:
         * mmap 0x5000 PROT_NONE, prctl PR_SET_VMA, then death at
         * the mprotect trap entry, before the switch ran). */
        case 43: case 45: case 221: case 40: case 49:
            tp = (const char *)(uintptr_t)r[0]; break;
        default: break;
        }
        if (tp && ((uintptr_t)tp < RB_EXEC_HI ||
                   ((uintptr_t)tp >= GUEST_BASE && (uintptr_t)tp < GUEST_END)))
            snprintf(rb_trace[trace_slot].path,
                     sizeof(rb_trace[trace_slot].path), "%s", tp);
    }

    switch (nr) {
#ifdef __NR_openat
    case __NR_openat: {
        const char *path = (const char *)r[1];
        char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
        const char *ag = rb_abs_guest(path, gpath, sizeof(gpath));
        int fd;
        long flags = r[2];
        if (ag && (!strcmp(ag, "/dev/.booting") ||
                   !strcmp(ag, "/proc/cmdline") ||
                   !strncmp(ag, "/sys/fs/selinux/", 16) ||
                   !strncmp(ag, "/sepolicy", 9) ||
                   !strcmp(ag, "/init.rc") ||
                   (strlen(ag) > 3 &&
                    !strcmp(ag + strlen(ag) - 3, ".rc")) ||
                   strstr(ag, "fstab") != NULL))
            rb_log("openat watch %s flags=%lx pc=%lx lr=%lx", ag,
                   (unsigned long)flags,
                   (unsigned long)uc->uc_mcontext.pc,
                   (unsigned long)r[30]);
        {
            bool handled;
            long sres = rb_try_open_special(ag, flags, &handled);
            if (handled) {
                res = sres;
                break;
            }
        }
        if (ag && (!strcmp(ag, "/dev/kmsg") || !strcmp(ag, "/dev/console"))) {
            /* init's KernelLogger writes here; an empty memfd ate
             * every early-init message (Build 29 silent exit(1)).
             * Hand back a dup of the preserved log fd so those
             * messages land in init.out.  Independent fd: guest
             * close is harmless. */
            res = HOST_CALL(__NR_dup, rb_log_fd, 0, 0, 0, 0, 0);
            if (res >= 0 && res < 4096) rb_fd_kind[res] = FD_NONE;
            rb_log("openat %s -> dup(rb_log_fd)=%ld", ag, res);
            break;
        }
        if (ag && rb_is_fake_path(ag)) {
            char fbuf[1024];
            int flen;
            if (!strcmp(ag, "/sys/fs/selinux/status")) {
                /* libselinux mmaps this page (sequence/enforce/
                 * policyload): an empty memfd would SIGBUS on read,
                 * a zero page reads as "stable, permissive, no
                 * policy reload pending" forever — the fiction. */
                static const char zeros[4096];
                res = rb_fake_fd(zeros, sizeof(zeros));
                if (res >= 0 && res < 4096) rb_fd_kind[res] = FD_NONE;
                break;
            }
            flen = rb_fake_content(ag, fbuf, sizeof(fbuf));
            res = rb_fake_fd(fbuf, flen > 0 ? (size_t)flen : 0);
            if (res >= 0 && res < 4096) rb_fd_kind[res] = FD_NONE;
            if (!strcmp(ag, "/proc/cmdline") ||
                !strcmp(ag, "/proc/device-tree/firmware/android/compatible"))
                /* read 是直通不入誌，init 實際讀到什麼只能在
                 * 開檔這裡印；Build #32 死點就在這兩支之後。 */
                rb_log("openat %s -> fd=%ld content=%.*s", ag, res,
                       flen > 0 ? flen : 0, fbuf);
            break;
        }
        if (ag && rb_vpn_dir[0] && (!strcmp(ag, "/dev/tun") ||
                                    !strcmp(ag, "/dev/net/tun"))) {
            res = rb_open_tun(flags);
            rb_log("openat %s -> radiod tun.sock fd=%ld", ag, res);
            break;
        }
        if (ag && (!strcmp(ag, "/dev/binder") || !strcmp(ag, "/dev/hwbinder") ||
                   !strcmp(ag, "/dev/vndbinder"))) {
            if (rb_binder_try_open(ag, &fd)) {
                if (fd >= 0 && fd < 4096) rb_fd_kind[fd] = FD_BINDER;
                res = fd;
            } else {
                res = -ENOENT;
            }
            break;
        }
        if (ag && !strcmp(ag, "/dev/ashmem")) {
            fd = (int)HOST_CALL(__NR_memfd_create, (long)"ashmem",
                                2 /* MFD_ALLOW_SEALING */, 0, 0, 0, 0);
            if (fd >= 0 && fd < 4096) rb_fd_kind[fd] = FD_ASHMEM;
            if (fd >= 0 && rb_ashmem_watch_left > 0) {
                rb_ashmem_watch_left--;
                rb_log("openat /dev/ashmem -> memfd fd=%ld (diag watch)", (long)fd);
            }
            res = fd;
            break;
        }
        if (rb_is_host_random(ag)) {
            res = HOST_CALL(__NR_openat, AT_FDCWD,
                            (long)rb_host_random_path(ag),
                            flags, r[3], 0, 0);
            if (res >= 0 && res < 4096) rb_fd_kind[res] = FD_NONE;
            break;
        }
        if (ag && (!strncmp(ag, "/proc/self/", 11))) {
            const char *what = ag + 11;
            if (!strcmp(what, "cmdline") && rb_guest_cmdline) {
                size_t len = 1;
                int i;
                for (i = 0; i < rb_argc; i++) len += strlen(rb_argv[i]) + 1;
                res = rb_fake_fd(rb_guest_cmdline, len - 1);
                break;
            }
            if (!strcmp(what, "maps")) {
                char buf[1024];
                int len = rb_maps_content(buf, sizeof(buf));
                res = rb_fake_fd(buf, len > 0 ? len : 0);
                break;
            }
            if (!strcmp(what, "status")) {
                char buf[512];
                int len = rb_status_content(buf, sizeof(buf));
                res = rb_fake_fd(buf, len > 0 ? len : 0);
                break;
            }
            if (!strcmp(what, "stat")) {
                char buf[512];
                int len = rb_stat_content(buf, sizeof(buf),
                                          (long)getpid(), NULL);
                res = rb_fake_fd(buf, len > 0 ? len : 0);
                break;
            }
            if (!strncmp(what, "task/", 5)) {
                const char *t = what + 5;
                char *endp;
                long tid = strtol(t, &endp, 10);
                if (endp > t && !strcmp(endp, "/stat")) {
                    char buf[512];
                    int len = rb_stat_content(buf, sizeof(buf), tid, NULL);
                    res = rb_fake_fd(buf, len > 0 ? len : 0);
                    break;
                }
            }
        }
        /* /proc/self/attr/<name> is answered by rb_try_open_special above. */
        if (ag && !strcmp(ag, "/sys/fs/selinux/enforce")) {
            res = rb_fake_fd("0\n", 2);
            break;
        }
        if (ag && !strcmp(ag, "/sys/fs/selinux/load")) {
            res = rb_fake_fd("", 0);
            break;
        }
        /* One shared property-area file for every context (the legacy
         * single-area layout): per-context files would need real
         * SELinux contexts; a single backing file keeps every guest
         * process coherent on 8.0 bionic. */
        if (rb_is_props_path(ag)) {
            char pbuf[PATH_MAX_RB];
            const char *phost = rb_props_host_for(ag, pbuf, sizeof(pbuf));
            rb_props_ensure_path(phost);
            /* Strip O_EXCL: ensure() above already seeded the fresh
             * area file (stat/access paths seed it too), so init's
             * O_CREAT|O_EXCL per-context create would EEXIST on all
             * 41 contexts and AreaInit fatals ("Failed to initialize
             * property area", Build #31).  Handing back the seeded
             * fresh area is the same state a successful exclusive
             * create presents; init ftruncates/memsets it itself. */
            res = HOST_CALL(__NR_openat, AT_FDCWD, (long)phost,
                            (flags & ~O_TRUNC & ~O_EXCL) | O_CREAT, 0644, 0, 0);
            if (res >= 0 && res < 4096) rb_fd_kind[res] = FD_PROPS;
            rb_log("props: open %s flags=%lx -> fd=%ld", ag,
                   (unsigned long)flags, res);
            if (res >= 0) rb_props_log_header("at open", res);
            break;
        }
        /* /proc/self/fd[/N]: guest fd numbers ARE host fd numbers in
         * native mode, so the host's own /proc/self/fd is the right
         * answer (open-through-fd and fd directory listings). */
        if (ag && (!strcmp(ag, "/proc/self/fd") || !strncmp(ag, "/proc/self/fd/", 14))) {
            res = HOST_CALL(__NR_openat, AT_FDCWD, r[1], flags, r[3], 0, 0);
            if (res >= 0 && res < 4096) rb_fd_kind[res] = FD_NONE;
            break;
        }
        if (ag && rb_under_tree(ag, hpath, sizeof(hpath))) {
            res = HOST_CALL(__NR_openat, AT_FDCWD, (long)hpath, flags, r[3], 0, 0);
        } else {
            res = HOST_CALL(__NR_openat, r[0], r[1], r[2], r[3], 0, 0);
        }
        if (res >= 0 && res < 4096) rb_fd_kind[res] = FD_NONE;
        if (res < 0) {
            static int openat_fail_logged;
            if (++openat_fail_logged <= 200)
                rb_log("openat %s flags=%lx -> %ld pc=%lx lr=%lx",
                       ag ? ag : (const char *)r[1],
                       (unsigned long)flags, res,
                       (unsigned long)uc->uc_mcontext.pc,
                       (unsigned long)r[30]);
            else if (openat_fail_logged == 201)
                rb_log("openat failure log capped");
        }
        break;
    }
#endif
#ifdef __NR_openat2
    case __NR_openat2:
        /* struct open_how is downcast to flags by the kernel; approximate
         * with plain openat using the guest flags word. */
        {
            const struct { unsigned long flags, mode, resolve; } *how = (const void *)r[2];
            char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
            int is_props = 0;
            int is_tun = 0;
            const char *ag = rb_abs_guest((const char *)r[1], gpath, sizeof(gpath));
            bool handled;
            long sres = rb_try_open_special(ag, (long)how->flags, &handled);
            if (handled) {
                res = sres;
            } else if (ag && rb_vpn_dir[0] && (!strcmp(ag, "/dev/tun") ||
                                               !strcmp(ag, "/dev/net/tun"))) {
                res = rb_open_tun((long)how->flags);
                is_tun = 1;
                rb_log("openat2 %s -> radiod tun.sock fd=%ld", ag, res);
            } else if (ag && rb_is_fake_path(ag)) {
                char fbuf[1024];
                int flen = rb_fake_content(ag, fbuf, sizeof(fbuf));
                res = rb_fake_fd(fbuf, flen > 0 ? (size_t)flen : 0);
            } else if (rb_is_host_random(ag)) {
                res = HOST_CALL(__NR_openat, AT_FDCWD, (long)rb_host_random_path(ag),
                                (long)how->flags, (long)how->mode, 0, 0);
            } else if (rb_is_props_path(ag)) {
                char pbuf[PATH_MAX_RB];
                const char *phost = rb_props_host_for(ag, pbuf, sizeof(pbuf));
                rb_props_ensure_path(phost);
                /* O_EXCL stripped: see openat props path. */
                res = HOST_CALL(__NR_openat, AT_FDCWD, (long)phost,
                                ((long)how->flags & ~O_TRUNC & ~O_EXCL) | O_CREAT, 0644, 0, 0);
                is_props = 1;
                if (res >= 0 && res < 4096) rb_fd_kind[res] = FD_PROPS;
                rb_log("props: openat2 %s flags=%lx -> fd=%ld", ag,
                       (unsigned long)how->flags, res);
                if (res >= 0) rb_props_log_header("at openat2", res);
            } else if (ag && rb_under_tree(ag, hpath, sizeof(hpath)))
                res = HOST_CALL(__NR_openat, AT_FDCWD, (long)hpath,
                                (long)how->flags, (long)how->mode, 0, 0);
            else
                res = -ENOSYS;
            if (res >= 0 && res < 4096 && !is_props && !is_tun)
                rb_fd_kind[res] = FD_NONE;
        }
        break;
#endif
#ifdef __NR_newfstatat
    case __NR_newfstatat: {
        char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
        const char *ag = rb_abs_guest_at(r[0], (const char *)r[1], gpath, sizeof(gpath));
        const char *host = NULL;
        char exe[PATH_MAX_RB];
        if (rb_exe_target(ag, exe, sizeof(exe))) {
            if (r[3] & AT_SYMLINK_NOFOLLOW) {
                struct stat *st = (struct stat *)(uintptr_t)r[2];
                memset(st, 0, sizeof(*st));
                st->st_mode = S_IFLNK | 0777; st->st_nlink = 1;
                st->st_size = (off_t)strlen(exe); res = 0;
            } else if (rb_under_tree(exe, hpath, sizeof(hpath))) {
                res = HOST_CALL(__NR_newfstatat, AT_FDCWD, (long)hpath, r[2], r[3], 0, 0);
                host = hpath;
            } else res = -ENOENT;
        } else if (ag && rb_is_fake_path(ag)) {
            struct stat *st = (struct stat *)(uintptr_t)r[2];
            char fbuf[1024];
            int flen = rb_fake_content(ag, fbuf, sizeof(fbuf));
            memset(st, 0, sizeof(*st));
            st->st_mode = S_IFREG | 0644;
            st->st_nlink = 1;
            st->st_size = flen > 0 ? flen : 0;
            if (st->st_size >= (off_t)sizeof(fbuf))
                st->st_size = (off_t)sizeof(fbuf) - 1;
            res = 0;
        } else if (rb_is_host_random(ag)) {
            res = HOST_CALL(__NR_newfstatat, AT_FDCWD, (long)rb_host_random_path(ag), r[2], r[3], 0, 0);
        } else if (rb_is_props_path(ag)) {
            host = rb_props_host_for(ag, hpath, sizeof(hpath));
            rb_props_ensure_path(host);
            res = HOST_CALL(__NR_newfstatat, AT_FDCWD, (long)host,
                            r[2], r[3], 0, 0);
        } else if (ag && rb_pid_file_hostpath(ag, hpath, sizeof(hpath))) {
            /* /proc/<pid>/cmdline|status: stat the recorded argv file */
            res = HOST_CALL(__NR_newfstatat, AT_FDCWD, (long)hpath, r[2], r[3], 0, 0);
            host = hpath;
        } else if (ag && rb_under_tree(ag, hpath, sizeof(hpath))) {
            res = HOST_CALL(__NR_newfstatat, AT_FDCWD, (long)hpath, r[2], r[3], 0, 0);
            host = hpath;
            if (res == -ENOENT) {
                char alt[PATH_MAX_RB];
                if (rb_socket_fallback(ag, alt, sizeof(alt))) {
                    long r2 = HOST_CALL(__NR_newfstatat, AT_FDCWD, (long)alt, r[2], r[3], 0, 0);
                    if (r2 == 0) { res = 0; host = NULL; }
                }
            }
        } else {
            res = HOST_CALL(__NR_newfstatat, r[0], r[1], r[2], r[3], 0, 0);
        }
        if (res == 0) {
            struct stat *st = (struct stat *)(uintptr_t)r[2];
            if (!(r[3] & AT_SYMLINK_NOFOLLOW))
                rb_fix_owner(&st->st_uid, &st->st_gid, host, -1);
            if (ag && !strcmp(ag, "/dev/ashmem")) {
                rb_ashmem_stat_force(st);
            } else {
                int afd = (!r[1] ||
                           ((const char *)(uintptr_t)r[1])[0] == 0)
                          ? (int)r[0] : rb_fd_from_proc_fd_path(ag);
                rb_ashmem_stat_fix(afd, st);
            }
        }
        break;
    }
#endif
#ifdef __NR_statx
    case __NR_statx: {
        char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
        const char *ag = rb_abs_guest_at(r[0], (const char *)r[1], gpath, sizeof(gpath));
        const char *host = NULL;
        char exe[PATH_MAX_RB];
        if (rb_exe_target(ag, exe, sizeof(exe))) {
            if (r[2] & AT_SYMLINK_NOFOLLOW) {
                unsigned char *sx = (unsigned char *)(uintptr_t)r[4];
                memset(sx, 0, 256);
                *(unsigned int *)(sx + 0) = 0x07ff;
                *(unsigned int *)(sx + 4) = 4096;
                *(unsigned int *)(sx + 16) = 1;
                *(unsigned short *)(sx + 28) = S_IFLNK | 0777;
                *(long long *)(sx + 40) = (long long)strlen(exe);
                res = 0;
            } else if (rb_under_tree(exe, hpath, sizeof(hpath))) {
                res = HOST_CALL(__NR_statx, AT_FDCWD, (long)hpath, r[2], r[3], r[4], 0);
                host = hpath;
            } else res = -ENOENT;
        } else if (ag && rb_is_fake_path(ag)) {
            /* struct statx (UAPI, 256 bytes): mask@0 blksize@4
             * attributes@8 nlink@16 uid@20 gid@24 mode@28 ino@32 size@40 */
            unsigned char *sx = (unsigned char *)(uintptr_t)r[4];
            char fbuf[1024];
            int flen = rb_fake_content(ag, fbuf, sizeof(fbuf));
            memset(sx, 0, 256);
            *(unsigned int *)(sx + 0) = 0x07ff;   /* STATX_BASIC_STATS */
            *(unsigned int *)(sx + 4) = 4096;
            *(unsigned int *)(sx + 16) = 1;
            *(unsigned short *)(sx + 28) = S_IFREG | 0644;
            *(long long *)(sx + 40) = flen > 0 ? flen : 0;
            if (*(long long *)(sx + 40) >= (long long)sizeof(fbuf))
                *(long long *)(sx + 40) = (long long)sizeof(fbuf) - 1;
            res = 0;
        } else if (rb_is_host_random(ag)) {
            res = HOST_CALL(__NR_statx, AT_FDCWD, (long)rb_host_random_path(ag), r[2], r[3], r[4], 0);
        } else if (rb_is_props_path(ag)) {
            host = rb_props_host_for(ag, hpath, sizeof(hpath));
            rb_props_ensure_path(host);
            res = HOST_CALL(__NR_statx, AT_FDCWD, (long)host,
                            r[2], r[3], r[4], 0);
        } else if (ag && rb_pid_file_hostpath(ag, hpath, sizeof(hpath))) {
            res = HOST_CALL(__NR_statx, AT_FDCWD, (long)hpath, r[2], r[3], r[4], 0);
            host = hpath;
        } else if (ag && rb_under_tree(ag, hpath, sizeof(hpath))) {
            res = HOST_CALL(__NR_statx, AT_FDCWD, (long)hpath, r[2], r[3], r[4], 0);
            host = hpath;
            if (res == -ENOENT) {
                char alt[PATH_MAX_RB];
                if (rb_socket_fallback(ag, alt, sizeof(alt))) {
                    long r2 = HOST_CALL(__NR_statx, AT_FDCWD, (long)alt, r[2], r[3], r[4], 0);
                    if (r2 == 0) { res = 0; host = NULL; }
                }
            }
        } else {
            res = HOST_CALL(__NR_statx, r[0], r[1], r[2], r[3], r[4], 0);
        }
        if (res == 0 && host) {
            /* struct statx (UAPI): mask@0 blksize@4 attributes@8 nlink@16 uid@20 gid@24 */
            unsigned char *sx = (unsigned char *)(uintptr_t)r[4];
            uid_t u = *(uid_t *)(sx + 20);
            gid_t g = *(gid_t *)(sx + 24);
            rb_fix_owner(&u, &g, host, -1);
            *(uid_t *)(sx + 20) = u;
            *(gid_t *)(sx + 24) = g;
        }
        if (res == 0) {
            int is_ash = 0;
            if (ag && !strcmp(ag, "/dev/ashmem"))
                is_ash = 1;
            else {
                int afd = (!r[1] ||
                           ((const char *)(uintptr_t)r[1])[0] == 0)
                          ? (int)r[0] : rb_fd_from_proc_fd_path(ag);
                is_ash = (afd >= 0 && afd < 4096 &&
                          rb_fd_kind[afd] == FD_ASHMEM);
            }
            if (is_ash) {
                /* statx: mode@28 (u16), rdev_major@128, rdev_minor@132 */
                unsigned char *sx = (unsigned char *)(uintptr_t)r[4];
                *(unsigned short *)(sx + 28) =
                    (*(unsigned short *)(sx + 28) &
                     ~(unsigned short)S_IFMT) | S_IFCHR;
                *(unsigned int *)(sx + 128) = RB_ASHMEM_RDEV_MAJOR;
                *(unsigned int *)(sx + 132) = RB_ASHMEM_RDEV_MINOR;
            }
        }
        break;
    }
#endif
#if defined(__NR_faccessat) || defined(__NR_faccessat2)
#ifdef __NR_faccessat
    case __NR_faccessat:
#endif
#ifdef __NR_faccessat2
    case __NR_faccessat2:
#endif
    {
        char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
        const char *ag = rb_abs_guest_at(r[0], (const char *)r[1], gpath, sizeof(gpath));
        /* Keep the guest's own syscall number and flags word: the
         * previous version always called host faccessat with flags=0,
         * silently dropping AT_EACCESS (and turning a faccessat2
         * into a different syscall). */
        char exe[PATH_MAX_RB];
        if (rb_exe_target(ag, exe, sizeof(exe)))
            res = 0;
        else if (ag && rb_is_fake_path(ag))
            res = 0;
        else if (ag && !strncmp(ag, "/dev/socket/", 12) && ag[12] &&
                 !strchr(ag + 12, '/'))
            /* /dev/socket/<name> 直接答存在，不查 bound 名單：
             * 名單是 rbself 的 static 陣列，bind 記在 init 進程
             * 記憶體，服務進程 fork-on-exec 新載入後名單是空的，
             * 永遠查不到（8.0 diag 20261227-1344：logdw 6374 次
             * -2、logcat 全空；同包 pmsg0 答存在生效，證明新碼
             * 有進包，死的是名單跨進程不共享）。liblog 探測
             * 過了會 connect，connect 翻譯走 tree 路徑本來就
             * 對；socket 真不存在時 connect 自己會失敗，不會
             * 假成功。/dev/pmsg0 同理答存在。 */
            res = 0;
        else if (ag && !strcmp(ag, "/dev/pmsg0"))
            res = 0;
        else if (ag && (!strcmp(ag, "/dev/binder") ||
                        !strcmp(ag, "/dev/hwbinder") ||
                        !strcmp(ag, "/dev/vndbinder")))
            /* binder 節點在 tree 不存在（open 由 rb_binder_try_open 假造）：
             * libhwbinder 等先用 faccessat 探存在性，ENOENT 會被誤判成
             * 沒有 hwbinder（diag8new3 反覆 faccessat /dev/hwbinder -> -2）。*/
            res = 0;
        else if (rb_is_host_random(ag))
            res = HOST_CALL(nr, AT_FDCWD, (long)rb_host_random_path(ag), r[2], r[3], 0, 0);
        else if (rb_is_props_path(ag)) {
            const char *phost = rb_props_host_for(ag, hpath, sizeof(hpath));
            rb_props_ensure_path(phost);
            res = HOST_CALL(nr, AT_FDCWD, (long)phost,
                            r[2], r[3], 0, 0);
        } else if (ag && rb_pid_file_hostpath(ag, hpath, sizeof(hpath)))
            res = HOST_CALL(nr, AT_FDCWD, (long)hpath, r[2], r[3], 0, 0);
        else if (ag && rb_under_tree(ag, hpath, sizeof(hpath))) {
            res = HOST_CALL(nr, AT_FDCWD, (long)hpath, r[2], r[3], 0, 0);
            if (res == -ENOENT) {
                /* bind() re-roots long /dev/socket/<name> paths into
                 * run/socks/<name>.sock (sun_path limit); the tree
                 * path then does not exist.  liblog probes
                 * /dev/socket/logdw with faccessat before connect,
                 * so every log write died here and logcat stayed
                 * empty while services aborted invisibly (8.0 diag
                 * 20261227-1259: 6611 faccessat logdw -> -2).
                 * Retry the re-rooted location, same as unlinkat. */
                char alt[PATH_MAX_RB];
                if (rb_socket_fallback(ag, alt, sizeof(alt))) {
                    long r2 = HOST_CALL(nr, AT_FDCWD, (long)alt, r[2], r[3], 0, 0);
                    if (r2 == 0)
                        res = 0;
                }
            }
        } else
            res = HOST_CALL(nr, r[0], r[1], r[2], r[3], 0, 0);
        if (res < 0)
            rb_log("faccessat %s mode=%lx -> %ld pc=%lx lr=%lx",
                   ag ? ag : (const char *)r[1], (unsigned long)r[2], res,
                   (unsigned long)uc->uc_mcontext.pc,
                   (unsigned long)r[30]);
        break;
    }
#endif
#ifdef __NR_readlinkat
    case __NR_readlinkat: {
        const char *path = (const char *)r[1];
        char gpath[PATH_MAX_RB];
        const char *ag = rb_abs_guest_at(r[0], path, gpath, sizeof(gpath));
        const char *target = NULL;
        char hbuf[PATH_MAX_RB], gbuf[PATH_MAX_RB];
        if (ag && (!strcmp(ag, "/proc/self/exe") || !strcmp(ag, "/proc/thread-self/exe"))) {
            target = rb_guest_exe;
        } else if (ag && !strncmp(ag, "/proc/self/fd/", 14)) {
            ssize_t n = HOST_CALL(__NR_readlinkat, AT_FDCWD, r[1], (long)hbuf, sizeof(hbuf) - 1, 0, 0);
            if (n > 0) {
                hbuf[n] = '\0';
                target = rb_to_guest(hbuf, gbuf, sizeof(gbuf)) ? gbuf : hbuf;
            }
        } else if (ag) {
            long pid;
            int what;
            if (rb_parse_pid_file(ag, &pid, &what) && what == RB_PID_EXE) {
                if (pid == (long)getpid()) {
                    target = rb_guest_exe;
                } else if (rb_pid_argv0_full(pid, gbuf, sizeof(gbuf))) {
                    target = gbuf;    /* recorded argv[0]: guest exe path */
                }
            }
        }
        if (target) {
            size_t len = strlen(target);
            size_t cap = r[3] > 0 ? (size_t)r[3] : 0;
            if (len > cap) len = cap;
            memcpy((void *)r[2], target, len);
            res = (long)len;
        } else {
            char hpath[PATH_MAX_RB];
            if (ag && rb_under_tree(ag, hpath, sizeof(hpath)))
                res = HOST_CALL(__NR_readlinkat, AT_FDCWD, (long)hpath, r[2], r[3], 0, 0);
            else
                res = HOST_CALL(__NR_readlinkat, r[0], r[1], r[2], r[3], 0, 0);
        }
        break;
    }
#endif
#ifdef __NR_unlinkat
    case __NR_unlinkat: {
        char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
        const char *ag = rb_abs_guest_at(r[0], (const char *)r[1], gpath, sizeof(gpath));
        if (ag && rb_under_tree(ag, hpath, sizeof(hpath))) {
            res = HOST_CALL(__NR_unlinkat, AT_FDCWD, (long)hpath, r[2], 0, 0, 0);
            if (res == -ENOENT) {
                char alt[PATH_MAX_RB];
                if (rb_socket_fallback(ag, alt, sizeof(alt))) {
                    long r2 = HOST_CALL(__NR_unlinkat, AT_FDCWD, (long)alt, r[2], 0, 0, 0);
                    if (r2 == 0)
                        res = 0;
                }
            }
        } else
            res = HOST_CALL(__NR_unlinkat, r[0], r[1], r[2], 0, 0, 0);
        break;
    }
#endif
#ifdef __NR_mkdirat
    case __NR_mkdirat: {
        char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
        const char *ag = rb_abs_guest((const char *)r[1], gpath, sizeof(gpath));
        if (ag && rb_under_tree(ag, hpath, sizeof(hpath)))
            res = HOST_CALL(__NR_mkdirat, AT_FDCWD, (long)hpath, r[2], 0, 0, 0);
        else
            res = HOST_CALL(__NR_mkdirat, r[0], r[1], r[2], 0, 0, 0);
        break;
    }
#endif
#ifdef __NR_renameat2
    case __NR_renameat2: {
        char g1[PATH_MAX_RB], g2[PATH_MAX_RB], h1[PATH_MAX_RB], h2[PATH_MAX_RB];
        const char *a1 = rb_abs_guest((const char *)r[1], g1, sizeof(g1));
        const char *a2 = rb_abs_guest((const char *)r[3], g2, sizeof(g2));
        if (a1 && a2 && rb_under_tree(a1, h1, sizeof(h1)) && rb_under_tree(a2, h2, sizeof(h2)))
            res = HOST_CALL(__NR_renameat2, AT_FDCWD, (long)h1, AT_FDCWD, (long)h2, r[4], 0);
        else
            res = -ENOSYS;
        break;
    }
#endif
#ifdef __NR_renameat
    case __NR_renameat: {
        char g1[PATH_MAX_RB], g2[PATH_MAX_RB], h1[PATH_MAX_RB], h2[PATH_MAX_RB];
        const char *a1 = rb_abs_guest((const char *)r[1], g1, sizeof(g1));
        const char *a2 = rb_abs_guest((const char *)r[3], g2, sizeof(g2));
        if (a1 && a2 && rb_under_tree(a1, h1, sizeof(h1)) && rb_under_tree(a2, h2, sizeof(h2)))
            res = HOST_CALL(__NR_renameat, AT_FDCWD, (long)h1, AT_FDCWD, (long)h2, 0, 0);
        else
            res = -ENOSYS;
        break;
    }
#endif
#ifdef __NR_linkat
    case __NR_linkat: {
        char g1[PATH_MAX_RB], g2[PATH_MAX_RB], h1[PATH_MAX_RB], h2[PATH_MAX_RB];
        const char *a1 = rb_abs_guest((const char *)r[1], g1, sizeof(g1));
        const char *a2 = rb_abs_guest((const char *)r[3], g2, sizeof(g2));
        if (a1 && a2 && rb_under_tree(a1, h1, sizeof(h1)) && rb_under_tree(a2, h2, sizeof(h2)))
            res = HOST_CALL(__NR_linkat, AT_FDCWD, (long)h1, AT_FDCWD, (long)h2, r[4], 0);
        else
            res = -ENOSYS;
        break;
    }
#endif
#ifdef __NR_symlinkat
    case __NR_symlinkat:
        /* r0=target (content, untouched), r1=dirfd, r2=path */
        {
            char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
            const char *ag = rb_abs_guest((const char *)r[2], gpath, sizeof(gpath));
            if (ag && rb_under_tree(ag, hpath, sizeof(hpath)))
                res = HOST_CALL(__NR_symlinkat, r[0], AT_FDCWD, (long)hpath, 0, 0, 0);
            else
                res = HOST_CALL(__NR_symlinkat, r[0], r[1], r[2], 0, 0, 0);
        }
        break;
#endif
#ifdef __NR_mknodat
    case __NR_mknodat: {
        char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
        const char *ag = rb_abs_guest((const char *)r[1], gpath, sizeof(gpath));
        if (ag && rb_under_tree(ag, hpath, sizeof(hpath)))
            res = HOST_CALL(__NR_mknodat, AT_FDCWD, (long)hpath, r[2], r[3], 0, 0);
        else
            res = HOST_CALL(__NR_mknodat, r[0], r[1], r[2], r[3], 0, 0);
        break;
    }
#endif
#ifdef __NR_fchmodat
    case __NR_fchmodat: {
        char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
        const char *raw = (const char *)(uintptr_t)r[1];
        const char *ag = rb_abs_guest_at(r[0], raw, gpath, sizeof(gpath));
        const char *base = ag ? strrchr(ag, '/') : NULL;
        static int fchmodat_logged;
        if (base)
            base++;
        else if (raw) {
            base = strrchr(raw, '/');
            base = base ? base + 1 : raw;
        }
        /* Unconditional shape log (capped): Build #35 died here with
         * no log line at all, so the next field run must show the
         * exact dirfd/raw/mode/flags init sent, whatever branch
         * below answers it. */
        if (++fchmodat_logged <= 200)
            rb_log("fchmodat dirfd=%ld raw=%s ag=%s mode=%lo flags=%lx pc=%lx lr=%lx",
                   r[0], raw ? raw : "(null)", ag ? ag : "(null)",
                   (unsigned long)r[2], (unsigned long)r[3],
                   (unsigned long)uc->uc_mcontext.pc,
                   (unsigned long)r[30]);
        if (ag && !strncmp(ag, "/proc/self/fd/", 14) && ag[14]) {
            /* Build #36 shape, now pinned by the shape log: AOSP
             * init's create_socket chmods through the socket fd
             * itself -- fchmodat(AT_FDCWD, "/proc/self/fd/9", 0666)
             * -- not through /dev/socket/<name>.  Translating that
             * into tree/proc/self/fd/9 ENOENTs and property_service
             * dies; the #35 dirfd-relative hypothesis was wrong.
             * Guest fd numbers are host fd numbers, so resolve the
             * fd: a bound unix socket reports its real host path via
             * getsockname and the mode can land there; anything else
             * passes through the host's own /proc/self/fd, which
             * names the same open file (openat/readlinkat already
             * treat the prefix this way). */
            long gfd = strtol(ag + 14, NULL, 10);
            struct sockaddr_un sa;
            socklen_t slen = sizeof(sa);
            long gr = HOST_CALL(__NR_getsockname, gfd, (long)&sa,
                                (long)&slen, 0, 0, 0);
            if (gr == 0 && sa.sun_family == AF_UNIX && sa.sun_path[0] == '/') {
                res = HOST_CALL(__NR_fchmodat, AT_FDCWD, (long)sa.sun_path,
                                r[2], 0, 0, 0);
                rb_log("fchmodat %s via getsockname %s -> %ld",
                       ag, sa.sun_path, res);
                if (res == -ENOENT)
                    res = 0;   /* bound socket, mode is not a gate */
            } else {
                res = HOST_CALL(__NR_fchmodat, AT_FDCWD, r[1], r[2], 0, 0, 0);
                rb_log("fchmodat %s host passthrough -> %ld", ag, res);
            }
        } else if (ag && rb_under_tree(ag, hpath, sizeof(hpath))) {
            res = HOST_CALL(__NR_fchmodat, AT_FDCWD, (long)hpath, r[2], 0, 0, 0);
            if (res == -ENOENT) {
                char alt[PATH_MAX_RB];
                if (rb_socket_fallback(ag, alt, sizeof(alt))) {
                    long r2 = HOST_CALL(__NR_fchmodat, AT_FDCWD, (long)alt, r[2], 0, 0, 0);
                    rb_log("fchmodat %s ENOENT, fallback %s -> %ld", ag, alt, r2);
                    if (r2 == 0)
                        res = 0;
                }
            }
        } else
            res = HOST_CALL(__NR_fchmodat, r[0], r[1], r[2], 0, 0, 0);
        if (res == -ENOENT &&
            ((ag && !strncmp(ag, "/dev/socket/", 12)) ||
             rb_is_bound_socket_base(base))) {
            /* init's create_socket only reaches fchmodat after a
             * successful bind, so the socket exists somewhere our
             * translation put it; the chmod target missing is our
             * path alignment, not a guest error.  The answered-0
             * test must not rely on the absolute /dev/socket/
             * prefix alone (Build #35: a dirfd-relative shape
             * slipped past it and property_service died) -- a
             * basename bind() already created is proof enough.
             * Try the two real locations first so the mode lands,
             * then answer 0 either way; ownership is already
             * virtualised the same way (fchownat answers 0). */
            char alt[PATH_MAX_RB];
            long r2 = -ENOENT, r3 = -ENOENT;
            if (base && snprintf(alt, sizeof(alt), "%s/dev/socket/%s",
                                 rb_tree, base) < (int)sizeof(alt))
                r2 = HOST_CALL(__NR_fchmodat, AT_FDCWD, (long)alt, r[2], 0, 0, 0);
            if (r2 != 0 && base && rb_socks_dir[0] &&
                snprintf(alt, sizeof(alt), "%s/%s.sock",
                         rb_socks_dir, base) < (int)sizeof(alt))
                r3 = HOST_CALL(__NR_fchmodat, AT_FDCWD, (long)alt, r[2], 0, 0, 0);
            rb_log("fchmodat %s ENOENT answered 0 (bound socket %s, tree->%ld socks->%ld)",
                   ag ? ag : (raw ? raw : "(null)"),
                   base ? base : "(null)", r2, r3);
            res = 0;
        }
        break;
    }
#endif
#ifdef __NR_utimensat
    case __NR_utimensat: {
        char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
        const char *ag = rb_abs_guest((const char *)r[1], gpath, sizeof(gpath));
        /* /proc/self/fd/N names the host's own open file (guest fd
         * numbers are host fd numbers); never translate it into the
         * tree -- same shape as the fchmodat fix above. */
        if (ag && !strncmp(ag, "/proc/self/fd/", 14))
            res = HOST_CALL(__NR_utimensat, AT_FDCWD, r[1], r[2], r[3], 0, 0);
        else if (ag && rb_under_tree(ag, hpath, sizeof(hpath)))
            res = HOST_CALL(__NR_utimensat, AT_FDCWD, (long)hpath, r[2], r[3], 0, 0);
        else
            res = HOST_CALL(__NR_utimensat, r[0], r[1], r[2], r[3], 0, 0);
        break;
    }
#endif
#ifdef __NR_close
    case __NR_close: {
        int fd = (int)r[0];
        if (fd == rb_log_fd && rb_log_fd != 2) {
            rb_log("guest close(rb_log_fd=%d) refused pc=%lx lr=%lx",
                   fd, (unsigned long)uc->uc_mcontext.pc,
                   (unsigned long)r[30]);
            res = 0;
            break;
        }
        if (fd >= 0 && fd < 4096 && rb_fd_kind[fd] == FD_BINDER)
            rb_binder_close(fd);
        if (fd >= 0 && fd < 4096 && rb_fd_attr[fd]) {
            /* proc attr write sink: commit what the guest wrote
             * (the kernel applies a setcon/setexeccon at write
             * time; close is our first chance to see the bytes,
             * and libselinux always closes before exec/return). */
            char buf[128];
            long n;
            unsigned char ak = rb_fd_attr[fd];
            rb_fd_attr[fd] = 0;
            HOST_CALL(__NR_lseek, fd, 0, SEEK_SET, 0, 0, 0);
            n = HOST_CALL(__NR_read, fd, (long)buf, (long)sizeof(buf), 0, 0, 0);
            if (n > 0)
                rb_attr_apply(ak, buf, (size_t)n);
            else if (n == 0)
                rb_attr_apply(ak, "", 0);
        }
        res = HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
        if (fd >= 0 && fd < 4096) rb_fd_state_clear(fd);
        if (fd >= 0 && fd < 4096) rb_fd_kind[fd] = FD_NONE;
        break;
    }
#endif
#ifdef __NR_brk
    case __NR_brk: {
        uintptr_t want = (uintptr_t)r[0];
        if (!rb_heap_cur) {
            void *p = (void *)HOST_CALL(__NR_mmap, (long)RB_HEAP_START,
                                        (long)(RB_HEAP_END - RB_HEAP_START), PROT_NONE,
                                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (p == MAP_FAILED) { res = -ENOMEM; break; }
            rb_heap_cur = RB_HEAP_START;
        }
        if (want == 0) { res = (long)rb_heap_cur; break; }
        if (want < RB_HEAP_START || want >= RB_HEAP_END) { res = (long)rb_heap_cur; break; }
        if (want > rb_heap_cur) {
            long m = HOST_CALL(__NR_mmap, (long)rb_heap_cur, (long)(want - rb_heap_cur),
                               PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            if (m < 0 && m > -4096) { res = (long)rb_heap_cur; break; }
        } else if (want < rb_heap_cur) {
            HOST_CALL(__NR_munmap, (long)want, (long)(rb_heap_cur - want), 0, 0, 0, 0);
        }
        rb_heap_cur = want;
        res = (long)want;
        break;
    }
#endif
#ifdef __NR_chdir
    case __NR_chdir: {
        char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
        const char *ag = rb_abs_guest((const char *)r[0], gpath, sizeof(gpath));
        if (ag) {
            snprintf(rb_guest_cwd, sizeof(rb_guest_cwd), "%s", ag);
            if (rb_under_tree(ag, hpath, sizeof(hpath)))
                HOST_CALL(__NR_chdir, (long)hpath, 0, 0, 0, 0, 0);
            res = 0;
        } else {
            res = -ENOENT;
        }
        break;
    }
#endif
#ifdef __NR_execveat
    case __NR_execveat: {
        const char *pp = (const char *)(uintptr_t)r[1];
        if (pp && pp[0] == '/') {
            r[0] = (greg_t)(uintptr_t)pp;
            r[1] = r[2];
            r[2] = r[3];
            /* fall through to execve */
        } else if ((r[4] & 0x1000) && (!pp || !pp[0])) {
            /* AT_EMPTY_PATH (fexecve): resolve through /proc/self/fd */
            char linkpath[64], hbuf[PATH_MAX_RB], gbuf[PATH_MAX_RB];
            static char execveat_path[PATH_MAX_RB];
            ssize_t n;
            snprintf(linkpath, sizeof(linkpath), "/proc/self/fd/%ld", r[0]);
            n = HOST_CALL(__NR_readlinkat, AT_FDCWD, (long)linkpath,
                          (long)hbuf, sizeof(hbuf) - 1, 0, 0);
            if (n <= 0) {
                hbuf[0] = 0;
            } else {
                hbuf[n] = 0;
            }
            if (n <= 0 || !rb_to_guest(hbuf, gbuf, sizeof(gbuf))) {
                res = -ENOENT;
                break;
            }
            snprintf(execveat_path, sizeof(execveat_path), "%s", gbuf);
            r[0] = (greg_t)(uintptr_t)execveat_path;
            r[1] = r[2];
            r[2] = r[3];
            /* fall through to execve */
        } else {
            res = -ENOSYS;
            break;
        }
    }
    /* fall through */
#endif
#ifdef __NR_execve
    case __NR_execve: {
        const char *path = (const char *)r[0];
        char **gargv = (char **)r[1];
        char **genvp = (char **)r[2];
        char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
        const char *ag = rb_abs_guest(path, gpath, sizeof(gpath));
        struct rb_loaded img;
        int argc = 0, envc = 0;
        char **hargv, **henvp;
        uintptr_t stack_top, sp;
        if (!ag || !rb_under_tree(ag, hpath, sizeof(hpath))) { res = -ENOENT; break; }
        while (gargv && gargv[argc]) argc++;
        while (genvp && genvp[envc]) envc++;
        hargv = calloc(argc + 1, sizeof(char *));
        henvp = calloc(envc + 1, sizeof(char *));
        for (int i = 0; i < argc; i++) hargv[i] = strdup(gargv[i]);
        for (int i = 0; i < envc; i++) henvp[i] = strdup(genvp[i]);
        /* ART zygote must relocate the system boot image for ASLR
         * (Runtime::ShouldRelocate defaults true; image_space.cc
         * CreateBootImage Step 2.b): on a fresh /data there is no
         * cached relocated image, so zygote execs patchoat — a
         * 32-bit ELF in 8.0 images, which rbself can never run
         * natively (diag8new7: ELF class 1, then imageless fallback
         * and SIGSEGV addr 0).  -Xnorelocate (parsed_options.cc)
         * makes ART load /system/framework/boot.art directly at its
         * compiled base (Step 2.a), skipping patchoat entirely; we
         * give up the ASLR randomization, which is meaningless under
         * rbself anyway.  Gate on --start-system-server so Dalvik-era
         * guests (1.1/2.3.3 app_process, which would not know the ART
         * option) are untouched.
         *
         * Placement matters: app_main.cpp sends only the leading
         * '-'-args (up to the first non-'-' "parent dir" argument)
         * to the VM; anything appended at the end becomes a
         * ZygoteInit Java argument and ART never sees it (diag8new8:
         * injected-but-ignored, still relocated).  Insert at
         * argv[1], inside the VM-option region. */
        if (ag && strstr(ag, "app_process64")) {
            int has_zygote = 0, has_sss = 0, has_reloc = 0;
            for (int i = 0; i < argc; i++) {
                if (!strcmp(hargv[i], "-Xzygote")) has_zygote = 1;
                else if (!strcmp(hargv[i], "--start-system-server")) has_sss = 1;
                else if (!strcmp(hargv[i], "-Xrelocate") ||
                         !strcmp(hargv[i], "-Xnorelocate")) has_reloc = 1;
            }
            if (has_zygote && has_sss && !has_reloc) {
                char **na = realloc(hargv, (argc + 2) * sizeof(char *));
                if (na) {
                    hargv = na;
                    /* insert at argv[1]: inside app_main's
                     * leading-dash VM-option region (see above) */
                    memmove(&hargv[2], &hargv[1], argc * sizeof(char *));
                    hargv[1] = strdup("-Xnorelocate");
                    argc++;
                    rb_log("execve %s: injected -Xnorelocate at argv[1] (skip patchoat relocate)",
                           ag);
                }
            }
        }
        /* Fork-on-exec: each guest process becomes its own host
         * process (distinct pid for binderd, fresh address space for
         * the load).  The parent thread then exits (thread exit only
         * — other guest threads are other "processes" only until
         * they exec themselves).  Fork failure falls back to the
         * original in-place load. */
        /* Raw getpid/getppid only here: libc getpid reads the pid
         * cached in host TLS, and the handler runs on the host TLS
         * saved at startup -- copied across raw forks, it still
         * names init, so parent_pid came out as init's pid, the
         * child's real ppid never matched, and the child exited
         * 127 while the stub's wait4 got ECHILD (exit 70).
         *
         * The ECHILD itself, though, was neither getpid nor the
         * SIGCHLD disposition: aarch64 has no fork syscall, 220 is
         * clone, and clone's flags low byte is the child's exit
         * signal.  flags=0 meant "no exit signal", and a plain
         * wait4 on such a child returns ECHILD while it is still
         * alive (verified on Linux: clone(0) child waitpid ->
         * ECHILD, waitpid(__WALL) -> status; clone(SIGCHLD)
         * child waits normally).  That is exactly Build #43/#44:
         * entry/load logs from children whose stubs had already
         * exited 70, 105x status 70, four restart rounds, critical
         * panic.  Pass SIGCHLD as the exit signal -- that is what
         * libc fork does -- and the supervisor also waits __WALL.
         *
         * SIGCHLD to SIG_DFL before the clone as well, raw
         * rt_sigaction (134) with the old disposition logged: a
         * guest SIG_IGN/SA_NOCLDWAIT inherited by the stub would
         * auto-reap the child before wait4 sees it, and the child
         * must not inherit SIG_IGN across its exec either.  Kernel
         * sigaction layout here is 32 bytes (handler/flags/
         * restorer/mask, mask at +24 -- same shape the rt_sigaction
         * trap case above copies); all-zero is SIG_DFL. */
        long parent_pid = HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0);
        {
            unsigned char act[32], old[32];
            memset(act, 0, sizeof(act));
            memset(old, 0, sizeof(old));
            long sr = HOST_CALL(134 /* rt_sigaction */, SIGCHLD,
                                (long)act, (long)old, 8, 0, 0);
            rb_log("execve %s: SIGCHLD raw rt_sigaction -> %ld, old handler=%lx flags=%lx",
                   ag, sr,
                   (unsigned long)*(uintptr_t *)(old + 0),
                   (unsigned long)*(uintptr_t *)(old + 8));
        }
        long pid = HOST_CALL(220 /* clone: aarch64 has no fork */, SIGCHLD, 0, 0, 0, 0, 0);
        if (pid == 0) {
            /* child: new guest process.  PDEATHSIG SIGKILL ties us to
             * the supervisor stub: SIGKILL/SIGSTOP cannot be forwarded,
             * so init kill -9 on the recorded pid must not orphan us.
             * Guest prctl PDEATHSIG is faked in the trap handler so it
             * cannot overwrite this. */
            HOST_CALL(__NR_prctl, 1 /* PR_SET_PDEATHSIG */, SIGKILL, 0, 0, 0, 0);
            {
                long ppid = HOST_CALL(__NR_getppid, 0, 0, 0, 0, 0, 0);
                if (ppid != parent_pid) {
                    rb_log("execve %s: child ppid=%ld != parent_pid=%ld; exit 127",
                           ag, ppid, parent_pid);
                    HOST_CALL(__NR_exit_group, 127, 0, 0, 0, 0, 0);
                    _exit(127);
                }
            }
            /* 8.0 服務集體 abort 但訊息無處可去（diag 20261227-1442：
             * logd 自己第一輪 abort、logcat 全空）：bionic abort 與
             * LOG(FATAL) 寫 fd 2，init 早把 /dev/null dup 上去。
             * exec 子進程把 fd 2 接回 rb_log_fd（init.out），abort
             * 訊息直接現形；客體之後 dup2 /dev/null 蓋 fd2 在 dup
             * trap 一併改道。 */
            if (rb_log_fd != 2)
                HOST_CALL(__NR_dup3, rb_log_fd, 2, 0, 0, 0, 0);
            rb_binder_after_fork_exec();
            rb_hstk_owner = 0;   /* handler stack lock is per-process state */
            rb_hstk_owner_pid = 0;
            rb_hstk_depth = 0;
            rb_vthreads_reset(); /* exec: altstack/tid_addr do not survive */
            rb_host_tid = HOST_CALL(__NR_gettid, 0, 0, 0, 0, 0, 0); /* child main thread owns host altstack; done: reasserts it */
            memset(rb_fd_kind, 0, sizeof(rb_fd_kind));
            memset(rb_fd_attr, 0, sizeof(rb_fd_attr));
            rb_vpn_fd_reset_all();
            HOST_CALL(__NR_munmap, (long)GUEST_BASE, (long)(GUEST_END - GUEST_BASE), 0, 0, 0, 0);
            HOST_CALL(__NR_munmap, (long)RB_EXEC_LO, (long)(RB_EXEC_HI - RB_EXEC_LO), 0, 0, 0, 0);
            rb_arena_next = ARENA_START;
            rb_stack_next = STACK_START;
            rb_exact_res_reset(); /* parent's low reservations are not the child's */
            memset(rb_chain_target, 0, sizeof(rb_chain_target));
            if (!rb_load_program(hpath, &img)) {
                rb_log("execve %s: child load failed -> exit_group(127)", ag);
                HOST_CALL(__NR_exit_group, 127, 0, 0, 0, 0, 0);
                _exit(127);
            }
            rb_remember_argv(argc, hargv);
            rb_apply_exec_ctx();
            rb_cap_exec();
            rb_ids_put();
            stack_top = rb_new_stack();
            sp = rb_setup_stack(stack_top, &img, argc, hargv, henvp, envc, ag);
            memset(r, 0, 31 * sizeof(greg_t));
            r[0] = argc;
            uc->uc_mcontext.pc = img.has_interp ? img.interp_entry : img.entry;
            uc->uc_mcontext.sp = sp;
            r[1] = (greg_t)(sp + sizeof(uintptr_t));
            r[2] = (greg_t)(sp + sizeof(uintptr_t) + (argc + 1) * sizeof(uintptr_t));
            rb_log("execve %s -> entry %lx (interp %d) [forked pid %d]",
                   ag, (unsigned long)uc->uc_mcontext.pc, img.has_interp,
                   (int)HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0));
            saved_tpidr = 0;   /* fresh program: kernel would give 0 */
            rb_last_tpidr = 0;
            rb_last_tpidr_pid = 0;
            rb_tls_log_count = 0;
            goto done;         /* sigreturn in the child */
        }
        if (pid > 0) {
            /* Parent: stay as supervisor stub (see rb_exec_supervise).
             * The pid init/zygote recorded is this one, so its
             * lifetime and death must mirror the real child's --
             * exiting(0) here made 8.0 init restart every service
             * four times and panic on critical servicemanager.
             * Redirect the trapped context to the stub on a fresh
             * stack with host TLS; goto done releases the handler
             * stack lock via the trampoline first. */
            rb_log("execve %s forked child pid=%ld; parent pid=%d supervising",
                   ag, pid, (int)parent_pid);
            memset(r, 0, 31 * sizeof(greg_t));
            r[0] = (greg_t)pid;
            uc->uc_mcontext.pc = (greg_t)(uintptr_t)rb_exec_supervise;
            uc->uc_mcontext.sp = rb_new_stack();
            saved_tpidr = rb_host_tpidr;
            goto done;
        }
        if (!rb_load_program(hpath, &img)) { res = -ENOEXEC; break; }
        rb_remember_argv(argc, hargv);
            rb_apply_exec_ctx();
            rb_cap_exec();
            rb_ids_put();
        memset(rb_fd_kind, 0, sizeof(rb_fd_kind));
        memset(rb_fd_attr, 0, sizeof(rb_fd_attr));
        rb_vpn_fd_reset_all();
        /* In-place exec fallback: kernel exec would kill the other
         * threads and clear altstack/tid_addr; reset the records
         * to match (surviving threads re-register on next use). */
        rb_vthreads_reset();
        rb_exact_res_reset();
        memset(rb_chain_target, 0, sizeof(rb_chain_target));
        stack_top = rb_new_stack();
        sp = rb_setup_stack(stack_top, &img, argc, hargv, henvp, envc, ag);
        /* rewrite the trapped context into a fresh program entry */
        memset(r, 0, 31 * sizeof(greg_t));
        r[0] = argc;
        uc->uc_mcontext.pc = img.has_interp ? img.interp_entry : img.entry;
        uc->uc_mcontext.sp = sp;
        /* x1=argv, x2=envp: points into the new stack block (after argc) */
        r[1] = (greg_t)(sp + sizeof(uintptr_t));
        r[2] = (greg_t)(sp + sizeof(uintptr_t) + (argc + 1) * sizeof(uintptr_t));
        rb_log("execve %s -> entry %lx (interp %d)", ag, (unsigned long)uc->uc_mcontext.pc, img.has_interp);
        /* Same fresh-program TLS state as the fork path: without this
         * the new image starts on the old program's TCB (which the
         * reload may have unmapped) instead of kernel-given 0. */
        saved_tpidr = 0;
        rb_last_tpidr = 0;
        rb_last_tpidr_pid = 0;
        rb_tls_log_count = 0;
        goto done;   /* sigreturn with rewritten regs */
    }
#endif
#ifdef __NR_ioctl
    case __NR_ioctl: {
        int fd = (int)r[0];
        unsigned long req = (unsigned long)r[1];
        unsigned char kind = (fd >= 0 && fd < 4096) ? rb_fd_kind[fd] : FD_NONE;
        if (kind == FD_ASHMEM || ((req >> 8) & 0xff) == 0x77) {
            /* ASHMEM_SET_NAME  _IOW(0x77, 1, char[256]) = 0x41007701
             * ASHMEM_SET_SIZE  _IOW(0x77, 3, size_t)      = 0x40087703
             * ASHMEM_GET_SIZE  _IOR(0x77, 4, size_t)      = 0x80087704
             * The old 0x40087700/0x80087702 constants (nr 0/2) were
             * wrong: real SET_SIZE fell into the no-op branch and an
             * absorbed create_region left a 0-byte memfd. */
            if (rb_ashmem_watch_left > 0) {
                rb_ashmem_watch_left--;
                rb_log("ioctl ashmem fd=%d kind=%d req=%lx arg=%lx (diag watch)",
                       fd, kind, req, (unsigned long)r[2]);
            }
            if (req == 0x40087703UL) {   /* ASHMEM_SET_SIZE */
                res = HOST_CALL(__NR_ftruncate, fd, r[2], 0, 0, 0, 0);
            } else if (req == 0x80087704UL) {   /* ASHMEM_GET_SIZE */
                struct stat st;
                if (fstat(fd, &st) == 0) {
                    *(size_t *)r[2] = (size_t)st.st_size;
                    res = 0;
                } else res = -EFAULT;
            } else {
                res = 0;   /* SET_NAME / GET_NAME / PIN / UNPIN / SET_PROT_MASK: no-ops for a memfd */
                if (req == 0x41007701UL)   /* ASHMEM_SET_NAME */
                    rb_log("ioctl ashmem SET_NAME fd=%d kind=%d -> 0 (diag0843 ENOTTY watch)", fd, kind);
                if (req == 0x41007701UL) {   /* diag: the name identifies the MemMap owner */
                    static int ashmem_name_left = 400;
                    if (ashmem_name_left > 0 && r[2]) {
                        char nm[64] = { 0 };
                        long pn = rb_peek((uintptr_t)r[2], nm, sizeof(nm) - 1);
                        if (pn > 0) {
                            nm[pn] = 0;
                            ashmem_name_left--;
                            rb_log("ashmem-name pid=%d fd=%d name=%s",
                                   (int)HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0), fd, nm);
                        }
                    }
                }
            }
        } else if (kind == FD_BINDER) {
            int br = rb_binder_ioctl(fd, req, (void *)(uintptr_t)r[2]);
            res = (br < 0) ? -(long)errno : 0;
        } else if (kind == FD_TUN &&
                   (((uint32_t)req >> 8) == 0x400454 ||
                    ((uint32_t)req >> 8) == 0x800454) &&
                   (req & 0xff) >= 200 && (req & 0xff) <= 216) {
            /* TUNSETIFF 0x400454ca / TUNGETIFF 0x800454d2 / others no-op */
            if ((uint32_t)req == 0x400454ca)
                res = rb_tun_setiff(fd, (void *)(uintptr_t)r[2]);
            else if ((uint32_t)req == 0x800454d2)
                res = rb_tun_getiff(fd, (void *)(uintptr_t)r[2]);
            else
                res = 0;
        } else if (rb_vpn_dir[0] &&
                   rb_vpn_iface_ioctl(fd, (unsigned)req,
                                      (uintptr_t)r[2], &res)) {
            /* tun* iface ioctls handled */
        } else {
            res = HOST_CALL(__NR_ioctl, r[0], r[1], r[2], 0, 0, 0);
        }
        break;
    }
#endif
#ifdef __NR_mmap
    case __NR_mmap: {
        uintptr_t addr = (uintptr_t)r[0];
        size_t len = (size_t)r[1];
        long prot = r[2], flags = r[3];
        int fd = (int)r[4];
        long off = r[5];
        bool exact_low = false;
        if (addr >= 0x10000 && addr < GUEST_BASE && len &&
            !(fd >= 0 && fd < 4096 && rb_fd_kind[fd] == FD_BINDER)) {
            /* ART reserves fixed heap spaces below the guest window
             * (non-moving space at 0x0ec00000, zygote space at
             * 0x60000000) with a specific-address mmap and no
             * MAP_FIXED (diag 20261228-0843: flags=0x22), then
             * CHECK-fails when the result differs.  0x0ec00000 sits
             * inside the RB_EXEC exclusion below, so the slide put
             * it in the arena (0x20172cb000) and zygote aborted
             * every restart cycle ("Failed to mmap at expected
             * address ... instead of 0x0ec00000"), taking
             * system_server and (via init.svc.zygote=stopping)
             * surfaceflinger with it.  Try the exact address with
             * MAP_FIXED_NOREPLACE first: never clobbers anything,
             * and on EEXIST we fall through to the old paths below
             * unchanged.  A free low address in the exec child is
             * outside every rbself mapping (guest image, arena,
             * heap and stacks all live at vectors >= GUEST_BASE;
             * host PIE/libs are high), and munmap outside the
             * arena is verbatim passthrough, so the result stays
             * consistent afterwards. */
            /* Guest MAP_FIXED fully inside a reservation we granted
             * (boot.oat segments into the PROT_NONE oat reservation,
             * diag8new9): the owner replaces its own pages, so honor
             * it verbatim — bookkeeping makes the clobber safe.
             * NOREPLACE here would fail EEXIST on our reservation
             * and the fallthrough slide would map oat code into the
             * arena while the header points at the reservation. */
            bool fixed_in_res = (flags & MAP_FIXED) &&
                                rb_exact_res_contains(addr, len);
            void *p;
            if (fixed_in_res) {
                p = (void *)HOST_CALL(__NR_mmap, (long)addr, len, prot,
                                      flags, fd, off);
            } else {
                p = (void *)HOST_CALL(__NR_mmap, (long)addr, len, prot,
                                      (flags & ~MAP_FIXED) | MAP_FIXED_NOREPLACE,
                                      fd, off);
            }
            if ((uintptr_t)p == addr) {
                res = (long)p;
                exact_low = true;
                if (!fixed_in_res) rb_exact_res_add(addr, len);
                rb_log("mmap: exact low%s addr=%lx len=%zu prot=%lx flags=%lx fd=%d -> %lx",
                       fixed_in_res ? " MAP_FIXED-in-reservation" : "",
                       (unsigned long)addr, len, (unsigned long)prot,
                       (unsigned long)flags, fd, (unsigned long)p);
            } else {
                /* Diag (zygote boot image reserve): log every refusal
                 * so the next capture shows WHICH fixed address ART
                 * wanted and why it fell back to relocation.  NOREPLACE
                 * fails with -EEXIST when the host process already has
                 * that range (its own boot image/heap live low too). */
                static int refused;
                if (refused < 300) {
                    refused++;
                    rb_log("mmap: exact-low refused addr=%lx len=%zu prot=%lx flags=%lx fd=%d -> %ld",
                           (unsigned long)addr, len, (unsigned long)prot,
                           (unsigned long)flags, fd, (long)p);
                }
            }
        }
        if (exact_low) {
            /* resolved above */
        } else if (fd >= 0 && fd < 4096 && rb_fd_kind[fd] == FD_BINDER) {
            void *ba = NULL;
            if (rb_binder_mmap(fd, len, &ba) && ba != (void *)-1) {
                res = (long)ba;
            } else {
                res = -ENOMEM;
            }
        } else if (addr >= GUEST_BASE && addr < GUEST_END) {
            /* Exact guest-window address (linker segment placement,
             * MAP_FIXED remaps): kernel semantics verbatim.  The
             * bump pointer is deliberately not advanced here — a
             * segment map inside an earlier reservation is already
             * accounted, and an explicit mapping above the bump
             * pointer is skipped by rb_arena_mmap_raw when the
             * bump reaches it, so the VA below it stays usable. */
            res = HOST_CALL(__NR_mmap, r[0], r[1], r[2], r[3], r[4], r[5]);
        } else if (flags & MAP_FIXED) {
            /* guest asked for an exact low address: slide into the arena */
            res = rb_arena_mmap_raw(len, prot,
                                    flags & ~(MAP_FIXED | MAP_FIXED_NOREPLACE),
                                    fd, off);
            if (addr >= 0x10000 && addr < GUEST_BASE) {
                static int slid;
                if (slid < 300) {
                    slid++;
                    rb_log("mmap: hint slid addr=%lx len=%zu prot=%lx flags=%lx fd=%d -> %lx",
                           (unsigned long)addr, len, (unsigned long)prot,
                           (unsigned long)flags, fd, (unsigned long)res);
                }
            }
        } else if (addr && !(addr >= RB_EXEC_LO && addr < RB_EXEC_HI)) {
            /* Explicit hint outside the window: let the kernel
             * choose, as it would natively.  If the result lands
             * in the arena (hint was an arena extent jemalloc is
             * reusing, or the kernel fell back into a hole), the
             * bump pointer may only move forward past it.  The old
             * code assigned rb_arena_next = p + len unconditionally,
             * rewinding the bump into live allocations whenever a
             * reused extent sat below it; the next NULL-hint mmap
             * then hit MAP_FIXED_NOREPLACE over a live VMA and the
             * guest saw -EEXIST from a call that cannot fail that
             * way natively. */
            void *p = (void *)HOST_CALL(__NR_mmap, r[0], r[1], r[2],
                                        r[3], r[4], r[5]);
            res = (long)p;
            if ((uintptr_t)p != addr && addr >= 0x10000 && addr < GUEST_BASE) {
                /* ART checks result == hint for its fixed reservations
                 * (boot image / heap spaces); a miss here is what turns
                 * into base-offset-delta and the patchoat detour. */
                static int missed;
                if (missed < 300) {
                    missed++;
                    rb_log("mmap: hint missed addr=%lx len=%zu prot=%lx flags=%lx fd=%d -> %lx",
                           (unsigned long)addr, len, (unsigned long)prot,
                           (unsigned long)flags, fd, (unsigned long)p);
                }
            }
            if ((uintptr_t)p >= ARENA_START && (uintptr_t)p < ARENA_END) {
                uintptr_t end = (uintptr_t)p +
                                ((len + 0xfff) & ~(uintptr_t)0xfff);
                if (end > (uintptr_t)p && end <= ARENA_END &&
                    end > rb_arena_next) {
                    rb_arena_next = end;
                } else if (end <= rb_arena_next) {
                    rb_log("mmap: explicit %lx+%zu in arena below "
                           "bump %lx, bump kept",
                           (unsigned long)p, len,
                           (unsigned long)rb_arena_next);
                }
            }
        } else {
            /* NULL hint, or a hint into the low exec range (the
             * static image's own layout; the kernel would hand
             * back some unrelated high address): bump-allocate in
             * the arena, skipping occupied ranges instead of
             * failing the guest with -EEXIST. */
            res = rb_arena_mmap_raw(len, prot, flags & ~MAP_FIXED,
                                    fd, off);
        }
        if (fd < 0 || res < 0)
            rb_log("mmap addr=%lx len=%zu prot=%lx flags=%lx fd=%d "
                   "off=%ld -> %lx errno=%ld arena_next=%lx pc=%lx lr=%lx",
                   (unsigned long)addr, len, (unsigned long)prot,
                   (unsigned long)flags, fd, off,
                   (unsigned long)res,
                   (res < 0 && res > -4096) ? -res : 0L,
                   (unsigned long)rb_arena_next,
                   (unsigned long)uc->uc_mcontext.pc,
                   (unsigned long)rb_trace[trace_slot].lr);
        if (fd >= 0 && fd < 4096 && rb_fd_kind[fd] == FD_PROPS) {
            rb_log("props: mmap fd=%d addr=%lx len=%zu prot=%lx flags=%lx "
                   "off=%ld -> %lx", fd, (unsigned long)addr, len,
                   (unsigned long)prot, (unsigned long)flags, off,
                   (unsigned long)res);
            rb_props_log_header("at mmap", fd);
        }
        break;
    }
#endif
#ifdef __NR_ftruncate
    case __NR_ftruncate: {
        /* Trapped only so property-area sizing is visible: bionic's
         * map_prop_area_rw ftruncates to PA_SIZE before mmap; if that
         * call never appears, area_init took another path.  Semantics
         * are plain pass-through. */
        res = HOST_CALL(__NR_ftruncate, r[0], r[1], 0, 0, 0, 0);
        if (r[0] >= 0 && r[0] < 4096 && rb_fd_kind[r[0]] == FD_PROPS) {
            rb_log("props: ftruncate fd=%ld len=%ld -> %ld", r[0], r[1], res);
            rb_props_log_header("after ftruncate", r[0]);
        }
        break;
    }
#endif
    /* virtual identities */
#ifdef __NR_getuid
    case __NR_getuid: res = v_uid; break;
#endif
#ifdef __NR_geteuid
    case __NR_geteuid: res = v_euid; break;
#endif
#ifdef __NR_getgid
    case __NR_getgid: res = v_gid; break;
#endif
#ifdef __NR_getegid
    case __NR_getegid: res = v_egid; break;
#endif
#ifdef __NR_setuid
    case __NR_setuid: {
        uid_t u = (uid_t)r[0], oe = v_euid;
        if (rb_uid_priv()) { v_uid = v_euid = v_suid = u; }
        else if (u == v_uid || u == v_suid) { v_euid = u; }
        else { res = -EPERM; break; }
        rb_cap_on_euid_change(oe, v_euid);
        rb_fsuid = v_euid;
        rb_ids_put();
        res = 0;
        break;
    }
#endif
#ifdef __NR_setgid
    case __NR_setgid: {
        gid_t g = (gid_t)r[0];
        if (rb_gid_priv()) { v_gid = v_egid = v_sgid = g; }
        else if (g == v_gid || g == v_sgid) { v_egid = g; }
        else { res = -EPERM; break; }
        rb_fsgid = v_egid;
        rb_ids_put();
        res = 0;
        break;
    }
#endif
#ifdef __NR_setreuid
    case __NR_setreuid: {
        uid_t ru = r[0] == -1 ? v_uid : (uid_t)r[0];
        uid_t eu = r[1] == -1 ? v_euid : (uid_t)r[1];
        uid_t oe = v_euid;
        if (!rb_uid_priv()) {
            if ((r[0] != -1 && ru != v_uid && ru != v_euid) ||
                (r[1] != -1 && eu != v_uid && eu != v_euid && eu != v_suid)) {
                res = -EPERM; break;
            }
        }
        if (r[0] != -1 || (r[1] != -1 && eu != v_uid)) v_suid = eu;
        v_uid = ru; v_euid = eu;
        rb_cap_on_euid_change(oe, v_euid);
        rb_fsuid = v_euid;
        rb_ids_put();
        res = 0;
        break;
    }
#endif
#ifdef __NR_setregid
    case __NR_setregid: {
        gid_t rg = r[0] == -1 ? v_gid : (gid_t)r[0];
        gid_t eg = r[1] == -1 ? v_egid : (gid_t)r[1];
        if (!rb_gid_priv()) {
            if ((r[0] != -1 && rg != v_gid && rg != v_egid) ||
                (r[1] != -1 && eg != v_gid && eg != v_egid && eg != v_sgid)) {
                res = -EPERM; break;
            }
        }
        if (r[0] != -1 || (r[1] != -1 && eg != v_gid)) v_sgid = eg;
        v_gid = rg; v_egid = eg;
        rb_fsgid = v_egid;
        rb_ids_put();
        res = 0;
        break;
    }
#endif
#ifdef __NR_setresuid
    case __NR_setresuid: {
        uid_t ru = r[0] == -1 ? v_uid : (uid_t)r[0];
        uid_t eu = r[1] == -1 ? v_euid : (uid_t)r[1];
        uid_t su = r[2] == -1 ? v_suid : (uid_t)r[2];
        uid_t oe = v_euid;
        if (!rb_uid_priv()) {
            if ((r[0] != -1 && ru != v_uid && ru != v_euid) ||
                (r[1] != -1 && eu != v_uid && eu != v_euid) ||
                (r[2] != -1 && su != v_uid && su != v_euid && su != v_suid)) {
                res = -EPERM; break;
            }
        }
        if (r[0] != -1 || (r[1] != -1 && eu != v_uid)) su = eu;
        v_uid = ru; v_euid = eu; v_suid = su;
        rb_cap_on_euid_change(oe, v_euid);
        rb_fsuid = v_euid;
        rb_ids_put();
        res = 0;
        break;
    }
#endif
#ifdef __NR_setresgid
    case __NR_setresgid: {
        gid_t rg = r[0] == -1 ? v_gid : (gid_t)r[0];
        gid_t eg = r[1] == -1 ? v_egid : (gid_t)r[1];
        gid_t sg = r[2] == -1 ? v_sgid : (gid_t)r[2];
        if (!rb_gid_priv()) {
            if ((r[0] != -1 && rg != v_gid && rg != v_egid) ||
                (r[1] != -1 && eg != v_gid && eg != v_egid) ||
                (r[2] != -1 && sg != v_gid && sg != v_egid && sg != v_sgid)) {
                res = -EPERM; break;
            }
        }
        if (r[0] != -1 || (r[1] != -1 && eg != v_gid)) sg = eg;
        v_gid = rg; v_egid = eg; v_sgid = sg;
        rb_fsgid = v_egid;
        rb_ids_put();
        res = 0;
        break;
    }
#endif
#ifdef __NR_setgroups
    case __NR_setgroups: {
        /* Record the guest's supplementary groups instead of
         * dropping them: init sets them per service before exec,
         * and getgroups callers (zygote privilege drop checks,
         * native libraries) expect to read them back.  The host
         * app's own group list must never leak into the guest. */
        int sz = (int)r[0];
        const gid_t *list = (const gid_t *)(uintptr_t)r[1];
        int i;
        if (sz < 0) { res = -EINVAL; break; }
        if (sz > 0 && !list) { res = -EFAULT; break; }
        rb_groups_count = sz > 64 ? 64 : sz;
        for (i = 0; i < rb_groups_count; i++) rb_groups[i] = list[i];
        res = 0;
        break;
    }
#endif
    /* mount family: fake success (virtual mounts are stage 2) */
#ifdef __NR_mount
    case __NR_mount:
        rb_log("mount %s -> %s type=%s flags=%lx (fake ok) pc=%lx lr=%lx",
               (r[0] >= GUEST_BASE && r[0] < GUEST_END) ?
                   (const char *)r[0] : "(badptr)",
               (r[1] >= GUEST_BASE && r[1] < GUEST_END) ?
                   (const char *)r[1] : "(badptr)",
               (r[2] >= GUEST_BASE && r[2] < GUEST_END) ?
                   (const char *)r[2] : "(badptr)",
               (unsigned long)r[3],
               (unsigned long)uc->uc_mcontext.pc,
               (unsigned long)r[30]);
        res = 0; break;
#endif
#ifdef __NR_umount2
    case __NR_umount2: res = 0; break;
#endif
#ifdef __NR_pivot_root
    case __NR_pivot_root:
        rb_log("pivot_root (fake ok) pid=%d pc=%lx",
               (int)HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0),
               (unsigned long)uc->uc_mcontext.pc);
        res = 0; break;
#endif
#ifdef __NR_unshare
    case __NR_unshare: res = 0; break;
#endif
#ifdef __NR_setns
    case __NR_setns: res = 0; break;
#endif
#ifdef __NR_chroot
    case __NR_chroot:
        /* minijail_enter dies on chroot failure (diag 20261228-0115:
         * mediaextractor abort loop inside SetUpMinijail).  Fake
         * success like pivot_root/mount above: the guest root is
         * already the host-side tree mapping; a real chroot would
         * only break every later absolute path. */
        rb_log("chroot %s (fake ok) pid=%d pc=%lx",
               (r[0] >= GUEST_BASE && r[0] < GUEST_END) ?
                   (const char *)r[0] : "(badptr)",
               (int)HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0),
               (unsigned long)uc->uc_mcontext.pc);
        res = 0; break;
#endif

    /* sockets: unix paths re-rooted, abstract namespaced */
#ifdef __NR_bind
    case __NR_bind:
    case __NR_connect: {
        struct sockaddr_un out;
        socklen_t outlen = 0;
        long hr;
        /* Silent selinux/uevent netlink fakes (see __NR_socket):
         * their "bind" to a netlink group is a no-op success. */
        if (r[0] >= 0 && r[0] < 4096 && rb_fd_kind[r[0]] == FD_SELINUX_NL) {
            res = 0;
            break;
        }
        /* 假 NETLINK_ROUTE/GENERIC：bind 記 pid、connect 吞掉。 */
        if (r[0] >= 0 && r[0] < 4096 && rb_fd_kind[r[0]] == FD_NETLINK) {
            if (r[1] && r[2] >= 8) {
                uint32_t pid = *(const uint32_t *)((const char *)(uintptr_t)r[1] + 4);

                if (pid) rb_fd_nlpid[r[0]] = pid;
            }
            res = 0;
            break;
        }
        /* VPN 資料面：connect 的 inet 目的地在 VPN 路由內 → 改送
         * radiod 代理埠，連完還原 guest sockaddr（可能被重用）。 */
        if (nr == __NR_connect && rb_vpn_dir[0] && r[0] >= 0 && r[0] < 4096 &&
            r[1] && r[2] >= (long)sizeof(sa_family_t)) {
            unsigned short fam = *(const unsigned short *)(uintptr_t)r[1];

            if (fam == AF_INET || fam == AF_INET6) {
                char saved[sizeof(struct sockaddr_in6)];
                socklen_t sl = r[2] > (long)sizeof(saved)
                                   ? (socklen_t)sizeof(saved)
                                   : (socklen_t)r[2];
                int rr;

                memcpy(saved, (const void *)(uintptr_t)r[1], sl);
                rr = rb_vpn_route_inet((int)r[0], (void *)(uintptr_t)r[1],
                                       (size_t)r[2]);
                if (rr == 1) {
                    res = HOST_CALL(__NR_connect, r[0], r[1], r[2], 0, 0, 0);
                    memcpy((void *)(uintptr_t)r[1], saved, sl);
                    break;
                }
                if (rr < 0) {
                    res = rr;
                    break;
                }
            }
        }
        hr = rb_unix_addr(nr, r[0], (const void *)(uintptr_t)r[1], r[2], &out, &outlen);
        res = (hr == RB_PASS) ? HOST_CALL(nr, r[0], r[1], r[2], 0, 0, 0) : hr;
        if (nr == __NR_connect && r[0] >= 0 && r[0] < 4096 && r[1]) {
            const struct sockaddr_un *gsa = (const struct sockaddr_un *)(uintptr_t)r[1];
            const char *tag = NULL; int kind = FD_NONE;
            if (gsa->sun_family == AF_UNIX && gsa->sun_path[0] == '/') {
                if (!strcmp(gsa->sun_path, "/dev/socket/logdw")) { tag = "logdw"; kind = FD_LOGDW; }
                else if (!strcmp(gsa->sun_path, "/dev/socket/tombstoned")) { tag = "tombstoned"; kind = FD_TOMBSTONED; }
            }
            if (tag) {
                rb_log("connect %s fd=%ld -> %ld host=%s", tag, r[0], res,
                       hr == 1 ? out.sun_path : "(pass)");
                rb_fd_kind[r[0]] = kind;
                if (res < 0) {
                    /* Sink: tombstoned/logd died first round, guest
                     * never writes and abort msg vanishes (Build51).
                     * Socketpair in place of fd; writes trapped and
                     * dumped to init.out. */
                    int type = SOCK_STREAM; socklen_t tl = sizeof(type);
                    int sv[2];
                    HOST_CALL(__NR_getsockopt, r[0], SOL_SOCKET, SO_TYPE, (long)&type, (long)&tl, 0);
                    if (HOST_CALL(__NR_socketpair, AF_UNIX, (type & 0xf) | SOCK_CLOEXEC, 0, (long)sv, 0, 0) == 0) {
                        HOST_CALL(__NR_dup3, sv[0], r[0], 0, 0, 0, 0);
                        HOST_CALL(__NR_close, sv[0], 0, 0, 0, 0, 0);
                        rb_fd_peer[r[0]] = sv[1] + 1;
                        rb_fd_kind[r[0]] = kind;
                        rb_log("connect %s failed %ld: sink installed fd=%ld", tag, res, r[0]);
                        res = 0;
                    }
                }
            }
        }
        break;
    }
#endif
#ifdef __NR_getsockname
    case __NR_getsockname:
    case __NR_getpeername: {
        if (nr == __NR_getsockname && r[0] >= 0 && r[0] < 4096 &&
            rb_fd_kind[r[0]] == FD_NETLINK) {
            if (!r[1] || !r[2]) {
                res = -EFAULT;
            } else if (*(socklen_t *)(uintptr_t)r[2] < 12) {
                res = -EINVAL;
            } else {
                unsigned char *sa = (unsigned char *)(uintptr_t)r[1];

                memset(sa, 0, 12);
                *(unsigned short *)sa = 16;   /* AF_NETLINK */
                *(uint32_t *)(sa + 4) = rb_fd_nlpid[r[0]];
                *(socklen_t *)(uintptr_t)r[2] = 12;
                res = 0;
            }
            break;
        }
        res = HOST_CALL(nr, r[0], r[1], r[2], 0, 0, 0);
        if (res == 0 && r[1] && r[2] &&
            *(socklen_t *)(uintptr_t)r[2] > (socklen_t)sizeof(sa_family_t))
            rb_sockaddr_to_guest((struct sockaddr_un *)(uintptr_t)r[1],
                                 (socklen_t *)(uintptr_t)r[2]);
        if (res == 0 && rb_vpn_dir[0] && r[1] && r[2])
            /* 代理埠 → 真實對端（getpeername 的 App 靠這個認人）。 */
            rb_vpn_restore_inet((void *)(uintptr_t)r[1],
                                *(socklen_t *)(uintptr_t)r[2]);
        break;
    }
#endif
    /* ownership virtualization */
#ifdef __NR_fstat
    case __NR_fstat: {
        res = HOST_CALL(__NR_fstat, r[0], r[1], 0, 0, 0, 0);
        if (res == 0) {
            struct stat *st = (struct stat *)(uintptr_t)r[1];
            rb_fix_owner(&st->st_uid, &st->st_gid, NULL, (int)r[0]);
            rb_ashmem_stat_fix((int)r[0], st);
            if (r[0] >= 0 && r[0] < 4096 && rb_fd_kind[r[0]] == FD_PROPS)
                rb_log("props: fstat fd=%ld size=%lld mode=%o", r[0],
                       (long long)st->st_size, (unsigned)st->st_mode);
        }
        break;
    }
#endif
#ifdef __NR_fchown
    case __NR_fchown:
        rb_own_set_fd((int)r[0], (uid_t)r[1], (gid_t)r[2]);
        res = 0;
        break;
#endif
#ifdef __NR_fchownat
    case __NR_fchownat: {
        char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
        const char *ag = rb_abs_guest_at(r[0], (const char *)(uintptr_t)r[1], gpath, sizeof(gpath));
        if (ag && rb_under_tree(ag, hpath, sizeof(hpath)))
            rb_own_set_path(hpath, (r[4] & AT_SYMLINK_NOFOLLOW) != 0,
                            (uid_t)r[2], (gid_t)r[3]);
        res = 0;
        break;
    }
#endif
    /* identity leftovers */
#ifdef __NR_getresuid
    case __NR_getresuid:
        if (r[0]) *(uid_t *)(uintptr_t)r[0] = v_uid;
        if (r[1]) *(uid_t *)(uintptr_t)r[1] = v_euid;
        if (r[2]) *(uid_t *)(uintptr_t)r[2] = v_suid;
        res = 0;
        break;
#endif
#ifdef __NR_getresgid
    case __NR_getresgid:
        if (r[0]) *(gid_t *)(uintptr_t)r[0] = v_gid;
        if (r[1]) *(gid_t *)(uintptr_t)r[1] = v_egid;
        if (r[2]) *(gid_t *)(uintptr_t)r[2] = v_sgid;
        res = 0;
        break;
#endif
#ifdef __NR_getgroups
    case __NR_getgroups: {
        int sz = (int)r[0];
        gid_t *list = (gid_t *)(uintptr_t)r[1];
        int i;
        if (!list || sz == 0) { res = rb_groups_count; break; }
        if (sz < rb_groups_count) { res = -EINVAL; break; }
        for (i = 0; i < rb_groups_count; i++) list[i] = rb_groups[i];
        res = rb_groups_count;
        break;
    }
#endif
#ifdef __NR_setfsuid
    case __NR_setfsuid: {
        long old = rb_fsuid;
        if ((uid_t)r[0] == v_euid || (uid_t)r[0] == rb_fsuid || rb_uid_priv())
            rb_fsuid = (uid_t)r[0];
        res = old;
        break;
    }
#endif
#ifdef __NR_setfsgid
    case __NR_setfsgid: {
        long old = rb_fsgid;
        if ((gid_t)r[0] == v_egid || (gid_t)r[0] == rb_fsgid || rb_gid_priv())
            rb_fsgid = (gid_t)r[0];
        res = old;
        break;
    }
#endif
    /* capability / seccomp / prctl fakes: guest filters and cap drops
     * must never reach the host process. */
#ifdef __NR_capget
    case __NR_capget: {
        unsigned int *hdr = (unsigned int *)(uintptr_t)r[0];
        unsigned int *data = (unsigned int *)(uintptr_t)r[1];
        unsigned int ver;
        int nsets, i;
        if (!hdr || !data) { res = -EFAULT; break; }
        ver = hdr[0];
        if (ver == 0x20080522u) nsets = 2;
        else if (ver == 0x20000830u || ver == 0x19980330u) nsets = 1;
        else { res = -EINVAL; break; }
        for (i = 0; i < nsets; i++) {
            data[i * 3 + 0] = rb_cap_eff[i];
            data[i * 3 + 1] = rb_cap_perm[i];
            data[i * 3 + 2] = rb_cap_inh[i];
        }
        res = 0;
        break;
    }
#endif
#ifdef __NR_capset
    case __NR_capset: {
        unsigned int *hdr = (unsigned int *)(uintptr_t)r[0];
        unsigned int *data = (unsigned int *)(uintptr_t)r[1];
        unsigned int ver, nperm[2] = {0, 0}, ninh[2] = {0, 0};
        int nsets, i, bad = 0;
        if (!hdr || !data) { res = -EFAULT; break; }
        ver = hdr[0];
        if (ver == 0x20080522u) nsets = 2;
        else if (ver == 0x20000830u || ver == 0x19980330u) nsets = 1;
        else { res = -EINVAL; break; }
        for (i = 0; i < nsets; i++) {
            nperm[i] = data[i * 3 + 1];
            ninh[i] = data[i * 3 + 2];
        }
        for (i = 0; i < nsets; i++) {
            if (nperm[i] & ~rb_cap_bset[i]) bad = 1;
            if (!rb_cap_eff_has(RB_CAP_SETPCAP)) {
                if (nperm[i] & ~rb_cap_perm[i]) bad = 1;
                if (ninh[i] & ~(rb_cap_inh[i] | rb_cap_perm[i])) bad = 1;
            }
        }
        if (bad) {
            /* 代答成功（diag 20261227-1629：logd drop_privs capset
             * 吃 EPERM -> "failed to set CAP_SETGID, CAP_SYSLOG or
             * CAP_AUDIT_CONTROL" exit 255，logcat 全空）。perm 被
             * setuid/exec 清掉是我們 cap 模型的漏（init 8.0 用
             * PR_SET_SECUREBITS SECBIT_KEEP_CAPS 保 perm，見 prctl
             * 27/28 修復），不是客體越權：請求的 caps 本來就是
             * rc capabilities 給它的。把 perm/bset 補到請求形狀
             * 再照常套用，capget 之後讀回一致。入誌留判準。 */
            rb_log("capset forgive pid=%d euid=%u perm=%x,%x -> req perm=%x,%x eff=%x,%x inh=%x,%x bset=%x,%x",
                   (int)HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0),
                   (unsigned)v_euid, rb_cap_perm[0], rb_cap_perm[1],
                   nperm[0], nperm[1], data[0], nsets > 1 ? data[3] : 0,
                   ninh[0], ninh[1], rb_cap_bset[0], rb_cap_bset[1]);
            for (i = 0; i < nsets; i++) {
                rb_cap_perm[i] |= nperm[i];
                rb_cap_bset[i] |= nperm[i];
                rb_cap_inh[i] |= ninh[i];
            }
        }
        for (i = 0; i < nsets; i++) {
            rb_cap_perm[i] = nperm[i];
            rb_cap_inh[i] = ninh[i];
            rb_cap_eff[i] = data[i * 3 + 0] & nperm[i];
            rb_cap_amb[i] &= nperm[i] & ninh[i];
        }
        res = 0;
        break;
    }
#endif
#ifdef __NR_prctl
    case __NR_prctl: {
        long opt = r[0];
        if (opt == 15) {                                                    /* PR_SET_NAME: diag */
            /* ART names every managed thread it attaches (daemon
             * threads included) through here; the name at the last
             * trap before a pc=0 thread-entry fault (diag8new13
             * zygote) identifies the faulting thread outright. */
            static int name_log_left = 512;
            if (name_log_left > 0) {
                char nm[16];
                long pn = r[1] ? rb_peek((uintptr_t)r[1], nm, 15) : -1;
                if (pn > 0) {
                    nm[pn] = 0;
                    name_log_left--;
                    rb_log("thread-name pid=%d tid=%d name=%s pc=%lx",
                           (int)HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0),
                           (int)HOST_CALL(__NR_gettid, 0, 0, 0, 0, 0, 0),
                           nm, (unsigned long)uc->uc_mcontext.pc);
                }
            }
            res = HOST_CALL(__NR_prctl, r[0], r[1], r[2], r[3], r[4], 0);
        }
        else if (opt == 1) { rb_fake_pdeathsig = (int)r[1]; res = 0; }           /* SET_PDEATHSIG: host one is supervisor's */
        else if (opt == 2) { if (r[1]) *(int *)(uintptr_t)r[1] = rb_fake_pdeathsig; res = 0; }
        else if (opt == 8) { /* SET_KEEPCAPS: same bit as securebits */
            rb_keepcaps = r[1] != 0;
            if (rb_keepcaps) rb_securebits |= 16u; else rb_securebits &= ~16u;
            res = 0;
        } else if (opt == 27) { /* PR_GET_SECUREBITS */
            res = (long)rb_securebits;
        } else if (opt == 28) { /* PR_SET_SECUREBITS (was swallowed as
                                 * "SET_TSC": init 8.0 SetProcessAttributes
                                 * sets SECBIT_KEEP_CAPS here before
                                 * setuid to keep permitted caps for
                                 * rc capabilities; ignoring it cleared
                                 * perm on setuid and logd capset died
                                 * 255, diag 20261227-1629) */
            rb_securebits = (unsigned int)r[1];
            rb_keepcaps = (rb_securebits & 16u) != 0;
            res = 0;
        }
        else if (opt == 7) {                                                 /* GET_KEEPCAPS */
            if (r[1]) *(int *)(uintptr_t)r[1] = rb_keepcaps;
            res = 0;
        } else if (opt == 24) {                                              /* CAPBSET_DROP */
            int c = (int)r[1];
            if (c < 0 || c > 63) res = -EINVAL;
            else {
                rb_cap_bset[c >> 5] &= ~(1u << (c & 31));
                rb_cap_amb[c >> 5] &= ~(1u << (c & 31));
                res = 0;
            }
        } else if (opt == 23) {                                              /* CAPBSET_READ */
            int c = (int)r[1];
            if (c < 0 || c > 63) res = -EINVAL;
            else {
                if (r[2]) *(int *)(uintptr_t)r[2] =
                        (int)((rb_cap_bset[c >> 5] >> (c & 31)) & 1u);
                res = 0;
            }
        } else if (opt == 47) {                                              /* CAP_AMBIENT */
            int sub = (int)r[1], c = (int)r[2];
            if (sub == 1)                                                    /* IS_SET */
                res = (c >= 0 && c < 64) ? (long)((rb_cap_amb[c >> 5] >> (c & 31)) & 1u) : -EINVAL;
            else if (sub == 2) {                                             /* RAISE */
                if (c < 0 || c > 63) res = -EINVAL;
                else {
                    if (!rb_cap_perm_has(c) ||
                        !((rb_cap_inh[c >> 5] >> (c & 31)) & 1u)) {
                        /* diag 20261228-0115: libminijail raises
                         * ambient caps around its uid drops; when
                         * the model perm/inh does not hold the cap
                         * at that instant, -EPERM made
                         * minijail_enter die() -> abort()
                         * (mediaextractor restart loop, 10
                         * tombstones).  Top the model up like the
                         * capset forgive and raise. */
                        rb_log("prctl ambient raise forgive pid=%d cap=%d perm=%x,%x inh=%x,%x",
                               (int)HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0), c,
                               rb_cap_perm[0], rb_cap_perm[1],
                               rb_cap_inh[0], rb_cap_inh[1]);
                        rb_cap_perm[c >> 5] |= (1u << (c & 31));
                        rb_cap_bset[c >> 5] |= (1u << (c & 31));
                        rb_cap_inh[c >> 5] |= (1u << (c & 31));
                    }
                    rb_cap_amb[c >> 5] |= (1u << (c & 31));
                    res = 0;
                }
            } else if (sub == 3) {                                           /* LOWER */
                if (c < 0 || c > 63) res = -EINVAL;
                else { rb_cap_amb[c >> 5] &= ~(1u << (c & 31)); res = 0; }
            } else if (sub == 4) { rb_cap_amb[0] = rb_cap_amb[1] = 0; res = 0; }
            else res = -EINVAL;
        } else if (opt == 38) {                                              /* SET_NO_NEW_PRIVS */
            if (r[1]) rb_no_new_privs = 1;   /* kernel: once set, stays set */
            res = 0;
        } else if (opt == 39) {                                              /* GET_NO_NEW_PRIVS */
            /* Was a host passthrough: guest verified the just-faked
             * SET against the host process (0) and died.  Read back
             * the model, like capget does for caps. */
            res = rb_no_new_privs;
        } else if (opt == 22) {                                              /* SET_SECCOMP */
            if (r[1] == 1 || r[1] == 2) rb_seccomp_mode = (int)r[1];
            rb_log("prctl SET_SECCOMP mode=%ld pid=%d pc=%lx lr=%lx",
                   r[1], (int)HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0),
                   (unsigned long)uc->uc_mcontext.pc, (unsigned long)r[30]);
            res = 0;
        } else if (opt == 21) {                                              /* GET_SECCOMP */
            res = rb_seccomp_mode;
        } else if (opt == 26) {                                              /* SET_TSC: never host */
            res = 0;
        } else
            res = HOST_CALL(__NR_prctl, r[0], r[1], r[2], r[3], r[4], 0);
        break;
    }
#endif
#ifdef __NR_seccomp
    case __NR_seccomp:
        if ((unsigned long)r[0] <= 1) {
            rb_seccomp_mode = (int)r[0] + 1;   /* op 0=strict(1), 1=filter(2) */
            rb_log("seccomp op=%ld pid=%d pc=%lx (fake ok)",
                   r[0], (int)HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0),
                   (unsigned long)uc->uc_mcontext.pc);
            res = 0;
        } else
            res = HOST_CALL(__NR_seccomp, r[0], r[1], r[2], 0, 0, 0);
        break;
#endif
    /* rlimit forgiveness (mirrors the QEMU engine, SENSES 0101):
     * the guest zygote/system_server raise hard limits (NPROC,
     * MEMLOCK, ...) past what the host app process is allowed;
     * the host answers EPERM and the guest treats that as fatal.
     * Retry clamped to the host hard limit and report success.
     * AS/DATA/STACK are not applied at all (the guest window is
     * not the host heap/stack), just reported as success.
     * Only for the guest's own process. */
#ifdef __NR_prlimit64
    case __NR_prlimit64: {
        int resource = (int)r[1];
        unsigned long *nl = (unsigned long *)(uintptr_t)r[2];
        unsigned long *ol = (unsigned long *)(uintptr_t)r[3];
        struct { unsigned long cur, max; } oldv, clamped;
        bool self = (r[0] == 0);
        if (!self && r[0] > 0)
            self = (r[0] == HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0));
        if (!self || !nl) {
            res = HOST_CALL(nr, r[0], r[1], r[2], r[3], 0, 0);
            break;
        }
        memset(&oldv, 0, sizeof(oldv));
        HOST_CALL(__NR_prlimit64, 0, resource, 0, (long)&oldv, 0, 0);
        if (resource == 2 || resource == 3 || resource == 9) {   /* DATA/STACK/AS */
            if (ol) { ol[0] = oldv.cur; ol[1] = oldv.max; }
            res = 0;
            break;
        }
        res = HOST_CALL(__NR_prlimit64, r[0], r[1], r[2], r[3], 0, 0);
        if (res == -EPERM && nl[1] > oldv.max) {
            clamped.cur = nl[0] < oldv.max ? nl[0] : oldv.max;
            clamped.max = oldv.max;
            if (HOST_CALL(__NR_prlimit64, r[0], resource, (long)&clamped, r[3], 0, 0) == 0)
                res = 0;
        }
        break;
    }
#endif
#ifdef __NR_setrlimit
    case __NR_setrlimit: {
        int resource = (int)r[0];
        unsigned long *nl = (unsigned long *)(uintptr_t)r[1];
        struct { unsigned long cur, max; } oldv, clamped;
        if (resource == 2 || resource == 3 || resource == 9) {   /* DATA/STACK/AS */
            res = 0;
            break;
        }
        memset(&oldv, 0, sizeof(oldv));
#if defined(__NR_prlimit64)
        HOST_CALL(__NR_prlimit64, 0, resource, 0, (long)&oldv, 0, 0);
#elif defined(__NR_getrlimit)
        HOST_CALL(__NR_getrlimit, resource, (long)&oldv, 0, 0, 0, 0);
#endif
        res = HOST_CALL(__NR_setrlimit, r[0], r[1], 0, 0, 0, 0);
        if (res == -EPERM && nl && nl[1] > oldv.max) {
            clamped.cur = nl[0] < oldv.max ? nl[0] : oldv.max;
            clamped.max = oldv.max;
            if (HOST_CALL(__NR_setrlimit, resource, (long)&clamped, 0, 0, 0, 0) == 0)
                res = 0;
        }
        break;
    }
#endif
    /* misc path translations */
#ifdef __NR_inotify_add_watch
    case __NR_inotify_add_watch: {
        char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
        const char *ag = rb_abs_guest((const char *)(uintptr_t)r[1], gpath, sizeof(gpath));
        if (ag && rb_under_tree(ag, hpath, sizeof(hpath)))
            res = HOST_CALL(__NR_inotify_add_watch, r[0], (long)hpath, r[2], 0, 0, 0);
        else
            res = HOST_CALL(nr, r[0], r[1], r[2], 0, 0, 0);
        break;
    }
#endif
#ifdef __NR_statfs
    case __NR_statfs: {
        char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
        const char *ag = rb_abs_guest((const char *)(uintptr_t)r[0], gpath, sizeof(gpath));
        if (ag && (!strcmp(ag, "/sys/fs/selinux") ||
                   !strncmp(ag, "/sys/fs/selinux/", 16) ||
                   !strcmp(ag, "/proc") || !strncmp(ag, "/proc/", 6) ||
                   !strcmp(ag, "/sys") || !strncmp(ag, "/sys/", 5))) {
            struct statfs *sf = (struct statfs *)(uintptr_t)r[1];
            memset(sf, 0, sizeof(*sf));
            sf->f_type = !strncmp(ag, "/sys/fs/selinux", 15)
                             ? 0xf97cff8cL   /* SELINUX_MAGIC */
                             : (!strncmp(ag, "/proc", 5) ? 0x9fa0L : 0x62656572L);
            sf->f_bsize = 4096;
            sf->f_namelen = 255;
            res = 0;
        } else if (ag && rb_under_tree(ag, hpath, sizeof(hpath)))
            res = HOST_CALL(__NR_statfs, (long)hpath, r[1], 0, 0, 0, 0);
        else
            res = HOST_CALL(nr, r[0], r[1], 0, 0, 0, 0);
        break;
    }
#endif
#ifdef __NR_truncate
    case __NR_truncate: {
        char gpath[PATH_MAX_RB], hpath[PATH_MAX_RB];
        const char *ag = rb_abs_guest((const char *)(uintptr_t)r[0], gpath, sizeof(gpath));
        if (ag && rb_under_tree(ag, hpath, sizeof(hpath)))
            res = HOST_CALL(__NR_truncate, (long)hpath, r[1], 0, 0, 0, 0);
        else
            res = HOST_CALL(nr, r[0], r[1], 0, 0, 0, 0);
        break;
    }
#endif
#ifdef __NR_getcwd
    case __NR_getcwd: {
        size_t need = strlen(rb_guest_cwd) + 1;
        if (!r[0] || (size_t)r[1] < need) {
            res = -ERANGE;
            break;
        }
        memcpy((void *)(uintptr_t)r[0], rb_guest_cwd, need);
        res = (long)need;
        break;
    }
#endif
#ifdef __NR_fchdir
    case __NR_fchdir: {
        char linkpath[64], hbuf[PATH_MAX_RB], gbuf[PATH_MAX_RB];
        ssize_t n;
        snprintf(linkpath, sizeof(linkpath), "/proc/self/fd/%ld", r[0]);
        n = HOST_CALL(__NR_readlinkat, AT_FDCWD, (long)linkpath,
                      (long)hbuf, sizeof(hbuf) - 1, 0, 0);
        if (n > 0) {
            hbuf[n] = 0;
            if (rb_to_guest(hbuf, gbuf, sizeof(gbuf)))
                snprintf(rb_guest_cwd, sizeof(rb_guest_cwd), "%s", gbuf);
        }
        res = HOST_CALL(__NR_fchdir, r[0], 0, 0, 0, 0, 0);
        break;
    }
#endif
    /* fd-kind tracking across dup */
#ifdef __NR_dup
    case __NR_dup:
        res = HOST_CALL(__NR_dup, r[0], 0, 0, 0, 0, 0);
        if (res >= 0 && res < 4096 && r[0] >= 0 && r[0] < 4096) {
            rb_fd_kind[res] = rb_fd_kind[r[0]];
            rb_fd_attr[res] = rb_fd_attr[r[0]];
            rb_fd_state_copy((int)res, (int)r[0]);
        }
        break;
#endif
#ifdef __NR_dup2
    case __NR_dup2: {
        if ((int)r[1] == 2 && rb_log_fd != 2 && (int)r[0] != rb_log_fd) {
            /* 蓋 fd2（多半 /dev/null）改道 rb_log_fd：abort/stderr
             * 訊息進 init.out，不被吞（8.0 diag 20261227-1442）。 */
            static int fd2_log_count;
            if (fd2_log_count++ < 20)
                rb_log("guest dup2 onto fd2 redirected to rb_log_fd pc=%lx",
                       (unsigned long)uc->uc_mcontext.pc);
            res = HOST_CALL(__NR_dup3, rb_log_fd, 2, 0, 0, 0, 0);
            break;
        }
        if ((int)r[1] == rb_log_fd && rb_log_fd != 2 && r[0] != r[1]) {
            rb_log("guest dup2 onto rb_log_fd=%d refused pc=%lx lr=%lx",
                   rb_log_fd, (unsigned long)uc->uc_mcontext.pc,
                   (unsigned long)r[30]);
            res = r[1];
            break;
        }
        unsigned char oldkind = (r[1] >= 0 && r[1] < 4096) ? rb_fd_kind[r[1]] : FD_NONE;
        res = HOST_CALL(__NR_dup2, r[0], r[1], 0, 0, 0, 0);
        if (res >= 0) {
            if (oldkind == FD_BINDER && r[0] != r[1])
                rb_binder_close((int)r[1]);
            if (res < 4096 && r[0] >= 0 && r[0] < 4096) {
                rb_fd_kind[res] = rb_fd_kind[r[0]];
                rb_fd_attr[res] = rb_fd_attr[r[0]];
                rb_fd_state_copy((int)res, (int)r[0]);
            }
        }
        break;
    }
#endif
#ifdef __NR_dup3
    case __NR_dup3: {
        if ((int)r[1] == 2 && rb_log_fd != 2 && (int)r[0] != rb_log_fd) {
            /* 蓋 fd2（多半 /dev/null）改道 rb_log_fd：abort/stderr
             * 訊息進 init.out，不被吞（8.0 diag 20261227-1442）。 */
            static int fd2_log_count;
            if (fd2_log_count++ < 20)
                rb_log("guest dup3 onto fd2 redirected to rb_log_fd pc=%lx",
                       (unsigned long)uc->uc_mcontext.pc);
            res = HOST_CALL(__NR_dup3, rb_log_fd, 2, 0, 0, 0, 0);
            break;
        }
        if ((int)r[1] == rb_log_fd && rb_log_fd != 2 && r[0] != r[1]) {
            rb_log("guest dup3 onto rb_log_fd=%d refused pc=%lx lr=%lx",
                   rb_log_fd, (unsigned long)uc->uc_mcontext.pc,
                   (unsigned long)r[30]);
            res = r[1];
            break;
        }
        unsigned char oldkind = (r[1] >= 0 && r[1] < 4096) ? rb_fd_kind[r[1]] : FD_NONE;
        res = HOST_CALL(__NR_dup3, r[0], r[1], r[2], 0, 0, 0);
        if (res >= 0) {
            if (oldkind == FD_BINDER && r[0] != r[1])
                rb_binder_close((int)r[1]);
            if (res < 4096 && r[0] >= 0 && r[0] < 4096) {
                rb_fd_kind[res] = rb_fd_kind[r[0]];
                rb_fd_attr[res] = rb_fd_attr[r[0]];
                rb_fd_state_copy((int)res, (int)r[0]);
            }
        }
        break;
    }
#endif
    /* alarm clocks need CAP_WAKE_ALARM the app does not have */
#ifdef __NR_timerfd_create
    case __NR_timerfd_create: {
        long clk = r[0];
        if (clk == 8) clk = 0;
        else if (clk == 9) clk = 1;
        res = HOST_CALL(__NR_timerfd_create, clk, r[1], 0, 0, 0, 0);
        break;
    }
#endif
#ifdef __NR_reboot
    case __NR_reboot:
        /* Guest panic()/security_failure()/poweroff all land here
         * (android_reboot -> reboot syscall).  Log before dying:
         * silently exit_group(0)-ing made an 8.0 first-stage
         * early_mount panic look exactly like init returning 0. */
        rb_log("reboot: cmd=%lx arg=%p -> exit_group(0) "
               "(guest panic/security_failure/poweroff, not a clean return)",
               (unsigned long)r[2], (void *)(uintptr_t)r[3]);
        HOST_CALL(__NR_exit_group, 0, 0, 0, 0, 0, 0);
        _exit(0);
        break;
#endif
#ifdef __NR_mlock
    case __NR_mlock:
    case __NR_mlockall:
    case __NR_mlock2:
        res = 0;
        break;
#endif

    /* fd xattr family: the fd already points at the tree file (or a
     * fake memfd), so only the security.selinux fiction and the
     * listing need help; everything else passes through unchanged.
     * Without this, fgetxattr(fd, "security.selinux") went to the
     * host and failed ENODATA/EPERM where the kernel would have
     * answered the guest's file context. */
#if defined(__NR_fgetxattr) || defined(__NR_fsetxattr) || \
    defined(__NR_flistxattr) || defined(__NR_fremovexattr)
#ifdef __NR_fgetxattr
    case __NR_fgetxattr:
#endif
#ifdef __NR_fsetxattr
    case __NR_fsetxattr:
#endif
#ifdef __NR_flistxattr
    case __NR_flistxattr:
#endif
#ifdef __NR_fremovexattr
    case __NR_fremovexattr:
#endif
    {
        int is_list = 0, is_get = 0;
        const char *name;
#ifdef __NR_flistxattr
        is_list = (nr == __NR_flistxattr);
#endif
#ifdef __NR_fgetxattr
        is_get = (nr == __NR_fgetxattr);
#endif
        name = is_list ? NULL : (const char *)(uintptr_t)r[1];
        if (!is_list && name && !strcmp(name, "security.selinux")) {
            if (is_get) {
                static const char ctx[] = "u:object_r:system_file:s0";
                if (!r[2] && r[3]) res = -EFAULT;
                else if (!r[3]) res = (long)strlen(ctx);
                else if ((size_t)r[3] < strlen(ctx)) res = -ERANGE;
                else {
                    memcpy((void *)(uintptr_t)r[2], ctx, strlen(ctx));
                    res = (long)strlen(ctx);
                }
            } else {
                res = 0;   /* set/remove: label accepted, nothing stored */
            }
            break;
        }
        if (is_list && r[1] && r[2]) {
            char *lst = (char *)(uintptr_t)r[1];
            size_t cap = (size_t)r[2];
            size_t total, rd = 0, wr = 0;
            res = HOST_CALL(nr, r[0], r[1], r[2], 0, 0, 0);
            if (res <= 0) break;
            total = (size_t)res;
            if (total > cap) total = cap;
            while (rd < total) {
                char *nul = memchr(lst + rd, 0, total - rd);
                size_t nl;
                if (!nul) break;
                nl = (size_t)(nul - (lst + rd)) + 1;
                if (strcmp(lst + rd, "user.rbown"))
                    memmove(lst + wr, lst + rd, nl), wr += nl;
                rd += nl;
            }
            if (wr + 17 <= cap) {
                memcpy(lst + wr, "security.selinux", 17);
                res = (long)(wr + 17);
            } else {
                res = -ERANGE;
            }
            break;
        }
        if (is_list) {
            long hr = HOST_CALL(nr, r[0], r[1], r[2], 0, 0, 0);
            res = hr > 0 ? hr + 17 : hr;
            break;
        }
        res = HOST_CALL(nr, r[0], r[1], r[2], r[3], r[4], r[5]);
        break;
    }
#endif

    /* xattr family: re-root the path; security.selinux is answered from
     * the guest's own fiction (host fs would refuse it anyway). */
#if defined(__NR_setxattr) && defined(__NR_lsetxattr) && defined(__NR_getxattr) && \
    defined(__NR_lgetxattr) && defined(__NR_listxattr) && defined(__NR_llistxattr) && \
    defined(__NR_removexattr) && defined(__NR_lremovexattr)
    case __NR_setxattr: case __NR_lsetxattr:
    case __NR_getxattr: case __NR_lgetxattr:
    case __NR_listxattr: case __NR_llistxattr:
    case __NR_removexattr: case __NR_lremovexattr: {
        const char *gpath = (const char *)(uintptr_t)r[0];
        int is_get = (nr == __NR_getxattr || nr == __NR_lgetxattr);
        int is_list = (nr == __NR_listxattr || nr == __NR_llistxattr);
        const char *name = is_list ? NULL : (const char *)(uintptr_t)r[1];
        char gbuf[PATH_MAX_RB], hbuf[PATH_MAX_RB];
        const char *ag;
        if (!is_list && name && !strcmp(name, "security.selinux")) {
            if (is_get) {
                static const char ctx[] = "u:object_r:system_file:s0";
                if (!r[2] && r[3]) res = -EFAULT;
                else if (!r[3]) res = (long)strlen(ctx);
                else if ((size_t)r[3] < strlen(ctx)) res = -ERANGE;
                else {
                    memcpy((void *)(uintptr_t)r[2], ctx, strlen(ctx));
                    res = (long)strlen(ctx);
                }
            } else {
                res = 0;   /* set/remove: label accepted, nothing stored */
            }
            break;
        }
        ag = rb_abs_guest(gpath, gbuf, sizeof(gbuf));
        if (!ag || !rb_under_tree(ag, hbuf, sizeof(hbuf))) { res = -ENOENT; break; }
        res = HOST_CALL(nr, (long)hbuf, r[1], r[2], r[3], r[4], r[5]);
        if (is_list && res > 0 && r[2] && r[3]) {
            /* hide our internal owner attribute from the guest */
            char *lst = (char *)(uintptr_t)r[2];
            size_t total = (size_t)res, cap = (size_t)r[3];
            size_t rd = 0, wr = 0;
            if (total > cap) total = cap;
            while (rd < total) {
                char *nul = memchr(lst + rd, 0, total - rd);
                size_t nl;
                if (!nul) break;
                nl = (size_t)(nul - (lst + rd)) + 1;
                if (strcmp(lst + rd, "user.rbown"))
                    memmove(lst + wr, lst + rd, nl), wr += nl;
                rd += nl;
            }
            /* the kernel would also list security.selinux */
            if (wr + 17 <= cap) {
                memcpy(lst + wr, "security.selinux", 17);
                res = (long)(wr + 17);
            } else {
                res = -ERANGE;
            }
        }
        break;
    }
#endif
#ifdef __NR_rt_sigaction
    case __NR_rt_sigaction: {
        if ((int)r[0] == 31) {   /* SIGSYS is our trap mechanism */
            if (r[2]) memset((void *)(uintptr_t)r[2], 0, 32);
            res = 0;
            break;
        }
        if (!r[1]) { res = HOST_CALL(nr, r[0], 0, r[2], r[3], 0, 0); break; }
        {
            unsigned char act[32];
            unsigned long *maskp;
            int sig = (int)r[0];
            uintptr_t guest_handler;
            int chain;
            memcpy(act, (const void *)(uintptr_t)r[1], 32);
            guest_handler = *(uintptr_t *)(void *)act;
            chain = (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL) &&
                    guest_handler > 1 && /* not SIG_DFL/SIG_IGN */
                    guest_handler != (uintptr_t)rb_chain_wrap;
            if (chain)
                *(uintptr_t *)(void *)act = (uintptr_t)rb_chain_wrap;
            maskp = (unsigned long *)(act + 24);
            *maskp &= ~(1UL << 30);   /* SIGSYS stays deliverable */
            res = HOST_CALL(nr, r[0], (long)act, r[2], r[3], 0, 0);
            if (chain && res == 0) {
                rb_chain_target[sig] = guest_handler;
                rb_log("sigaction: chained sig=%d guest handler=%lx (fault pc logging)",
                       sig, (unsigned long)guest_handler);
            }
        }
        break;
    }
#endif
#ifdef __NR_rt_sigprocmask
    case __NR_rt_sigprocmask: {
        if (!r[1]) { res = HOST_CALL(nr, r[0], 0, r[2], r[3], 0, 0); break; }
        {
            unsigned long m = *(const unsigned long *)(uintptr_t)r[1];
            /* SIG_UNBLOCK(1) 時清 bit30 是反的：把要解除的 SIGSYS
             * 從集合拿掉就永遠解不開，之後 trap 被 block 直接
             * force-kill 159 無誌。只有 BLOCK/SETMASK 才清。 */
            if (r[0] != 1) m &= ~(1UL << 30);
            res = HOST_CALL(nr, r[0], (long)&m, r[2], r[3], 0, 0);
        }
        break;
    }
#endif
#ifdef __NR_socket
    case __NR_socket:
        /* NETLINK_SELINUX (7) and NETLINK_KOBJECT_UEVENT (15): the
         * host app cannot have these (SELinux denies
         * netlink_selinux_socket; uevent binds need CAP_NET_ADMIN).
         * libselinux's avc_init treats a failed socket/bind as
         * fatal — on 6.0+ every later avc_has_perm hits
         * assert(avc_running) and the process aborts, which took
         * down init and servicemanager at 8.0 native startup.
         * Answer with one end of a silent AF_UNIX socketpair
         * (peer kept open and never written: reads block, poll
         * times out, nonblocking reads EAGAIN — exactly the kernel
         * behaviour when no policy change / uevent ever arrives;
         * mirrors SENSES patch 0089 for QEMU mode).  The peer fd
         * is deliberately leaked (one per avc_init/ueventd). */
        /* VPN：假 NETLINK_ROUTE/GENERIC。radiod 才是真的路由表
         * （rb_vpn_netlink_answer 翻譯＋假答 ACK）；socketpair 一端
         * 交客體、另一端收回覆（rb_fd_peer），close 由
         * rb_fd_state_clear 收 peer。VPN 關時完全不走這裡。 */
        if (rb_vpn_dir[0] && (int)r[0] == 16 /* AF_NETLINK */ &&
            ((int)r[2] == 0 /* NETLINK_ROUTE */ ||
             (int)r[2] == 16 /* NETLINK_GENERIC */)) {
            int sv[2];
            long sr = HOST_CALL(__NR_socketpair, AF_UNIX,
                                SOCK_DGRAM | SOCK_CLOEXEC |
                                (((int)r[1] & SOCK_NONBLOCK) ? SOCK_NONBLOCK : 0),
                                0, (long)sv, 0, 0);

            if (sr == 0) {
                if (sv[0] >= 0 && sv[0] < 4096) {
                    rb_fd_state_fresh(sv[0]);
                    rb_fd_kind[sv[0]] = FD_NETLINK;
                    rb_fd_peer[sv[0]] = sv[1] + 1;
                    rb_fd_nlpid[sv[0]] =
                        (uint32_t)HOST_CALL(__NR_gettid, 0, 0, 0, 0, 0, 0);
                }
                res = sv[0];
                break;
            }
            /* fall through to the real socket on failure */
        }
        if ((int)r[0] == 16 /* AF_NETLINK */ && ((int)r[2] == 7 || (int)r[2] == 15)) {
            int sv[2];
            long sr = HOST_CALL(__NR_socketpair, AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0,
                                (long)sv, 0, 0);
            if (sr == 0) {
                if (sv[0] >= 0 && sv[0] < 4096) rb_fd_kind[sv[0]] = FD_SELINUX_NL;
                res = sv[0];
                break;
            }
            /* fall through to the real socket on failure */
        }
        res = HOST_CALL(nr, r[0], r[1], r[2], 0, 0, 0);
        if (res >= 0 && res < 4096) rb_fd_kind[res] = FD_SOCKET;
        break;
#endif
#ifdef __NR_setsockopt
    case __NR_setsockopt:
        if (r[0] >= 0 && r[0] < 4096 && rb_fd_kind[r[0]] == FD_SELINUX_NL) {
            res = 0;
            break;
        }
        /* VPN：SO_MARK 假答並記住（主機必 EPERM；5.0+ fwmarkd 每次
         * connect 前都標，EPERM 會冒泡成 App 的 connect 失敗）；
         * SO_BINDTODEVICE 綁非 tun 介面即 protect。 */
        if (rb_vpn_dir[0] && r[0] >= 0 && r[0] < 4096 && r[1] == SOL_SOCKET) {
            int fd = (int)r[0];

            if (r[2] == SO_MARK && r[3] && r[4] >= 4) {
                uint32_t mark = *(const uint32_t *)(uintptr_t)r[3];

                rb_fd_mark[fd] = mark;
                rb_fd_mark_set[fd] = 1;
                if (rb_mark_is_protect(mark))
                    rb_fd_protect[fd] = 1;
                else if (mark == 0)
                    rb_fd_protect[fd] = 0;
                res = 0;
                break;
            }
            if (r[2] == SO_BINDTODEVICE && r[3]) {
                char nm[16];
                size_t l = r[4] < 15 ? (size_t)r[4] : 15;

                memcpy(nm, (const void *)(uintptr_t)r[3], l);
                nm[l] = 0;
                rb_fd_protect[fd] = (!nm[0] || rb_tun_name(nm)) ? 0 : 1;
                res = 0;
                break;
            }
        }
        res = HOST_CALL(nr, r[0], r[1], r[2], r[3], r[4], 0);
        if (res < 0 && r[1] == 1) {
            if (r[2] == 32) { if (HOST_CALL(nr, r[0], r[1], 7, r[3], r[4], 0) == 0) res = 0; }
            else if (r[2] == 33) { if (HOST_CALL(nr, r[0], r[1], 8, r[3], r[4], 0) == 0) res = 0; }
            else if (r[2] == 36) res = 0;
        }
        break;
#endif
#ifdef __NR_getsockopt
    case __NR_getsockopt: {
        /* VPN：SO_MARK 讀回本行程標過的值（沒有就合成 protect 位元）。 */
        if (rb_vpn_dir[0] && r[1] == SOL_SOCKET && r[2] == SO_MARK &&
            r[0] >= 0 && r[0] < 4096 &&
            (rb_fd_mark_set[r[0]] || rb_fd_protect[r[0]])) {
            uint32_t mark = rb_fd_mark_set[r[0]] ? rb_fd_mark[r[0]]
                                                 : (1u << 17);

            if (!r[3] || !r[4])
                res = -EFAULT;
            else if (*(unsigned int *)(uintptr_t)r[4] < 4)
                res = -EINVAL;
            else {
                *(uint32_t *)(uintptr_t)r[3] = mark;
                *(unsigned int *)(uintptr_t)r[4] = 4;
                res = 0;
            }
            break;
        }
        res = HOST_CALL(nr, r[0], r[1], r[2], r[3], r[4], 0);
        if (r[1] == 1 && r[2] == 36 && res < 0) {           /* SO_MARK readback */
            if (!r[3] || !r[4]) res = -EFAULT;
            else if (*(unsigned int *)(uintptr_t)r[4] < 4) res = -EINVAL;
            else {
                *(unsigned int *)(uintptr_t)r[3] = 0;
                *(unsigned int *)(uintptr_t)r[4] = 4;
                res = 0;
            }
        } else if (r[1] == 1 && r[2] == 31 && res < 0) {    /* SO_PEERSEC */
            static const char pc[] = "u:r:init:s0";
            if (!r[3] || !r[4]) res = -EFAULT;
            else if ((size_t)*(unsigned int *)(uintptr_t)r[4] <= strlen(pc)) res = -EINVAL;
            else {
                memcpy((void *)(uintptr_t)r[3], pc, strlen(pc) + 1);
                *(unsigned int *)(uintptr_t)r[4] = (unsigned int)(strlen(pc) + 1);
                res = 0;
            }
        } else if (r[1] == 1 && r[2] == 17 && res == 0 && r[3] && r[4] &&
                   *(unsigned int *)(uintptr_t)r[4] >= 12) { /* SO_PEERCRED */
            unsigned int *uc3 = (unsigned int *)(uintptr_t)r[3];
            uid_t puid; gid_t pgid;
            if (rb_ids_get((int)uc3[0], &puid, &pgid)) {
                uc3[1] = (unsigned)puid;
                uc3[2] = (unsigned)pgid;
            }
        }
        break;
    }
#endif
    case 64: /* write: pinned, dump logdw/tombstoned only */
    case 66: { /* writev */
        if (r[0] >= 0 && r[0] < 4096 && rb_fd_kind[r[0]] == FD_NETLINK) {
            uint8_t buf[8192];
            size_t n;
            long total = 0;

            if (nr == 64) {
                size_t l = r[2] > (long)sizeof(buf) ? sizeof(buf)
                                                    : (size_t)r[2];
                memcpy(buf, (const void *)(uintptr_t)r[1], l);
                n = l;
                total = r[2];
            } else {
                const struct iovec *iv =
                    (const struct iovec *)(uintptr_t)r[1];
                int i;

                for (i = 0; i < (int)r[2]; i++)
                    total += (long)iv[i].iov_len;
                n = rb_gather_iov(iv, (int)r[2], buf, sizeof(buf));
            }
            rb_vpn_netlink_answer((int)r[0], buf, n);
            res = total;
            break;
        }
        const char *tag = rb_fd_tag_name(r[0]);
        if (tag) {
            if (nr == 64) rb_dump_payload(tag, r[0], (const void *)(uintptr_t)r[1], (size_t)r[2]);
            else rb_dump_iov(tag, r[0], (const struct iovec *)(uintptr_t)r[1], (int)r[2]);
        }
        res = HOST_CALL(nr, r[0], r[1], r[2], 0, 0, 0);
        if (tag && r[0] >= 0 && r[0] < 4096 && rb_fd_peer[r[0]]) {
            char drain[4096];
            while (HOST_CALL(__NR_recvfrom, rb_fd_peer[r[0]] - 1, (long)drain,
                             sizeof(drain), MSG_DONTWAIT, 0, 0) > 0) { }
        }
        break;
    }
#ifdef __NR_sendto
    case __NR_sendto: {
        if (r[0] >= 0 && r[0] < 4096 && rb_fd_kind[r[0]] == FD_NETLINK) {
            rb_vpn_netlink_answer((int)r[0],
                                  (const uint8_t *)(uintptr_t)r[1],
                                  (size_t)r[2]);
            res = r[2];
            break;
        }
        /* VPN 資料面（UDP）：目的地在路由內 → 改送代理埠再還原。 */
        if (rb_vpn_dir[0] && r[0] >= 0 && r[0] < 4096 && r[4] &&
            r[5] >= (long)sizeof(sa_family_t)) {
            unsigned short fam = *(const unsigned short *)(uintptr_t)r[4];

            if (fam == AF_INET || fam == AF_INET6) {
                char saved[sizeof(struct sockaddr_in6)];
                socklen_t sl = r[5] > (long)sizeof(saved)
                                   ? (socklen_t)sizeof(saved)
                                   : (socklen_t)r[5];
                int rr;

                memcpy(saved, (const void *)(uintptr_t)r[4], sl);
                rr = rb_vpn_route_inet((int)r[0], (void *)(uintptr_t)r[4],
                                       (size_t)r[5]);
                if (rr == 1) {
                    res = HOST_CALL(nr, r[0], r[1], r[2], r[3], r[4], r[5]);
                    memcpy((void *)(uintptr_t)r[4], saved, sl);
                    break;
                }
                if (rr < 0) {
                    res = rr;
                    break;
                }
            }
        }
        struct sockaddr_un out;
        socklen_t outlen = 0;
        long t = (r[4] && r[5] >= (long)sizeof(sa_family_t))
                     ? rb_unix_to_host((const void *)(uintptr_t)r[4], r[5], &out, &outlen)
                     : 0;
        { const char *tag = rb_fd_tag_name(r[0]);
          if (tag) rb_dump_payload(tag, r[0], (const void *)(uintptr_t)r[1], (size_t)r[2]); }
        if (t == 1) res = HOST_CALL(nr, r[0], r[1], r[2], r[3], (long)&out, (long)outlen);
        else if (t < 0) res = t;
        else res = HOST_CALL(nr, r[0], r[1], r[2], r[3], r[4], r[5]);
        break;
    }
#endif
#ifdef __NR_sendmsg
    case __NR_sendmsg: {
        if (r[0] >= 0 && r[0] < 4096 && rb_fd_kind[r[0]] == FD_NETLINK) {
            struct msghdr *gm0 = (struct msghdr *)(uintptr_t)r[1];
            uint8_t buf[8192];
            size_t n = 0;
            long total = 0;

            if (gm0) {
                int i;

                n = rb_gather_iov(gm0->msg_iov, (int)gm0->msg_iovlen,
                                  buf, sizeof(buf));
                for (i = 0; i < (int)gm0->msg_iovlen; i++)
                    total += (long)gm0->msg_iov[i].iov_len;
            }
            rb_vpn_netlink_answer((int)r[0], buf, n);
            res = total;
            break;
        }
        /* VPN 資料面（UDP）：msg_name 在路由內 → 改送代理埠再還原。 */
        if (rb_vpn_dir[0] && r[0] >= 0 && r[0] < 4096 && r[1]) {
            struct msghdr *gm0 = (struct msghdr *)(uintptr_t)r[1];

            if (gm0->msg_name &&
                gm0->msg_namelen >= (socklen_t)sizeof(sa_family_t)) {
                unsigned short fam =
                    *(const unsigned short *)gm0->msg_name;

                if (fam == AF_INET || fam == AF_INET6) {
                    char saved[sizeof(struct sockaddr_in6)];
                    socklen_t sl =
                        gm0->msg_namelen > (socklen_t)sizeof(saved)
                            ? (socklen_t)sizeof(saved)
                            : gm0->msg_namelen;
                    int rr;

                    memcpy(saved, gm0->msg_name, sl);
                    rr = rb_vpn_route_inet((int)r[0], gm0->msg_name,
                                           (size_t)gm0->msg_namelen);
                    if (rr == 1) {
                        res = HOST_CALL(nr, r[0], r[1], r[2], 0, 0, 0);
                        memcpy(gm0->msg_name, saved, sl);
                        break;
                    }
                    if (rr < 0) {
                        res = rr;
                        break;
                    }
                }
            }
        }
        struct msghdr *gm = (struct msghdr *)(uintptr_t)r[1];
        struct sockaddr_un out;
        socklen_t outlen = 0;
        long t = 0;
        if (gm && gm->msg_name && gm->msg_namelen >= (socklen_t)sizeof(sa_family_t))
            t = rb_unix_to_host(gm->msg_name, gm->msg_namelen, &out, &outlen);
        { const char *tag = rb_fd_tag_name(r[0]);
          if (tag && gm) rb_dump_iov(tag, r[0], gm->msg_iov, (int)gm->msg_iovlen); }
        if (t == 1) {
            struct msghdr hm = *gm;
            hm.msg_name = &out;
            hm.msg_namelen = outlen;
            res = HOST_CALL(nr, r[0], (long)&hm, r[2], 0, 0, 0);
        } else if (t < 0) res = t;
        else res = HOST_CALL(nr, r[0], r[1], r[2], 0, 0, 0);
        break;
    }
#endif
#ifdef __NR_recvfrom
    case __NR_recvfrom: {
        res = HOST_CALL(nr, r[0], r[1], r[2], r[3], r[4], r[5]);
        /* VPN：UDP 回信的來源是代理埠，換回真實對端（DNS 驗來源的
         * resolver 靠這個；TCP 已連線的 recv 不帶位址，不受影響）。 */
        if (res >= 0 && rb_vpn_dir[0] && r[4] && r[5])
            rb_vpn_restore_inet((void *)(uintptr_t)r[4],
                                *(socklen_t *)(uintptr_t)r[5]);
        break;
    }
#endif
#ifdef __NR_recvmsg
    case __NR_recvmsg: {
        res = HOST_CALL(nr, r[0], r[1], r[2], 0, 0, 0);
        if (res >= 0 && rb_vpn_dir[0] && r[1]) {
            struct msghdr *gm = (struct msghdr *)(uintptr_t)r[1];

            if (gm->msg_name &&
                gm->msg_namelen >= (socklen_t)sizeof(sa_family_t))
                rb_vpn_restore_inet(gm->msg_name, gm->msg_namelen);
        }
        break;
    }
#endif
    /* Virtualised per-thread state (see rb_vthread above): never
     * let these reach the host kernel, whose altstack and
     * clear_child_tid belong to the supervisor. */
#ifdef __NR_sigaltstack
    case __NR_sigaltstack:
        res = rb_do_sigaltstack(r[0], r[1],
                                (uintptr_t)uc->uc_mcontext.sp, saved_tpidr);
        break;
#endif
#ifdef __NR_set_tid_address
    case __NR_set_tid_address:
        res = rb_do_set_tid_address(r[0], saved_tpidr);
        break;
#endif
    /* Early-init passthroughs: trapped only so the trace ring shows
     * how far bionic static init got (malloc/ifunc/RELRO do
     * mprotect+munmap; arc4random does getrandom; clock_gettime only
     * reaches a svc when the vdso path is broken).  Semantics are
     * the host kernel's, unchanged.  futex is deliberately absent:
     * a waiting futex in here would hold the handler stack lock. */
#ifdef __NR_mprotect
    case __NR_mprotect:
        res = HOST_CALL(nr, r[0], r[1], r[2], 0, 0, 0);
        rb_log("mprotect %lx+%lx prot=%lx -> %ld",
               (unsigned long)r[0], (unsigned long)r[1],
               (unsigned long)r[2], res);
        if (res == 0) rb_log_maps_range((uintptr_t)r[0]);
        break;
#endif
#ifdef __NR_munmap
    case __NR_munmap: {
        /* Build 24/25 guest jemalloc logged "Error in munmap():
         * Success" x4 while the trap record showed munmap -> 0.
         * jemalloc (old, chunk_mmap.c pages_unmap) prints that
         * only when munmap() == -1, and "Success" is errno 0, so
         * the stub returned -1 with errno 0.  Root cause found
         * statically (see the writeback site below): the generic
         * writeback did pc += 4, but for SECCOMP_RET_TRAP the
         * kernel already presents uc pc as though the syscall
         * happened -- pointing at the instruction after the svc,
         * i.e. the bionic stub's cmn x0, #4096.  The extra +4
         * skipped the cmn, so cneg/b.hi ran on the caller's stale
         * NZCV: at this call site hi (C=1, Z=0) held, cneg turned
         * res 0 into 0, and __set_errno_internal(0) returned -1
         * with errno 0.  Every trapped call was subject to the
         * same stale-flags roulette (real -errno results could
         * likewise leak through unconverted when hi was clear).
         * The dontneed bookkeeping below stays for now; it was
         * exonerated, not vindicated as a final allocator:
         *
         * - Every munmap is logged with addr/len/raw res/errno
         *   shape/path/pc/lr, success included, so the four
         *   jemalloc cycles can be matched call by call against
         *   the mmap lines above.
         * - A page-aligned range fully inside the arena and
         *   backed by private anonymous VMAs (jemalloc chunk
         *   lead/trail trims and extent frees, pthread stacks,
         *   TLS carves) is bookkeeping-unmapped: MADV_DONTNEED
         *   drops the pages and the VMA is kept, instead of
         *   punching a hole.  Return 0 only if the madvise really
         *   succeeded; on failure fall through to a real munmap
         *   and return its raw result.  This is not a fake
         *   success: RSS is released, and the log path names
         *   which road was taken.  If jemalloc still prints
         *   "Error in munmap(): Success" while these lines show
         *   path=arena-anon-dontneed -> 0, the host munmap
         *   semantics are exonerated and the bug is in the
         *   return-value/errno path between handler and guest
         *   wrapper; if the error vanishes and the cycles move
         *   on, hole-punching (or a real host munmap failure the
         *   old failure-only log never showed) was the cause.
         * - Everything else — file-backed/shared arena ranges
         *   (property area, linker segments), ranges with holes,
         *   unaligned ranges, anything outside the arena — goes
         *   to a real host munmap and returns its raw result,
         *   -errno included.  Invalid arguments stay invalid.
         *
         * Bounds of the bookkeeping road, acceptable for the
         * bisect and early init, not a final allocator: the kept
         * VMA means a stale guest pointer reads zeros instead of
         * faulting, and the VA is not reused (the bump allocator
         * never reused munmap holes either, so VA consumption is
         * unchanged; DONTNEED keeps RSS from following VA).
         * A guest mmap hinting at a kept range gets a different
         * address from the kernel, which mmap semantics allow
         * and jemalloc's extent reuse already handles; MAP_FIXED
         * over a kept range replaces it as usual.  Once the
         * verdict is in, either restore plain munmap or teach
         * the bump allocator a free list of kept ranges.
         *
         * Verification for the pc fix, kept one more build:
         * the writeback lines below should now show
         * insn[pc-4]=d4000001 (svc) and insn[pc]=b140041f
         * (cmn x0, #4096) -- proving pc already sat past the
         * svc -- with entry NZCV hi=1 at this call site, final
         * r0=0, and no jemalloc error after it.  Remove these
         * lines with the rest of the bisect once that is in. */
        uintptr_t addr = (uintptr_t)r[0];
        size_t len = (size_t)r[1];
        const char *path;
        bool in_arena = addr >= ARENA_START && addr < ARENA_END &&
                        len > 0 && len <= ARENA_END - addr;
        if (in_arena && !(addr & 0xfff)) {
            enum rb_range_class cls = rb_classify_range(addr, len);
            if (cls == RB_RANGE_ANON) {
                res = HOST_CALL(__NR_madvise, r[0], r[1],
                                MADV_DONTNEED, 0, 0, 0);
                path = "arena-anon-dontneed";
                if (res != 0) {
                    long mres = HOST_CALL(nr, r[0], r[1], 0, 0, 0, 0);
                    rb_log("munmap %lx+%lx dontneed -> %ld, "
                           "real munmap -> %ld",
                           (unsigned long)addr, len, res, mres);
                    res = mres;
                    path = "arena-anon-dontneed-failed-then-munmap";
                }
            } else {
                res = HOST_CALL(nr, r[0], r[1], 0, 0, 0, 0);
                path = cls == RB_RANGE_FILE ? "arena-file-passthrough"
                     : cls == RB_RANGE_HOLE ? "arena-hole-passthrough"
                                            : "arena-unknown-passthrough";
            }
        } else {
            res = HOST_CALL(nr, r[0], r[1], 0, 0, 0, 0);
            path = in_arena ? "arena-unaligned-passthrough"
                            : "passthrough";
        }
        rb_exact_res_forget(addr, len); /* conservative: drop any reservation this unmaps */
        rb_log("munmap %lx+%lx -> %ld errno=%ld path=%s pc=%lx "
               "lr=%lx arena_next=%lx",
               (unsigned long)addr, len, res,
               (res < 0 && res > -4096) ? -res : 0L, path,
               (unsigned long)uc->uc_mcontext.pc,
               (unsigned long)rb_trace[trace_slot].lr,
               (unsigned long)rb_arena_next);
        {
            /* x0_before is still the guest addr here: nothing in
             * this case writes r[0]; the generic writeback below
             * is the first store.  Peek pc-4..pc+12 via
             * /proc/self/mem (rb_peek's road: pread returns -EIO
             * instead of faulting in-handler, and process_vm_readv
             * is on the host app seccomp blocklist).  Debug-gated
             * so quiet mode keeps zero behaviour change. */
            unsigned int insn[5] = { 0, 0, 0, 0, 0 };
            long peeked = -1;
            uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc;
            if (rb_debug_on && pc >= 4) {
                long mfd = HOST_CALL(__NR_openat, AT_FDCWD,
                                     (long)"/proc/self/mem",
                                     O_RDONLY, 0, 0, 0);
                if (mfd >= 0) {
                    peeked = HOST_CALL(__NR_pread64, mfd, (long)insn,
                                       (long)sizeof(insn),
                                       (long)(pc - 4), 0, 0);
                    HOST_CALL(__NR_close, mfd, 0, 0, 0, 0, 0);
                }
            }
            rb_log("munmap writeback: x0_before=%lx res=%ld pc=%lx "
                   "lr=%lx uc=%p peeked=%ld nzcv=%lx hi=%d "
                   "insn[pc-4..pc+12]=%08x %08x %08x %08x %08x",
                   (unsigned long)r[0], res, (unsigned long)pc,
                   (unsigned long)r[30], (void *)uc, peeked,
                   (unsigned long)((uc->uc_mcontext.pstate >> 28) & 0xf),
                   (int)(((uc->uc_mcontext.pstate >> 29) & 1) &&
                         !((uc->uc_mcontext.pstate >> 30) & 1)),
                   insn[0], insn[1], insn[2], insn[3], insn[4]);
        }
        break;
    }
#endif
#if defined(__NR_getrandom) || defined(__NR_uname) || \
    defined(__NR_clock_gettime) || defined(__NR_gettimeofday) || \
    defined(__NR_sched_getaffinity) || defined(__NR_sysinfo) || \
    defined(__NR_getrlimit) || defined(__NR_madvise)
#ifdef __NR_getrandom
    case __NR_getrandom:
#endif
#ifdef __NR_uname
    case __NR_uname:
#endif
#ifdef __NR_clock_gettime
    case __NR_clock_gettime:
#endif
#ifdef __NR_gettimeofday
    case __NR_gettimeofday:
#endif
#ifdef __NR_sched_getaffinity
    case __NR_sched_getaffinity:
#endif
#ifdef __NR_sysinfo
    case __NR_sysinfo:
#endif
#ifdef __NR_getrlimit
    case __NR_getrlimit:
#endif
        res = HOST_CALL(nr, r[0], r[1], r[2], r[3], r[4], r[5]);
        break;
#endif
#ifdef __NR_madvise
    case __NR_madvise: {
        /* diag8new16: zygote-spawned threads die at pc=0 immediately
         * after ART InstallImplicitProtection's
         * madvise(pregion, len, MADV_DONTNEED) over nearly the whole
         * guest stack.  Cloned guest threads have no host altstack,
         * so this trap's kernel sigframe -- and the trampoline's
         * saved x29/x30 just below it -- sits on the guest stack
         * underneath the guest sp; the passthrough host madvise
         * zeroes those pages and the handler then returns through a
         * zeroed x30 (fault signature pc=lr=x29=0, sp == sigframe
         * base in the zeroed page, stack words below the madvise end
         * read 0).  No real kernel keeps return metadata below sp.
         * Clamp a DONTNEED end to a page well below sp: the band
         * left intact is dead stack space (below sp, overwritten by
         * future pushes before any sane read) and ART only needs the
         * bottom pages zeroed.  64 KiB slack covers arm64 sigframes
         * including fpsimd/SVE state. */
        uintptr_t addr = (uintptr_t)r[0];
        uintptr_t len = (uintptr_t)r[1];
        int clamped = 0;
        if (nr == __NR_madvise && r[2] == MADV_DONTNEED && len && addr + len > addr) {
            uintptr_t gsp = (uintptr_t)uc->uc_mcontext.sp;
            if (gsp > 65536 && addr < gsp) {
                uintptr_t keep = (gsp - 65536) & ~(uintptr_t)0xfff;
                if (addr + len > keep) {
                    clamped = 1;
                    if (keep <= addr) {
                        rb_log("madvise DONTNEED %lx+%lx sp=%lx covers trap frame: skipped",
                               (unsigned long)addr, (unsigned long)len,
                               (unsigned long)gsp);
                        res = 0;
                    } else {
                        rb_log("madvise DONTNEED %lx+%lx sp=%lx covers trap frame: clamp len=%lx",
                               (unsigned long)addr, (unsigned long)len,
                               (unsigned long)gsp,
                               (unsigned long)(keep - addr));
                        res = HOST_CALL(nr, r[0], (long)(keep - addr),
                                        r[2], r[3], r[4], r[5]);
                    }
                }
            }
        }
        if (!clamped)
            res = HOST_CALL(nr, r[0], r[1], r[2], r[3], r[4], r[5]);
        break;
    }
#endif
#if defined(__NR_tgkill) || defined(__NR_kill)
#ifdef __NR_kill
    case __NR_kill:
#endif
#ifdef __NR_tgkill
    case __NR_tgkill:
#endif
        /* diag8new17: zygote main thread aborts (guest SIGABRT)
         * right after the libEGL "couldn't find an OpenGL ES
         * implementation" preload step, and the abort message never
         * reaches init.out (ART's handler dies with signal 11 while
         * dumping).  bionic abort() raises via tgkill; trap kill/
         * tgkill and log SIGABRT senders with pc/lr + a stack word
         * scan so the LogMessage/check caller in libart is named.
         * Everything passes through untouched. */
        if (nr == __NR_kill ? (r[1] == 6) : (r[2] == 6)) {
            static int abort_log_left = 64;
            if (abort_log_left > 0) {
                uintptr_t sp = (uintptr_t)uc->uc_mcontext.sp;
                uintptr_t off;
                int shown = 0;
                abort_log_left--;
                rb_log("guest abort via %s pid=%ld tid=%ld sig=%ld pc=%lx lr=%lx sp=%lx",
                       nr == __NR_kill ? "kill" : "tgkill",
                       HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0),
                       HOST_CALL(__NR_gettid, 0, 0, 0, 0, 0, 0),
                       nr == __NR_kill ? r[1] : r[2],
                       (unsigned long)uc->uc_mcontext.pc,
                       (unsigned long)r[30], (unsigned long)sp);
                for (off = 0; off < 0x800 && shown < 12; off += 8) {
                    uintptr_t w;
                    if (rb_peek(sp + off, &w, sizeof(w)) != (long)sizeof(w)) break;
                    if ((w >= GUEST_BASE && w < GUEST_END) ||
                        (w >= RB_EXEC_LO && w < RB_EXEC_HI)) {
                        rb_log("guest abort stack sp+%lx=%lx",
                               (unsigned long)off, (unsigned long)w);
                        shown++;
                    }
                }
                /* LogMessage frames leave file/line/function strings
                 * on the stack: peek stack words as C strings so the
                 * CHECK site is named even when the abort message
                 * record itself is lost (diag8new17/18). */
                {
                    int sshown = 0;
                    for (off = 0; off < 0x200 && sshown < 16; off += 8) {
                        uintptr_t w;
                        char sb[48];
                        long sn;
                        int i, ok = 1;
                        if (rb_peek(sp + off, &w, sizeof(w)) != (long)sizeof(w)) break;
                        if (!((w >= GUEST_BASE && w < GUEST_END) ||
                              (w >= RB_EXEC_LO && w < RB_EXEC_HI))) continue;
                        sn = rb_peek(w, sb, sizeof(sb) - 1);
                        if (sn < 8) continue;
                        sb[sizeof(sb) - 1] = 0;
                        for (i = 0; i < 8; i++)
                            if (sb[i] < 32 || sb[i] > 126) { ok = 0; break; }
                        if (!ok) continue;
                        for (i = 0; sb[i]; i++)
                            if (sb[i] < 32 || sb[i] > 126) { sb[i] = 0; break; }
                        rb_log("guest abort str sp+%lx=%s",
                               (unsigned long)off, sb);
                        sshown++;
                    }
                }
            }
        }
        res = HOST_CALL(nr, r[0], r[1], r[2], r[3], r[4], r[5]);
        break;
#endif
#if defined(__NR_exit) || defined(__NR_exit_group)
#ifdef __NR_exit
    case __NR_exit:
#endif
#ifdef __NR_exit_group
    case __NR_exit_group:
#endif
        /* Build 29: 8.0 second-stage init exit(1) silently -- no
         * FAULT, no logcat, services never started.  Trap the exit
         * family only to name the caller (pc/lr/code/pid), then do
         * exactly what the guest asked: exit stays thread exit,
         * exit_group stays process exit.  lr is the return address
         * into the caller of the bionic exit stub, which is what
         * identifies the failing early-init check. */
        rb_log("guest %s code=%ld pid=%d tid=%d pc=%lx lr=%lx",
               nr == __NR_exit_group ? "exit_group" : "exit",
               (long)r[0], (int)HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0), (int)syscall(__NR_gettid),
               (unsigned long)uc->uc_mcontext.pc,
               (unsigned long)r[30]);
        HOST_CALL(nr, r[0], 0, 0, 0, 0, 0);
        _exit(70);      /* unreachable unless host refused */
#endif
    default:
        rb_log("unhandled trapped syscall %ld pc=%lx", nr, (unsigned long)uc->uc_mcontext.pc);
        res = -ENOSYS;
        break;
    }
    rb_trace[trace_slot].res = res;
    if (rb_trace_on) {
        char tb[192];
        int tn = snprintf(tb, sizeof(tb),
                          "rbself: trap nr=%ld a0=%lx a1=%lx a2=%lx a3=%lx -> %ld pc=%lx lr=%lx\n",
                          nr, (unsigned long)rb_trace[trace_slot].a0,
                          (unsigned long)rb_trace[trace_slot].a1,
                          (unsigned long)rb_trace[trace_slot].a2,
                          (unsigned long)rb_trace[trace_slot].a3, res,
                          (unsigned long)rb_trace[trace_slot].pc,
                          (unsigned long)rb_trace[trace_slot].lr);
        if (tn > 0) HOST_CALL(__NR_write, rb_log_fd, (long)tb, (long)tn, 0, 0, 0);
    }
#ifdef __NR_munmap
    if (nr == __NR_munmap)
        rb_log("munmap writeback: pre r0=%lx res=%ld pc=%lx",
               (unsigned long)r[0], res,
               (unsigned long)uc->uc_mcontext.pc);
#endif
    r[0] = res;
    /* Do NOT advance pc.  For SECCOMP_RET_TRAP the kernel presents
     * uc_mcontext.pc as though the syscall happened: it points at
     * the instruction after the svc (si_call_addr is the svc
     * itself), which in a bionic stub is cmn x0, #4096.  The old
     * pc += 4 skipped that cmn, so the stub's cneg/b.hi consumed
     * the caller's stale NZCV from the sigframe pstate: hi set
     * turned a successful res into __set_errno_internal(-res)
     * returning -1 (munmap res 0 -> -1, errno 0, jemalloc's
     * "Error in munmap(): Success" x4), hi clear leaked raw
     * -errno to callers expecting -1 + errno.  res here is
     * already in kernel shape (value or -errno); letting the
     * stub's own cmn run converts it exactly once.  The execve
     * goto-done paths rewrite pc outright and are unaffected. */
#ifdef __NR_munmap
    if (nr == __NR_munmap)
        rb_log("munmap writeback: post r0=%lx pc=%lx",
               (unsigned long)r[0],
               (unsigned long)uc->uc_mcontext.pc);
#endif
done:
    __sync_sub_and_fetch(&dent->depth, 1);
    rb_reassert_host_altstack();
#ifdef __NR_munmap
    /* Last handler touch before the trampoline returns into
     * sigreturn: re-read uc so an overwrite anywhere between
     * the writeback and here shows up as final != post.  The
     * execve goto-done paths have nr != munmap and stay quiet. */
    if (nr == __NR_munmap)
        rb_log("munmap writeback: final r0=%lx pc=%lx uc=%p",
               (unsigned long)r[0],
               (unsigned long)uc->uc_mcontext.pc, (void *)uc);
#endif
    __asm__ volatile("msr tpidr_el0, %0" :: "r"(saved_tpidr) : "memory");
}

/* Private handler stack: cloned guest threads carry no sigaltstack, so
 * the kernel enters rb_sigsys on the guest stack -- a 20 KiB arena stack
 * cannot hold this handler's PATH_MAX buffers (fault signature: HOST pc,
 * sp == si_addr inside the arena).  The trampoline below switches SP to
 * a dedicated stack before any real work.  Ownership is by tid so a
 * fork made while another thread held the stack cannot deadlock the
 * child: a dead owner's slot is stolen. */
#define RB_HSTK_SIZE (256 * 1024)
static unsigned char rb_hstk_buf[RB_HSTK_SIZE] __attribute__((aligned(16)));   /* owner tid lives with the globals above */

static void * __attribute__((used)) rb_hstk_acquire(void)
{
    long me = HOST_CALL(__NR_gettid, 0, 0, 0, 0, 0, 0);
    long mypid = HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0);
    for (;;) {
        int cur = rb_hstk_owner;
        if (cur == 0) {
            if (__sync_bool_compare_and_swap(&rb_hstk_owner, 0, (int)me)) {
                rb_hstk_owner_pid = (int)mypid;
                rb_hstk_depth = 1;
                return rb_hstk_buf + RB_HSTK_SIZE;
            }
            continue;
        }
        if (cur == (int)me && rb_hstk_owner_pid == (int)mypid) {
            /* True nested entry on the owner thread: hand out the
             * next slice down instead of the same stack top, which
             * overwrote the outer handler frame.  Depth 2 gets the
             * lower half; deeper nesting reuses it (the work entry
             * logs and exits/passthroughs before using real stack). */
            int d = __sync_add_and_fetch(&rb_hstk_depth, 1);
            return rb_hstk_buf + RB_HSTK_SIZE / (d > 1 ? 2 : 1);
        }
        /* Owner from another pid is a fork inheritance, not a live
         * holder in this process: steal outright.  Same-pid owner
         * alive? tgkill(pid, owner, 0): 0 = alive, -ESRCH = gone. */
        if (rb_hstk_owner_pid != (int)mypid ||
            HOST_CALL(__NR_tgkill, mypid, cur, 0, 0, 0, 0) < 0) {
            if (__sync_bool_compare_and_swap(&rb_hstk_owner, cur, (int)me)) {
                rb_hstk_owner_pid = (int)mypid;
                rb_hstk_depth = 1;
                return rb_hstk_buf + RB_HSTK_SIZE;
            }
            continue;
        }
        HOST_CALL(__NR_sched_yield, 0, 0, 0, 0, 0, 0);
    }
}

static void __attribute__((used)) rb_hstk_release(void)
{
    /* Only the outermost release frees the stack; a nested
     * passthrough return must not unlock under the outer handler. */
    if (__sync_sub_and_fetch(&rb_hstk_depth, 1) <= 0) {
        rb_hstk_depth = 0;
        rb_hstk_owner_pid = 0;
        __sync_lock_release(&rb_hstk_owner);
    }
}

__attribute__((naked)) static void rb_sigsys(int sig, siginfo_t *info, void *ctxv)
{
    /* guest stack frame: [sp]=x29 [sp+8]=x30, then sig/info/ctxv below.
     * x29 points at the first pair; args at [x29-16](sig) [x29-8](info)
     * [x29-32](ctxv).  Only a few stores happen on the guest stack. */
    __asm__ volatile(
        "adrp x9, rb_entry_sp\n"
        "mov x10, sp\n"
        "str x10, [x9, :lo12:rb_entry_sp]\n"
        "adrp x9, rb_entry_info\n"
        "str x1, [x9, :lo12:rb_entry_info]\n"
        "adrp x9, rb_entry_uc\n"
        "str x2, [x9, :lo12:rb_entry_uc]\n"
        "ldr w10, [x1, #24]\n"             /* siginfo.si_syscall, by value: */
        "adrp x9, rb_entry_syscall\n"      /* the fault frame later overwrites */
        "str w10, [x9, :lo12:rb_entry_syscall]\n"  /* the siginfo it points into */
        "stp x29, x30, [sp, #-16]!\n"
        "mov x29, sp\n"
        "stp x0, x1, [sp, #-16]!\n"
        "str x2, [sp, #-16]!\n"
        "bl rb_hstk_acquire\n"              /* x0 = private stack top */
        "mov x9, sp\n"                      /* x9 = guest sp to restore */
        "mov sp, x0\n"
        "sub sp, sp, #16\n"
        "str x9, [sp]\n"                    /* park guest sp */
        "ldp x0, x1, [x29, #-16]\n"         /* sig, info */
        "ldr x2, [x29, #-32]\n"             /* ctxv */
        "bl rb_sigsys_work\n"
        "ldr x9, [sp]\n"                    /* guest sp back */
        "mov sp, x9\n"
        "bl rb_hstk_release\n"
        "add sp, sp, #32\n"
        "ldp x29, x30, [sp], #16\n"
        "ret\n"
        ::: "memory");
}

/* ---------- seccomp filter ---------- */

static const int rb_trapped[] = {
#ifdef __NR_openat
    __NR_openat,
#endif
#ifdef __NR_openat2
    __NR_openat2,
#endif
#ifdef __NR_newfstatat
    __NR_newfstatat,
#endif
#ifdef __NR_statx
    __NR_statx,
#endif
#ifdef __NR_faccessat
    __NR_faccessat,
#endif
#ifdef __NR_faccessat2
    __NR_faccessat2,
#endif
#ifdef __NR_readlinkat
    __NR_readlinkat,
#endif
#ifdef __NR_unlinkat
    __NR_unlinkat,
#endif
#ifdef __NR_mkdirat
    __NR_mkdirat,
#endif
#ifdef __NR_renameat2
    __NR_renameat2,
#endif
#ifdef __NR_linkat
    __NR_linkat,
#endif
#ifdef __NR_symlinkat
    __NR_symlinkat,
#endif
#ifdef __NR_mknodat
    __NR_mknodat,
#endif
#ifdef __NR_fchmodat
    __NR_fchmodat,
#endif
#ifdef __NR_utimensat
    __NR_utimensat,
#endif
#ifdef __NR_close
    __NR_close,
#endif
#ifdef __NR_brk
    __NR_brk,
#endif
#ifdef __NR_chdir
    __NR_chdir,
#endif
#ifdef __NR_execve
    __NR_execve,
#endif
#ifdef __NR_execveat
    __NR_execveat,
#endif
#ifdef __NR_ioctl
    __NR_ioctl,
#endif
#ifdef __NR_mmap
    __NR_mmap,
#endif
#ifdef __NR_ftruncate
    __NR_ftruncate,
#endif
#ifdef __NR_getuid
    __NR_getuid,
#endif
#ifdef __NR_geteuid
    __NR_geteuid,
#endif
#ifdef __NR_getgid
    __NR_getgid,
#endif
#ifdef __NR_getegid
    __NR_getegid,
#endif
#ifdef __NR_setuid
    __NR_setuid,
#endif
#ifdef __NR_setgid
    __NR_setgid,
#endif
#ifdef __NR_setreuid
    __NR_setreuid,
#endif
#ifdef __NR_setregid
    __NR_setregid,
#endif
#ifdef __NR_setresuid
    __NR_setresuid,
#endif
#ifdef __NR_setresgid
    __NR_setresgid,
#endif
#ifdef __NR_setgroups
    __NR_setgroups,
#endif
#ifdef __NR_exit
    __NR_exit,
#endif
#ifdef __NR_exit_group
    __NR_exit_group,
#endif
#ifdef __NR_mount
    __NR_mount,
#endif
#ifdef __NR_umount2
    __NR_umount2,
#endif
#ifdef __NR_pivot_root
    __NR_pivot_root,
#endif
#ifdef __NR_unshare
    __NR_unshare,
#endif
#ifdef __NR_setns
    __NR_setns,
#endif
#ifdef __NR_chroot
    __NR_chroot,
#endif
#ifdef __NR_bind
    __NR_bind,
    __NR_connect,
    64, /* write */
    66, /* writev */
    __NR_getsockname,
    __NR_getpeername,
    __NR_fstat,
    __NR_fchown,
    __NR_fchownat,
    __NR_getresuid,
    __NR_getresgid,
    __NR_getgroups,
    __NR_setfsuid,
    __NR_setfsgid,
    __NR_prctl,
    __NR_capget,
    __NR_capset,
    __NR_seccomp,
    __NR_inotify_add_watch,
    __NR_statfs,
    __NR_truncate,
    __NR_getcwd,
    __NR_fchdir,
    __NR_dup,
    __NR_dup3,
    __NR_timerfd_create,
    __NR_reboot,
    __NR_mlock,
    __NR_mlockall,
    __NR_mlock2,
    __NR_renameat,
#endif
#ifdef __NR_dup2
    __NR_dup2,
#endif
#ifdef __NR_setxattr
    __NR_setxattr,
#endif
#ifdef __NR_lsetxattr
    __NR_lsetxattr,
#endif
#ifdef __NR_getxattr
    __NR_getxattr,
#endif
#ifdef __NR_lgetxattr
    __NR_lgetxattr,
#endif
#ifdef __NR_listxattr
    __NR_listxattr,
#endif
#ifdef __NR_llistxattr
    __NR_llistxattr,
#endif
#ifdef __NR_removexattr
    __NR_removexattr,
#endif
#ifdef __NR_lremovexattr
    __NR_lremovexattr,
#endif
#ifdef __NR_rt_sigaction
    __NR_rt_sigaction,
#endif
#ifdef __NR_rt_sigprocmask
    __NR_rt_sigprocmask,
#endif
#ifdef __NR_socket
    __NR_socket,
#endif
#ifdef __NR_setsockopt
    __NR_setsockopt,
#endif
#ifdef __NR_getsockopt
    __NR_getsockopt,
#endif
#ifdef __NR_sendto
    __NR_sendto,
#endif
#ifdef __NR_sendmsg
    __NR_sendmsg,
#endif
#ifdef __NR_recvfrom
    __NR_recvfrom,
#endif
#ifdef __NR_recvmsg
    __NR_recvmsg,
#endif
#ifdef __NR_prlimit64
    __NR_prlimit64,
#endif
#ifdef __NR_setrlimit
    __NR_setrlimit,
#endif
#ifdef __NR_fgetxattr
    __NR_fgetxattr,
#endif
#ifdef __NR_fsetxattr
    __NR_fsetxattr,
#endif
#ifdef __NR_flistxattr
    __NR_flistxattr,
#endif
#ifdef __NR_fremovexattr
    __NR_fremovexattr,
#endif
    /* 宿主 app seccomp 直接殺（SECCOMP_RET_KILL，SIGSYS 無 handler、
     * 無死因行）的 syscall 家族：客體 init 呼叫不在 trap 名單的這類
     * syscall，整行程被殺、只剩 159（diag 20261227-1655：16 服務
     * 走到 audioserver、init 結束 159，init.out 無 SIGSYS 死因行，
     * host-pc handler 的 _exit(70) 也沒發生，證明沒進 handler）。
     * 納入 trap 後 handler 預設回 -ENOSYS 並入誌 nr/pc，下一場
     * 直接判是哪支，也不再整台死。 */
#ifdef __NR_io_setup
    __NR_io_setup, __NR_io_destroy, __NR_io_submit, __NR_io_cancel,
    __NR_io_getevents,
#endif
#ifdef __NR_add_key
    __NR_add_key, __NR_request_key, __NR_keyctl,
#endif
#ifdef __NR_init_module
    __NR_init_module, __NR_delete_module,
#endif
#ifdef __NR_finit_module
    __NR_finit_module,
#endif
#ifdef __NR_kexec_load
    __NR_kexec_load,
#endif
#ifdef __NR_kexec_file_load
    __NR_kexec_file_load,
#endif
#ifdef __NR_swapon
    __NR_swapon, __NR_swapoff,
#endif
#ifdef __NR_quotactl
    __NR_quotactl,
#endif
#ifdef __NR_perf_event_open
    __NR_perf_event_open,
#endif
#ifdef __NR_bpf
    __NR_bpf,
#endif
#ifdef __NR_ptrace
    __NR_ptrace,
#endif
#ifdef __NR_process_vm_readv
    __NR_process_vm_readv, __NR_process_vm_writev,
#endif
#ifdef __NR_move_pages
    __NR_move_pages, __NR_migrate_pages,
#endif
#ifdef __NR_mbind
    __NR_mbind, __NR_get_mempolicy, __NR_set_mempolicy,
#endif
#ifdef __NR_userfaultfd
    __NR_userfaultfd,
#endif
#ifdef __NR_fanotify_init
    __NR_fanotify_init,
#endif
#ifdef __NR_name_to_handle_at
    __NR_name_to_handle_at, __NR_open_by_handle_at,
#endif
#ifdef __NR_acct
    __NR_acct,
#endif
#ifdef __NR_settimeofday
    __NR_settimeofday,
#endif
#ifdef __NR_adjtimex
    __NR_adjtimex,
#endif
#ifdef __NR_clock_settime
    __NR_clock_settime,
#endif
#ifdef __NR_sethostname
    __NR_sethostname, __NR_setdomainname,
#endif
#ifdef __NR_lookup_dcookie
    __NR_lookup_dcookie,
#endif
    /* 第二批（diag 20261227-1740：#58 擴充後 init 仍 159、
     * 無死因行）。Android app seccomp 封鎖家族全納入 trap，
     * handler 預設回 -ENOSYS 並入誌 nr/pc，下一場直接判
     * 是哪支、不再整台死。數字是 arm64 generic 號寫死，
     * 工具鏈 headers 缺新號也不漏。clone/clone3 不納：
     * handler 內重發子行程會回到 handler，形狀不成立；
     * 已允許的熱路徑（read/write/futex/gettid 等）不納。 */
    30 /* ioprio_set */, 31 /* ioprio_get */,
    58 /* vhangup */,
    92 /* personality */, 116 /* syslog */,
    180, 181, 182, 183, 184, 185, /* mq_* */
    186, 187, 188, 189, /* msg* */
    190, 191, 192, 193, /* sem* */
    194, 195, 196, 197, /* shm* */
    228 /* mlock */, 229 /* munlock */,
    230 /* mlockall */, 231 /* munlockall */,
    232 /* mincore */, 234 /* remap_file_pages */,
    262 /* fanotify_init */, 263 /* fanotify_mark */,
    266 /* clock_adjtime */, 272 /* kcmp */,
    274 /* sched_setattr */, 275 /* sched_getattr */,
    283 /* membarrier */,
    288 /* pkey_mprotect */, 289 /* pkey_alloc */,
    290 /* pkey_free */, 292 /* io_pgetevents */,
    293 /* rseq */,
    424 /* pidfd_send_signal */,
    425, 426, 427, /* io_uring_* */
    428, 429, 430, 431, 432, 433, /* open_tree/move_mount/fs* */
    434 /* pidfd_open */, 436 /* close_range */,
    438 /* pidfd_getfd */, 440 /* process_madvise */,
    441 /* epoll_pwait2 */, 442 /* mount_setattr */,
    443 /* quotactl_fd */,
    444, 445, 446, /* landlock_* */
    447 /* memfd_secret */, 448 /* process_mrelease */,
    449 /* futex_waitv */, 450 /* set_mempolicy_home_node */,
    451 /* cachestat */, 452 /* fchmodat2 */,
    453 /* map_shadow_stack */,
    454, 455, 456, /* futex_wake/requeue/pi */
    457, 458, /* statmount/listmount */
    459, 460, 461, /* lsm_* */
    462 /* mseal */,
    463, 464, 465, 466, /* *xattrat */
    /* 第三批漏網（ENOSYS 安全）：robust_list/splice 家族/time64/
     * clone3。clone/futex/epoll/wait4 不納，handler 內形狀不成立。 */
    75, 76, 77, 99, 100, 213, 240, 244, 267,
    285, 286, 287,
    403, 404, 405, 406, 407, 408, 409, 410, 411, 412,
    413, 414, 415, 416, 417, 418, 419, 420, 421, 422, 423,
    435 /* clone3 */,
    /* virtualised altstack/tid_addr + early-init passthroughs */
#ifdef __NR_sigaltstack
    __NR_sigaltstack,
#endif
#ifdef __NR_set_tid_address
    __NR_set_tid_address,
#endif
#ifdef __NR_mprotect
    __NR_mprotect,
#endif
#ifdef __NR_munmap
    __NR_munmap,
#endif
#ifdef __NR_getrandom
    __NR_getrandom,
#endif
#ifdef __NR_uname
    __NR_uname,
#endif
#ifdef __NR_clock_gettime
    __NR_clock_gettime,
#endif
#ifdef __NR_gettimeofday
    __NR_gettimeofday,
#endif
#ifdef __NR_sched_getaffinity
    __NR_sched_getaffinity,
#endif
#ifdef __NR_sysinfo
    __NR_sysinfo,
#endif
#ifdef __NR_getrlimit
    __NR_getrlimit,
#endif
#ifdef __NR_madvise
    __NR_madvise,
#endif
#ifdef __NR_kill
    __NR_kill,
#endif
#ifdef __NR_tgkill
    __NR_tgkill,
#endif
};

static int rb_install_filter(void)
{
    /* layout: [0]=LD nr; [1..N]=JEQ trapped (jump to trapcheck);
     * [N+1]=JA allow; trapcheck at T=N+2:
     *   LD ip_hi; JEQ 0x20 -> win; JEQ 0 -> exec; JA allow;
     * win:  LD ip_lo; JGE 0x80000000 -> allow; RET TRAP;
     * exec: LD ip_lo; JGE RB_EXEC_HI -> allow; JGE RB_EXEC_LO -> trap; JA allow; RET TRAP; JA allow;
     * allow: RET ALLOW */
    int n = sizeof(rb_trapped) / sizeof(rb_trapped[0]);
    /* 每號 JEQ+JA 一對：classic BPF 的 jt/jf 是 __u8，偏移上限
     * 255；舊形狀單 JEQ 直跳 trapcheck，n=258 時前三條 jt
     * 截斷、openat/newfstatat 靜默變 ALLOW 不翻譯路徑，init
     * 早期 exit_group(1)（Build #66）。JA 偏移在 32 位元 k
     * 欄位、不受限。 */
    int T = 1 + 2 * n + 1;
    int ALLOW = T + 12;
    int total = T + 13;
    struct sock_filter *f = calloc(total, sizeof(*f));
    int i;
    struct sock_fprog prog;

    if (!f) return -1;
#define F_LD(off) (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (off))
#define F_JEQ(k, jt, jf) (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (k), (jt), (jf))
#define F_JGE(k, jt, jf) (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (k), (jt), (jf))
#define F_JA(off) (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JA, (off), 0, 0)
#define F_RET(v) (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, (v))
    f[0] = F_LD(offsetof(struct seccomp_data, nr));
    for (i = 0; i < n; i++) {
        int idx = 1 + 2 * i;
        f[idx] = F_JEQ(rb_trapped[i], 0, 1);
        f[idx + 1] = F_JA(T - (idx + 1) - 1);
    }
    f[1 + 2 * n] = F_JA(ALLOW - (1 + 2 * n) - 1);
    f[T + 0] = F_LD(offsetof(struct seccomp_data, instruction_pointer) + 4);
    f[T + 1] = F_JEQ((unsigned int)(GUEST_BASE >> 32), 2, 0);          /* -> T+4 window */
    f[T + 2] = F_JEQ(0, 4, 0);                                          /* -> T+7 exec */
    f[T + 3] = F_JA(ALLOW - (T + 3) - 1);
    f[T + 4] = F_LD(offsetof(struct seccomp_data, instruction_pointer));
    f[T + 5] = F_JGE(0x80000000U, ALLOW - (T + 5) - 1, 0);
    f[T + 6] = F_RET(SECCOMP_RET_TRAP);
    f[T + 7] = F_LD(offsetof(struct seccomp_data, instruction_pointer));
    f[T + 8] = F_JGE((unsigned int)RB_EXEC_HI, ALLOW - (T + 8) - 1, 0);
    f[T + 9] = F_JGE((unsigned int)RB_EXEC_LO, 0, 1);                   /* trap T+10 / JA T+11 */
    f[T + 10] = F_RET(SECCOMP_RET_TRAP);
    f[T + 11] = F_JA(0);
    f[ALLOW] = F_RET(SECCOMP_RET_ALLOW);

    {
        int has132 = 0;
        for (i = 0; i < n; i++) if (rb_trapped[i] == 132) has132 = 1;
        rb_log("filter: %d trapped, sigaltstack132=%d", n, has132);
    }
    prog.len = total;
    prog.filter = f;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) { free(f); return -1; }
    if (syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog) < 0) { free(f); return -1; }
    free(f);
    return 0;
}

/* Deterministic jump to the guest entry: AAPCS args x0=entry, x1=sp,
 * x2=argc, x3=argv, x4=envp.  On exit x0=argc, x1=argv, x2=envp, sp and
 * pc set — exactly what a guest _start / linker entry expects.
 * TPIDR_EL0 is cleared last: a kernel exec gives the new program 0,
 * and guest early-init code that touches TLS before bionic installs
 * its own TCB must not silently read/write the host's TLS block
 * (errno, stack-guard slot, pthread self) instead. */
__asm__(".text\n"
        ".globl rb_jump\n"
        ".type rb_jump, %function\n"
        "rb_jump:\n"
        "  mov x16, x0\n"
        "  mov sp, x1\n"
        "  mov x0, x2\n"
        "  mov x1, x3\n"
        "  mov x2, x4\n"
        /* kernel exec zeroes the rest; host leftovers in x3-x30
         * (incl. fp/lr) must not leak into guest early init */
        "  mov x3, xzr\n  mov x4, xzr\n  mov x5, xzr\n  mov x6, xzr\n"
        "  mov x7, xzr\n  mov x8, xzr\n  mov x9, xzr\n  mov x10, xzr\n"
        "  mov x11, xzr\n  mov x12, xzr\n  mov x13, xzr\n  mov x14, xzr\n"
        "  mov x15, xzr\n  mov x17, xzr\n  mov x18, xzr\n  mov x19, xzr\n"
        "  mov x20, xzr\n  mov x21, xzr\n  mov x22, xzr\n  mov x23, xzr\n"
        "  mov x24, xzr\n  mov x25, xzr\n  mov x26, xzr\n  mov x27, xzr\n"
        "  mov x28, xzr\n  mov x29, xzr\n  mov x30, xzr\n"
        "  msr tpidr_el0, xzr\n"
        "  br x16\n"
        ".size rb_jump, .-rb_jump\n");
extern void rb_jump(uintptr_t entry, uintptr_t sp, long argc, void *argv, void *envp);

/* Fault logger: installed before the jump to the guest.  A guest
 * SIGSEGV/SIGILL/SIGBUS (or a host-side bug in the trap handler)
 * otherwise kills the process with no trace in init.out.  Uses raw
 * syscalls only — at fault time TPIDR_EL0 may be the guest's, so no
 * host libc here.  If the guest later installs its own handler for
 * the signal, that disposition replaces this one (normal semantics).
 * After logging we restore SIG_DFL and re-raise so waitpid status
 * still reports the real signal. */
/* Fault dumps were emitted one write per string and one write per
 * hex digit, so concurrent guest threads' logs spliced mid-line
 * (diag13-16: FAULT sections unreadable, fields from two processes
 * interleaved).  While rb_fault_capture is set, rb_puts2/rb_puthex
 * append to a static buffer instead; rb_fault flushes it with a
 * single write loop at the end.  Overflow drops the tail, never
 * blocks the dying thread. */
static char rb_fault_buf[32768];
static int rb_fault_len;
static int rb_fault_capture;

static RB_NSP void rb_out_mem(const char *s, size_t n)
{
    if (rb_fault_capture) {
        size_t i;
        for (i = 0; i < n; i++) {
            if (rb_fault_len < (int)sizeof(rb_fault_buf))
                rb_fault_buf[rb_fault_len++] = s[i];
        }
        return;
    }
    HOST_CALL(__NR_write, rb_log_fd, (long)s, (long)n, 0, 0, 0);
}

static RB_NSP void rb_puts2(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    rb_out_mem(s, n);
}
static RB_NSP void rb_puthex(uintptr_t v)
{
    char buf[20];
    int i = 0;
    if (!v) { rb_puts2("0"); return; }
    while (v && i < (int)sizeof(buf)) {
        int d = (int)(v & 15);
        buf[i++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v >>= 4;
    }
    if (rb_fault_capture) {
        while (i > 0)
            rb_out_mem(&buf[--i], 1);
    } else {
        while (i > 0) {
            char c = buf[--i];
            HOST_CALL(__NR_write, rb_log_fd, (long)&c, 1, 0, 0, 0);
        }
    }
}

static RB_NSP void rb_fault_flush(void)
{
    int off = 0;
    rb_fault_capture = 0;
    while (off < rb_fault_len) {
        long w = HOST_CALL(__NR_write, rb_log_fd,
                           (long)(rb_fault_buf + off),
                           (long)(rb_fault_len - off), 0, 0, 0);
        if (w <= 0) break;
        off += (int)w;
    }
    rb_fault_len = 0;
}
/* Safe peek at guest memory from the fault handler: pread on
 * /proc/self/mem returns -EIO for unmapped pages (zeros for mapped
 * PROT_NONE) instead of faulting again inside the handler (and unlike
 * process_vm_readv it is not on the host app seccomp blocklist,
 * where a SIGSYS here would truncate the fault log).  Returns
 * bytes read. */
static RB_NSP long rb_peek(uintptr_t addr, void *buf, size_t len)
{
    long fd = HOST_CALL(__NR_openat, AT_FDCWD, (long)"/proc/self/mem",
                        O_RDONLY, 0, 0, 0);
    long n;
    if (fd < 0) return fd;
    n = HOST_CALL(__NR_pread64, fd, (long)buf, (long)len, (long)addr, 0, 0);
    HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
    return n;
}

/* Instruction word at addr (call sites: lr-4 holds the bl, whose
 * imm26 names the callee entry — enough to identify the abort
 * caller chain offline against the guest binary). */
static RB_NSP void rb_putinsn(uintptr_t addr)
{
    unsigned int w = 0;
    if (addr >= 4 && rb_peek(addr, &w, sizeof(w)) == (long)sizeof(w)) {
        rb_puts2(" insn@0x"); rb_puthex(addr);
        rb_puts2("=0x"); rb_puthex(w);
    }
}

/* Name the host mapping holding the fault pc / si_addr (diag8new18:
 * HOST-pc faults in zygote attempts carried raw host VAs with no
 * way to tell libc vs PIE data vs handler stack).  Raw-syscall maps
 * scan only; output goes through the fault buffer. */
static RB_NSP int rb_fm_cb(char *line, void *ctx)
{
    uintptr_t target = *(uintptr_t *)ctx;
    uintptr_t a = 0, b = 0;
    int i = 0, nd = 0;
    while (line[i] && line[i] != '-') {
        int c = line[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
        a = (a << 4) | (uintptr_t)(c <= '9' ? c - '0' : c - 'a' + 10);
        i++; nd++;
    }
    if (!nd || !line[i]) return 0;
    i++;
    while (line[i] && line[i] != ' ') {
        int c = line[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
        b = (b << 4) | (uintptr_t)(c <= '9' ? c - '0' : c - 'a' + 10);
        i++;
    }
    if (target >= a && target < b) {
        rb_puts2("rbself: faultmap: ");
        rb_puts2(line);
        rb_puts2("\n");
        return 1;
    }
    return 0;
}

static RB_NSP void rb_fault_maps(uintptr_t pc, uintptr_t addr)
{
    if (pc) rb_maps_each(rb_fm_cb, &pc);
    if (addr && addr != pc) rb_maps_each(rb_fm_cb, &addr);
}

static void rb_fault(int sig, siginfo_t *info, void *ctxv)
{
    ucontext_t *uc = (ucontext_t *)ctxv;
    greg_t *r = (greg_t *)uc->uc_mcontext.regs;
    uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc;
    if (rb_fault_capture) {   /* fault inside the fault dump: hopeless, exit quietly */
        HOST_CALL(__NR_exit_group, 128 + sig, 0, 0, 0, 0, 0);
        _exit(128 + sig);
    }
    rb_fault_capture = 1;
    rb_fault_len = 0;
    rb_puts2("\nrbself: FAULT sig=");
    rb_puthex((uintptr_t)sig);
    rb_puts2(" pid="); rb_puthex((uintptr_t)HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0));
    rb_puts2(" tid="); rb_puthex((uintptr_t)HOST_CALL(__NR_gettid, 0, 0, 0, 0, 0, 0));
    rb_puts2(" addr=0x");
    rb_puthex((uintptr_t)(info ? info->si_addr : 0));
    rb_puts2((pc >= GUEST_BASE && pc < GUEST_END) ||
             (pc >= RB_EXEC_LO && pc < RB_EXEC_HI) ? " guest-pc=0x" : " HOST-pc=0x");
    rb_puthex(pc);
    rb_puts2(" lr=0x");
    rb_puthex((uintptr_t)r[30]);
    rb_puts2(" sp=0x");
    rb_puthex((uintptr_t)uc->uc_mcontext.sp);
    rb_puts2(" si_code="); rb_puthex((uintptr_t)(info ? info->si_code : 0));
    {
        int i;
        rb_puts2("\nrbself: regs:");
        for (i = 0; i < 31; i++) {
            rb_puts2(" x"); rb_puthex((uintptr_t)i);
            rb_puts2("=0x"); rb_puthex((uintptr_t)r[i]);
        }
        rb_puts2("\nrbself: insns:");
        rb_putinsn(pc >= 4 ? pc - 4 : pc);
        rb_putinsn(pc);
        rb_putinsn((uintptr_t)r[30] >= 4 ? (uintptr_t)r[30] - 4 : 0);
        rb_puts2("\n");
    }
    rb_fault_maps(pc, info ? (uintptr_t)info->si_addr : 0);
    {
        uintptr_t words[64];
        long n = rb_peek((uintptr_t)uc->uc_mcontext.sp, words, sizeof(words));
        int i;
        rb_puts2("rbself: stack[sp..sp+512) read="); rb_puthex((uintptr_t)n);
        if (n == (long)sizeof(words))
            for (i = 0; i < 64; i++) {
                rb_puts2(" ["); rb_puthex((uintptr_t)i);
                rb_puts2("]=0x"); rb_puthex(words[i]);
            }
        rb_puts2("\n");
    }
    {
        /* Return-address scan: saved lr words in spilled frames
         * above sp name the call chain into the faulting indirect
         * call (diag8new15's pc=0 newborn-thread fault has x29=0,
         * so the fp-chain below is empty; code-like words in the
         * stack window are the only chain left). */
        uintptr_t sp = (uintptr_t)uc->uc_mcontext.sp;
        int shown = 0;
        uintptr_t off;
        for (off = 0; off < 0x3000 && shown < 48; off += 8) {
            uintptr_t w;
            if (rb_peek(sp + off, &w, sizeof(w)) != (long)sizeof(w)) break;
            if ((w >= GUEST_BASE && w < GUEST_END) ||
                (w >= RB_EXEC_LO && w < RB_EXEC_HI)) {
                rb_puts2("rbself: stack-code sp+");
                rb_puthex(off);
                rb_puts2("=0x"); rb_puthex(w); rb_puts2("\n");
                shown++;
            }
        }
    }
    {
        /* x1 as a would-be C string: the 8.0 cmdline-era 139 had
         * x0=0/x1=stack and no way to tell which call it was from
         * regs alone.  Printable bytes verbatim, rest as '.'. */
        char sbuf[65];
        long n = r[1] ? rb_peek((uintptr_t)r[1], sbuf, 64) : -1;
        int i;
        rb_puts2("rbself: x1-str read="); rb_puthex((uintptr_t)n);
        if (n > 0) {
            rb_puts2(" [");
            for (i = 0; i < n && sbuf[i]; i++) {
                char one[2] = { (sbuf[i] >= 32 && sbuf[i] < 127)
                                ? sbuf[i] : '.', 0 };
                rb_puts2(one);
            }
            rb_puts2("]");
        }
        rb_puts2("\n");
    }
    {
        /* TLS state at fault time: whose TCB is installed, and what
         * its first slots hold (slot0=self, 1=thread id, 2=errno,
         * 5=stack-guard slot on bionic layouts that reserve it). */
        uintptr_t tpidr;
        uintptr_t slots[8];
        long n;
        int i;
        __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tpidr));
        rb_puts2("\nrbself: tpidr=0x"); rb_puthex(tpidr);
        rb_puts2(" ("); rb_puts2(rb_tpidr_class(tpidr)); rb_puts2(")");
        rb_puts2(" host_tpidr=0x"); rb_puthex(rb_host_tpidr);
        n = tpidr ? rb_peek(tpidr, slots, sizeof(slots)) : -1;
        rb_puts2(" tls_slots_read="); rb_puthex((uintptr_t)n);
        if (n == (long)sizeof(slots)) {
            for (i = 0; i < 8; i++) {
                rb_puts2(" ["); rb_puthex((uintptr_t)i);
                rb_puts2("]=0x"); rb_puthex(slots[i]);
            }
        }
        rb_puts2("\n");
    }
    {
        /* pthread_internal_t window (bionic 8.0 layout: tls[] sits at
         * struct+0x98, start_routine at +0x60, start_routine_arg at
         * +0x68 — i.e. tpidr-0x38 / tpidr-0x30).  diag8new13's zygote
         * fault is a newborn thread branching to pc=0 after bionic
         * __pthread_start; this window shows whether start_routine
         * itself is 0 (bad create) and what it was supposed to run. */
        uintptr_t tpidr;
        __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tpidr));
        if (tpidr > 0x1000) {
            uintptr_t base = tpidr - 0x180;
            uintptr_t words[48];
            long n = rb_peek(base, words, sizeof(words));
            int i;
            rb_puts2("rbself: pthread-win read="); rb_puthex((uintptr_t)n);
            rb_puts2(" [off-from-tpidr:");
            if (n == (long)sizeof(words))
                for (i = 0; i < 48; i++) {
                    long off = (long)i * 8 - 0x180;
                    rb_puts2(" "); rb_puthex((uintptr_t)(unsigned long)off);
                    rb_puts2("=0x"); rb_puthex(words[i]);
                }
            rb_puts2("]\n");
            if (n == (long)sizeof(words)) {
                /* bionic 8.0 layout (verified diag8new15): struct =
                 * tpidr-0x98 (tls[] at +0x98), tid/cached_pid packed
                 * at +0x10, attr +0x18..+0x50, join_state +0x50=3,
                 * cleanup +0x58, start_routine +0x60 (tpidr-0x38,
                 * words[41]), start_routine_arg +0x68 (tpidr-0x30,
                 * words[42]), mmap_size +0x88. */
                uintptr_t arg = words[42];
                rb_puts2("rbself: pthread start_routine@-0x38=0x");
                rb_puthex(words[41]);
                rb_puts2(" arg@-0x30=0x"); rb_puthex(arg); rb_puts2("\n");
                if (arg > 0x10000 && arg < (uintptr_t)1 << 48) {
                    uintptr_t aw[32];
                    if (rb_peek(arg, aw, sizeof(aw)) == (long)sizeof(aw)) {
                        rb_puts2("rbself: start-arg-obj[0..32):");
                        for (i = 0; i < 32; i++) {
                            rb_puts2(" 0x"); rb_puthex(aw[i]);
                        }
                        rb_puts2("\n");
                    }
                }
            }
        }
    }
    {
        /* Frame-pointer chain (x29 -> {prev x29, lr}), peeked safely:
         * names the abort/__stack_chk_fail caller chain beyond lr. */
        uintptr_t fp = (uintptr_t)r[29];
        int i;
        rb_puts2("rbself: fp-chain:");
        for (i = 0; i < 8 && fp; i++) {
            uintptr_t pair[2];
            if (rb_peek(fp, pair, sizeof(pair)) != (long)sizeof(pair)) {
                rb_puts2(" [unreadable fp=0x"); rb_puthex(fp); rb_puts2("]");
                break;
            }
            rb_puts2(" lr=0x"); rb_puthex(pair[1]);
            rb_putinsn(pair[1] >= 4 ? pair[1] - 4 : 0);
            if (pair[0] <= fp) break;   /* chain must ascend the stack */
            fp = pair[0];
        }
        rb_puts2("\n");
    }
    {
        /* Property-area header at fault time, read raw from the
         * backing file (no libc: TPIDR may be the guest's). */
        long fd = rb_props_host[0]
            ? HOST_CALL(__NR_openat, AT_FDCWD, (long)rb_props_host,
                        O_RDONLY, 0, 0, 0)
            : -1;
        rb_puts2("rbself: props fd="); rb_puthex((uintptr_t)fd);
        if (fd >= 0) {
            unsigned int hdr[4] = {0, 0, 0, 0};
            long size = HOST_CALL(__NR_lseek, fd, 0, SEEK_END, 0, 0, 0);
            long n = HOST_CALL(__NR_pread64, fd, (long)hdr, sizeof(hdr),
                               0, 0, 0);
            rb_puts2(" size="); rb_puthex((uintptr_t)size);
            rb_puts2(" hdr_read="); rb_puthex((uintptr_t)n);
            rb_puts2(" bytes_used="); rb_puthex(hdr[0]);
            rb_puts2(" serial="); rb_puthex(hdr[1]);
            rb_puts2(" magic="); rb_puthex(hdr[2]);
            rb_puts2(" version="); rb_puthex(hdr[3]);
            HOST_CALL(__NR_close, fd, 0, 0, 0, 0, 0);
        }
        rb_puts2("\n");
    }
    {
        rb_puts2("rbself: entry_sp=0x"); rb_puthex(rb_entry_sp);
        rb_puts2(" entry_info=0x"); rb_puthex(rb_entry_info);
        rb_puts2(" entry_uc=0x"); rb_puthex(rb_entry_uc);
        rb_puts2(" entry_si_syscall="); rb_puthex(rb_entry_syscall);
        rb_puts2("\n");
    }
    rb_puts2("rbself: last traps:\n");
    {
        int ti, ttot = rb_trace_pos, tstart = ttot > 64 ? ttot - 64 : 0;
        for (ti = tstart; ti < ttot; ti++) {
            struct rb_trace_ent *e = &rb_trace[ti & 1023];
            rb_puts2("  nr="); rb_puthex((uintptr_t)(unsigned)e->nr);
            rb_puts2(" pid="); rb_puthex((uintptr_t)(unsigned)e->pid);
            rb_puts2(" tid="); rb_puthex((uintptr_t)(unsigned)e->tid);
            rb_puts2(" a0="); rb_puthex((uintptr_t)e->a0);
            rb_puts2(" a1="); rb_puthex((uintptr_t)e->a1);
            rb_puts2(" a2="); rb_puthex((uintptr_t)e->a2);
            rb_puts2(" a3="); rb_puthex((uintptr_t)e->a3);
            rb_puts2(" -> "); rb_puthex((uintptr_t)e->res);
            rb_puts2(" pc="); rb_puthex(e->pc);
            rb_puts2(" lr="); rb_puthex(e->lr);
            if (e->path[0]) { rb_puts2(" path="); rb_puts2(e->path); }
            rb_puts2("\n");
        }
    }
    rb_fault_flush();
    signal(sig, SIG_DFL);
    {
        long mypid = HOST_CALL(__NR_getpid, 0, 0, 0, 0, 0, 0);
        long mytid = HOST_CALL(__NR_gettid, 0, 0, 0, 0, 0, 0);
        HOST_CALL(__NR_tgkill, mypid, mytid, (long)sig, 0, 0, 0);
    }
    HOST_CALL(__NR_exit_group, 128 + sig, 0, 0, 0, 0, 0);
    _exit(128 + sig);
}
/* Front end for rb_chain_wrap: log the faulting pc/lr/sp/addr with
 * raw syscalls only (TPIDR_EL0 is the guest thread's at delivery —
 * no libc, no TLS, no stack canary: RB_NSP), then return the guest
 * handler to branch to (rb_fault if none was recorded).  Rate-limited
 * per signal: ART's implicit-check handlers legitimately take faults
 * during preload (null/suspend checks) and this must not flood
 * init.out — the fatal one is still within the first 300 deliveries
 * of a boot attempt in every capture so far. */
__attribute__((used)) RB_NSP uintptr_t rb_chain_log(int sig, siginfo_t *info, void *ctxv)
{
    static int seen[65];
    static volatile int in_log;
    int slot = (sig >= 0 && sig < 65) ? sig : 0;
    uintptr_t target = rb_chain_target[slot];
    /* Reentry guard: a fault taken while logging must not recurse
     * into the logging path.  Deliberately svc-light below (diag8new11
     * flood): no getpid/gettid, no /proc/self/mem peeks — only the
     * write svc in rb_puts2/rb_puthex, whose nested passthrough is
     * the designed-for shape.  A SIGSEGV can be delivered while this
     * thread is already inside rb_sigsys_work (depth>0); every extra
     * trapped svc there risks the nested-entry recursion. */
    if (in_log) return target ? target : (uintptr_t)rb_fault;
    in_log = 1;
    {
        /* A fault whose pc is host code is an rbself bug (e.g. a null
         * deref inside rb_sigsys_work, diag8new12: addr 0xe6 during
         * netd ioctl handling), not a guest fault.  Branching to the
         * guest handler with a host context corrupts it; send these
         * to rb_fault, whose dump (regs/insns/last-traps ring)
         * localizes the host bug. */
        ucontext_t *uc0 = (ucontext_t *)ctxv;
        uintptr_t pc0 = (uintptr_t)uc0->uc_mcontext.pc;
        if (!((pc0 >= GUEST_BASE && pc0 < GUEST_END) ||
              (pc0 >= RB_EXEC_LO && pc0 < RB_EXEC_HI))) {
            in_log = 0;
            return (uintptr_t)rb_fault;
        }
    }
    if (++seen[slot] <= 300) {
        ucontext_t *uc = (ucontext_t *)ctxv;
        greg_t *r = (greg_t *)uc->uc_mcontext.regs;
        uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc;
        rb_puts2("\nrbself: CHAIN sig=");
        rb_puthex((uintptr_t)sig);
        rb_puts2(" addr=0x");
        rb_puthex((uintptr_t)(info ? info->si_addr : 0));
        rb_puts2(" code=");
        rb_puthex((uintptr_t)(info ? info->si_code : 0));
        rb_puts2((pc >= GUEST_BASE && pc < GUEST_END) ||
                 (pc >= RB_EXEC_LO && pc < RB_EXEC_HI) ? " guest-pc=0x" : " HOST-pc=0x");
        rb_puthex(pc);
        rb_puts2(" lr=0x");
        rb_puthex((uintptr_t)r[30]);
        rb_puts2(" sp=0x");
        rb_puthex((uintptr_t)uc->uc_mcontext.sp);
        rb_puts2(" target=0x");
        rb_puthex(target);
        rb_puts2("\n");
    }
    in_log = 0;
    return target ? target : (uintptr_t)rb_fault;
}

static void rb_install_fault_logger(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = rb_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}

/* ---------- main ---------- */

int main(int argc, char **argv, char **envp)
{
    struct rb_loaded img;
    uintptr_t stack_top, sp;
    int guest_argc, envc = 0;
    char **guest_argv, **guest_envp;
    int i;

    /* Default on: rb_log goes to stderr, which GuestRunner pumps into
     * init.out — the diagnostics zip is how native-mode problems get
     * reported.  RBSELF_QUIET=1 silences it. */
    rb_debug_on = getenv("RBSELF_QUIET") == NULL;
    {
        int lfd = fcntl(2, F_DUPFD, 1000);
        if (lfd >= 0) rb_log_fd = lfd;
    }
    if (argc < 4 || strcmp(argv[2], "--")) {
        fprintf(stderr, "usage: %s <tree> -- <guest argv...>\n", argv[0]);
        return 2;
    }
    rb_tree = argv[1];
    rb_real_uid = getuid();
    {
        const char *ap = getenv("GUEST_ABSTRACT");
        if (ap)
            snprintf(rb_abstract_prefix, sizeof(rb_abstract_prefix), "%s", ap);
    }
    {
        const char *vp = getenv("GUEST_VPN");

        if (vp)
            snprintf(rb_vpn_dir, sizeof(rb_vpn_dir), "%s", vp);
    }
    snprintf(rb_props_host, sizeof(rb_props_host), "%s/dev/__properties__", rb_tree);
    snprintf(rb_execctx_host, sizeof(rb_execctx_host), "%s/dev/.rb-execctx", rb_tree);
    snprintf(rb_rndbits_host, sizeof(rb_rndbits_host), "%s/dev/.rb-mmap-rnd-bits", rb_tree);
    snprintf(rb_rndcompat_host, sizeof(rb_rndcompat_host), "%s/dev/.rb-mmap-rnd-compat-bits", rb_tree);
    {
        char *slash;
        snprintf(rb_socks_dir, sizeof(rb_socks_dir), "%s", rb_tree);
        slash = strrchr(rb_socks_dir, '/');
        if (slash && slash != rb_socks_dir) {
            strcpy(slash + 1, "run/socks");
            mkdir(rb_socks_dir, 0755);
        } else {
            rb_socks_dir[0] = 0;
        }
    }
    /* Fresh boot: /dev is tmpfs, so the property area is born empty
     * every boot.  Reset+seed it here (once per rbself launch, i.e.
     * once per guest boot) instead of letting a previous boot's
     * contents leak into this one. */
    {
        char devdir[PATH_MAX_RB];
        snprintf(devdir, sizeof(devdir), "%s/dev", rb_tree);
        mkdir(devdir, 0755);
        /* /dev/socket: first stage mkdirs it on real hardware;
         * native mode bypasses first stage, and init second stage
         * binds property_service there (Build #34 died ENOENT).
         * Seed it here too so the fix applies to the tree already
         * on the device, no re-import. */
        snprintf(devdir, sizeof(devdir), "%s/dev/socket", rb_tree);
        mkdir(devdir, 0755);
        /* Old single-file backing: remove so mkdir can take its place. */
        unlink(rb_props_host);
        mkdir(rb_props_host, 0755);
    }
    /* mmap_rnd_bits backing files: 7.0+ init writes its arch minimum
     * and reads it back to verify; start both at 28 (arm64 minimum)
     * so the write-verify sequence sees the guest's own value. */
    {
        const char *paths[2] = { rb_rndbits_host, rb_rndcompat_host };
        int i;
        for (i = 0; i < 2; i++) {
            int pfd = open(paths[i], O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (pfd >= 0) {
                if (write(pfd, "28\n", 3) < 0) { /* ignore */ }
                close(pfd);
            }
        }
    }
    guest_argv = argv + 3;
    guest_argc = argc - 3;
    while (envp[envc]) envc++;
    guest_envp = envp;
    if (getenv("INIT_SECOND_STAGE") && !getenv("INIT_STARTED_AT")) {
        /* 8.0/8.1 second-stage init unconditionally does
         * property_set("ro.boottime.init", getenv("INIT_STARTED_AT"))
         * and the same for INIT_SELINUX_TOOK: both are set by the
         * first stage before it execs the second, and a missing
         * variable is a null const char* fed to a std::string
         * constructor -- strlen(NULL), guest-pc in char_traits,
         * x0=0, right after the /proc/cmdline read with no syscall
         * in between (Build #32/#33 139, misread as a cmdline-parse
         * death; empty/one-key cmdline bisection would have died
         * at the same pc).  Native mode bypasses the first stage,
         * so supply its two hand-off variables here: start time is
         * CLOCK_BOOTTIME milliseconds, the shape first stage
         * passes; selinux took 0 because native mode loads no
         * policy in a first stage.  Guest env is a copy so the
         * host environ (and later guest execve env, which init
         * itself unsets these from) stays untouched. */
        static char started_at[64];
        struct timespec ts;
        long long boot_ms = 0;
        char **copy;
        if (clock_gettime(CLOCK_BOOTTIME, &ts) == 0)
            boot_ms = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        snprintf(started_at, sizeof(started_at),
                 "INIT_STARTED_AT=%lld", boot_ms);
        copy = calloc(envc + 3, sizeof(char *));
        if (copy) {
            memcpy(copy, envp, envc * sizeof(char *));
            copy[envc++] = started_at;
            if (!getenv("INIT_SELINUX_TOOK"))
                copy[envc++] = (char *)"INIT_SELINUX_TOOK=0";
            copy[envc] = NULL;
            guest_envp = copy;
            rb_log("rbself: supplied first-stage hand-off %s "
                   "INIT_SELINUX_TOOK=%s", started_at,
                   getenv("INIT_SELINUX_TOOK") ? "(inherited)" : "0");
        }
    }

    /* host-side copies for /proc/self/cmdline */
    {
        char **copy = calloc(guest_argc + 1, sizeof(char *));
        for (i = 0; i < guest_argc; i++) copy[i] = strdup(guest_argv[i]);
        rb_remember_argv(guest_argc, copy);
        for (i = 0; i < guest_argc; i++) free(copy[i]);
        free(copy);
    }

    /* signal stack for the SIGSYS handler */
    {
        void *alt = mmap(NULL, 1024 * 1024, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        stack_t ss;
        struct sigaction sa;
        if (alt == MAP_FAILED) return 1;
        ss.ss_sp = alt;
        ss.ss_size = 1024 * 1024;
        ss.ss_flags = 0;
        sigaltstack(&ss, NULL);
        rb_host_alt_sp = alt;
        rb_host_alt_size = 1024 * 1024;
        rb_host_tid = HOST_CALL(__NR_gettid, 0, 0, 0, 0, 0, 0);
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = rb_sigsys;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER; /* 巢狀 SIGSYS 要進得來入誌，否則 force-kill 159 無誌 */
        /* 134 棧損壞根因（diag 20261227-2353）：handler 期間
         * TPIDR 已換宿主、SP 在 hstk、ucontext 在 altstack 頂。
         * 若客體訊號（init 的 SIGCHLD handler 寫 signal_write_fd）
         * 此時交付，客體 handler 在宿主 TLS/hstk 上重入，其
         * write trap 巢狀進來，巢狀訊號框又落在 altstack 頂
         * 覆寫外層 ucontext；外層 sigreturn 用被覆寫的
         * pc/sp/regs 回客體，canary 對不上 abort 134，errno
         * 還留著外層 mkdirat 的 EEXIST（signal_write_fd 那行）。
         * handler 期間封鎖 SIGSYS 以外所有訊號（SA_NODEFER 只
         * 放行 SIGSYS 本身），客體訊號延到 sigreturn 後在客體
         * TLS/棧上正常交付。 */
        sigfillset(&sa.sa_mask);
        sigdelset(&sa.sa_mask, SIGSYS);
        /* 同步 fault 仍放行，handler 內真 fault 要進 fault
         * logger 入誌，不能被封鎖成無誌 force-kill。 */
        sigdelset(&sa.sa_mask, SIGSEGV);
        sigdelset(&sa.sa_mask, SIGBUS);
        sigdelset(&sa.sa_mask, SIGILL);
        sigdelset(&sa.sa_mask, SIGABRT);
        sigdelset(&sa.sa_mask, SIGFPE);
        if (sigaction(SIGSYS, &sa, NULL) < 0) return 1;
        rb_log("sigsys: mask=all-but-sigsys (guest signals deferred past handler)");
    }

    rb_install_fault_logger();
    if (!getenv("RBSELF_NO_TRAP") && rb_install_filter() < 0) {
        fprintf(stderr, "rbself: seccomp install failed: %s\n", strerror(errno));
        return 1;
    }

    {
        char hpath[PATH_MAX_RB];
        if (!rb_under_tree(guest_argv[0], hpath, sizeof(hpath)) &&
            !rb_abs_guest(guest_argv[0], hpath, sizeof(hpath))) {
            fprintf(stderr, "rbself: guest program path not absolute: %s\n", guest_argv[0]);
            return 1;
        }
        /* guest_argv[0] is guest-form ("/init"); host path is tree + that */
        {
            char gpath[PATH_MAX_RB];
            if (!rb_abs_guest(guest_argv[0], gpath, sizeof(gpath)) ||
                !rb_under_tree(gpath, hpath, sizeof(hpath))) {
                fprintf(stderr, "rbself: cannot resolve %s\n", guest_argv[0]);
                return 1;
            }
        }
        if (!rb_load_program(hpath, &img)) {
            fprintf(stderr, "rbself: cannot load %s\n", hpath);
            return 1;
        }
        stack_top = rb_new_stack();
        sp = rb_setup_stack(stack_top, &img, guest_argc, guest_argv, guest_envp, envc, guest_argv[0]);
    }

    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(rb_host_tpidr));
    rb_cap_reset();
    rb_trace_on = getenv("RBSELF_TRACE") != NULL;
    rb_ids_put();
    rb_binder_init();
    {
        /* Inherited host state a kernel exec would not present:
         * blocked trap/fault signals (mask survives exec) and an
         * RLIMIT_STACK unrelated to the 8 MiB guest stack (bionic
         * derives the main-thread stack base/guard from it; an
         * infinite or oversized limit puts the guard mmap at a
         * wrapped or unrelated address).  Align both, log the rest. */
        sigset_t unblock;
        struct rlimit rl;
        sigemptyset(&unblock);
        sigaddset(&unblock, SIGSYS);
        sigaddset(&unblock, SIGABRT);
        sigaddset(&unblock, SIGSEGV);
        sigaddset(&unblock, SIGBUS);
        sigaddset(&unblock, SIGILL);
        pthread_sigmask(SIG_UNBLOCK, &unblock, NULL);
        if (getrlimit(RLIMIT_STACK, &rl) == 0) {
            rb_log("rlimit: stack cur=%lu max=%lu guest_stack=%lu",
                   (unsigned long)rl.rlim_cur, (unsigned long)rl.rlim_max,
                   (unsigned long)STACK_SIZE);
            if (rl.rlim_cur != STACK_SIZE) {
                struct rlimit want = rl;
                want.rlim_cur = STACK_SIZE;
                if (want.rlim_max != RLIM_INFINITY &&
                    want.rlim_max < STACK_SIZE)
                    want.rlim_cur = want.rlim_max;
                if (setrlimit(RLIMIT_STACK, &want) != 0)
                    rb_log("rlimit: set stack cur=%lu failed errno=%d",
                           (unsigned long)want.rlim_cur, errno);
            }
        }
        if (getrlimit(RLIMIT_AS, &rl) == 0)
            rb_log("rlimit: as cur=%lu max=%lu",
                   (unsigned long)rl.rlim_cur, (unsigned long)rl.rlim_max);
        if (getrlimit(RLIMIT_NOFILE, &rl) == 0)
            rb_log("rlimit: nofile cur=%lu max=%lu",
                   (unsigned long)rl.rlim_cur, (unsigned long)rl.rlim_max);
    }
    {
        /* guest_envp is the host env verbatim, so getenv answers for
         * the guest too.  8.0/8.1 init picks first vs second stage
         * on this variable alone; log it so a diag shows which stage
         * shape the guest was actually launched in. */
        const char *iss = getenv("INIT_SECOND_STAGE");
        rb_log("rbself: entering guest entry=%lx interp=%d sp=%lx argc=%d "
               "INIT_SECOND_STAGE=%s host_tpidr=%lx guest_tpidr=0",
               (unsigned long)img.entry, img.has_interp, (unsigned long)sp,
               guest_argc, iss ? iss : "(null)",
               (unsigned long)rb_host_tpidr);
    }
    {
        uintptr_t entry = img.has_interp ? img.interp_entry : img.entry;
        void *argvp = (void *)(sp + sizeof(uintptr_t));
        void *envp = (void *)((uintptr_t)argvp + (guest_argc + 1) * sizeof(uintptr_t));
        rb_jump(entry, sp, guest_argc, argvp, envp);
    }
    __builtin_unreachable();
}
