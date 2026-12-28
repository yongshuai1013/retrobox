/* iOS 6 native-execution probe (ELF32 helper).
 *
 * Question: can this arm64 Android host run iPhone 4 ARMv7 code
 * natively (iDroid shape) instead of through the PortQuarry
 * interpreter/JIT?  Three checks, printed as key=value lines:
 *
 *  1. exec: this file is an ELF32 ARM PIE packaged as
 *     jniLibs/arm64-v8a/librbiosprobe.so so Android extracts it to
 *     nativeLibraryDir; if you are reading its output, the kernel
 *     compat layer exec'd a 32-bit program from there.
 *  2. seccomp: a filter traps getpid (nr 20) only when the svc
 *     instruction pointer is inside guest_svc(); the same svc #0x80
 *     from host_svc() must reach the kernel and return the real pid.
 *     That is the PC-range split a Darwin layer needs (guest svc
 *     #0x80 answered by us, host syscalls untouched).
 *  3. speed: a native loop vs a small bytecode interpreter running
 *     the same arithmetic.  The interpreter is a baseline scale,
 *     NOT PortQuarry's JIT; the native MIPS number is the part
 *     that carries over.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef __NR_seccomp
#define __NR_seccomp 383 /* arm */
#endif
#define PROBE_NR 20 /* getpid: allowed by the app filter, harmless */
#define PROBE_MAGIC 0x600d600dL

/* Darwin-style svc #0x80 sites.  r7 carries the Linux nr only so
 * the kernel/seccomp can route it; a real Darwin layer would read
 * the BSD nr from r12.  Keep both functions tiny and ARM (not
 * Thumb) so the svc sits at a known offset from the symbol. */
__attribute__((noinline, naked)) static long guest_svc(void) {
    __asm__ volatile(
        "mov r7, #20\n"
        "svc #0x80\n"
        "bx lr\n");
}
__attribute__((noinline, naked)) static long host_svc(void) {
    __asm__ volatile(
        "mov r7, #20\n"
        "svc #0x80\n"
        "bx lr\n");
}

static volatile sig_atomic_t trap_count;
static volatile long trap_pc;
static volatile long trap_nr;

static void on_sigsys(int sig, siginfo_t *info, void *uctx) {
    (void)sig;
    ucontext_t *uc = (ucontext_t *)uctx;
    trap_count++;
    trap_nr = info ? info->si_syscall : -1;
    trap_pc = (long)uc->uc_mcontext.arm_pc;
    /* SECCOMP_RET_TRAP presents pc after the svc (rbself, arm64);
     * if this kernel presents it at the svc, step over it.  The
     * next instruction at both sites is bx lr, never an svc. */
    uint32_t at_pc = *(uint32_t *)(uintptr_t)uc->uc_mcontext.arm_pc;
    if ((at_pc & 0x0f000000u) == 0x0f000000u)
        uc->uc_mcontext.arm_pc += 4;
    uc->uc_mcontext.arm_r0 = (unsigned long)PROBE_MAGIC;
}

static int install_filter(void) {
    uintptr_t lo = (uintptr_t)guest_svc & ~1u;
    uintptr_t hi = lo + 64;
    /* arch==ARM && nr==20 && lo<=ip<hi -> TRAP, else ALLOW.
     * ALLOW defers to the inherited app filter. */
    struct sock_filter f[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                 offsetof(struct seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_ARM, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                 offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, PROBE_NR, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                 offsetof(struct seccomp_data, instruction_pointer)),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)lo, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)hi, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
    };
    struct sock_fprog prog = { .len = sizeof(f) / sizeof(f[0]),
                               .filter = f };
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) return -1;
    if (syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog) < 0)
        return -1;
    return 0;
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* Same arithmetic both ways: x = x*33 ^ i; x += x>>7, i counts down. */
__attribute__((noinline)) static uint32_t native_loop(uint32_t n) {
    uint32_t x = 2166136261u;
    for (uint32_t i = n; i != 0; i--) {
        x = x * 33u ^ i;
        x += x >> 7;
    }
    return x;
}

/* Bytecode: 0=MUL33 1=XOR_I 2=ADD_SHR7 3=DEC_JNZ(to 0) 4=HALT */
static const uint8_t program[] = { 0, 1, 2, 3, 4 };
__attribute__((noinline)) static uint32_t interp_loop(uint32_t n) {
    uint32_t x = 2166136261u, i = n;
    const uint8_t *pc = program;
    for (;;) {
        switch (*pc++) {
        case 0: x = x * 33u; break;
        case 1: x ^= i; break;
        case 2: x += x >> 7; break;
        case 3: if (--i != 0) pc = program; break;
        default: return x;
        }
    }
}

int main(void) {
    struct utsname un;
    memset(&un, 0, sizeof(un));
    uname(&un);
    printf("probe=ios-native32\n");
    printf("exec=ok bits=%zu machine=%s pid=%ld\n",
           sizeof(void *) * 8, un.machine, (long)getpid());
    fflush(stdout);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_sigsys;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSYS, &sa, NULL) < 0) {
        printf("seccomp=handler-failed errno=%d\n", errno);
        return 2;
    }
    if (install_filter() < 0) {
        printf("seccomp=install-failed errno=%d (%s)\n",
               errno, strerror(errno));
        return 2;
    }
    long guest = guest_svc();
    long after_guest = trap_count;
    long host = host_svc();
    printf("seccomp_guest=%s ret=0x%lx traps=%ld nr=%ld\n",
           guest == PROBE_MAGIC && after_guest == 1 ? "trap-ok" : "FAIL",
           guest, after_guest, trap_nr);
    printf("seccomp_host=%s ret=%ld pid=%ld traps=%ld\n",
           host == (long)getpid() && trap_count == after_guest
               ? "allow-ok" : "FAIL",
           host, (long)getpid(), (long)trap_count);
    fflush(stdout);

    const uint32_t n_native = 300000000u, n_interp = 30000000u;
    double t0 = now_s();
    uint32_t a = native_loop(n_native);
    double t_native = now_s() - t0;
    t0 = now_s();
    uint32_t b = interp_loop(n_interp);
    double t_interp = now_s() - t0;
    /* Checksums must match at equal n; verify cheaply. */
    int same = native_loop(1000000u) == interp_loop(1000000u);
    double native_mips = n_native / t_native / 1e6;
    double interp_mips = n_interp / t_interp / 1e6;
    printf("bench_checksum=%s native=%08x interp=%08x\n",
           same ? "match" : "MISMATCH", a, b);
    printf("bench_native=%.1f Miter/s (%.3fs for %u)\n",
           native_mips, t_native, n_native);
    printf("bench_interp=%.1f Miter/s (%.3fs for %u)\n",
           interp_mips, t_interp, n_interp);
    printf("bench_ratio=%.1fx native-vs-simple-interpreter\n",
           native_mips / interp_mips);
    printf("verdict=%s\n",
           guest == PROBE_MAGIC && host == (long)getpid() && same
               ? "native32-viable" : "see-failures-above");
    fflush(stdout);
    return 0;
}
