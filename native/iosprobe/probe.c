/* iOS 6 native-execution probe 2 (ELF32 helper).
 *
 * Probe 1 proved: ELF32 exec from nativeLibraryDir, seccomp PC
 * split for one nr, native speed scale.  Probe 2 judges the five
 * gates a real native engine needs, key=value lines:
 *
 *  1. arena_exec: guest code runs from a fixed-VA arena at
 *     0x50000000 (PortQuarry's VM arena base), not just from the
 *     helper's own text.
 *  2. allnr_trap: seccomp traps EVERY svc whose ip is inside the
 *     arena, whatever r7 holds (Darwin shape: r7 is garbage, the
 *     BSD nr is in r12, handler reads r12).  Host svc outside the
 *     arena must still reach the kernel.
 *  3. tls_swap: guest reads its thread pointer from CP15 c13
 *     (TPIDRURW), the same register bionic keeps host TLS in.
 *     Swap to a guest value, read it back, restore host, and host
 *     TLS must still work afterwards.
 *  4. segv_guest/host: SIGSEGV handler can tell a guest fault
 *     (pc in arena) from a host fault (pc outside) -- the split
 *     Mach-exception translation needs.
 *  5. guest_pthread: a real pthread runs arena code and takes
 *     the arena svc trap (threads are real, not cooperative).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef __NR_seccomp
#define __NR_seccomp 383 /* arm */
#endif
#define ARENA_BASE 0x50000000u
#define ARENA_SIZE 0x10000u
#define PROBE_MAGIC 0x600d600dL
#define GUEST_NR 9999 /* fake Darwin BSD nr, carried in r12 */

static uint32_t *arena;
static volatile sig_atomic_t trap_count;
static volatile long trap_r12;
static volatile long trap_pc;

static void on_sigsys(int sig, siginfo_t *info, void *uctx) {
    (void)sig; (void)info;
    ucontext_t *uc = (ucontext_t *)uctx;
    trap_count++;
    trap_r12 = (long)uc->uc_mcontext.arm_ip;
    trap_pc = (long)uc->uc_mcontext.arm_pc;
    /* SECCOMP_RET_TRAP presents pc after the svc (probe 1, arm64
     * rbself); if at the svc, step over it.  Next insn at our
     * arena site is bx lr, never an svc. */
    uint32_t at_pc = *(uint32_t *)(uintptr_t)uc->uc_mcontext.arm_pc;
    if ((at_pc & 0x0f000000u) == 0x0f000000u)
        uc->uc_mcontext.arm_pc += 4;
    uc->uc_mcontext.arm_r0 = (unsigned long)PROBE_MAGIC;
}

/* arch==ARM && ARENA_BASE<=ip<ARENA_BASE+ARENA_SIZE -> TRAP,
 * else ALLOW (defers to inherited app filter).  nr unchecked:
 * that is the whole point of gate 2. */
static int install_filter(void) {
    struct sock_filter f[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                 offsetof(struct seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_ARM, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                 offsetof(struct seccomp_data, instruction_pointer)),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, ARENA_BASE, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K,
                 ARENA_BASE + ARENA_SIZE, 0, 1),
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

/* Arena guest snippets (ARM state), hand-encoded:
 *  +0x00 exec:  mov r0,#42 ; bx lr
 *  +0x10 svc:   push {r7} ; movw r12,#9999 ;
 *               mov r7,#0x5a (garbage) ; svc #0x80 ;
 *               pop {r7} ; bx lr
 *  +0x30 fault: movw r1,#0 ; movt r1,#0xdead ; ldr r0,[r1] ;
 *               bx lr
 *
 * r7 is callee-saved in AAPCS: the first device run had the svc
 * snippet (and host_svc) clobber it, corrupting whichever caller
 * variable the compiler kept there -- allnr_trap printed every
 * value passing yet judged FAIL.  Save/restore it around the
 * garbage load; a real engine must do the same around guest
 * entry generally.
 */
static int setup_arena(void) {
    void *p = mmap((void *)(uintptr_t)ARENA_BASE, ARENA_SIZE,
                   PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                   -1, 0);
    if (p == MAP_FAILED) return -1;
    arena = (uint32_t *)p;
    arena[0] = 0xe3a0002au; /* mov r0,#42 */
    arena[1] = 0xe12fff1eu; /* bx lr */
    arena[4] = 0xe92d0080u; /* push {r7} */
    arena[5] = 0xe302c70fu; /* movw r12,#9999 */
    arena[6] = 0xe3a0705au; /* mov r7,#0x5a */
    arena[7] = 0xef000080u; /* svc #0x80 */
    arena[8] = 0xe8bd0080u; /* pop {r7} */
    arena[9] = 0xe12fff1eu; /* bx lr */
    arena[12] = 0xe3001000u; /* movw r1,#0 */
    arena[13] = 0xe34d1eadu; /* movt r1,#0xdead */
    arena[14] = 0xe5910000u; /* ldr r0,[r1] */
    arena[15] = 0xe12fff1eu; /* bx lr */
    __builtin___clear_cache((char *)arena, (char *)arena + 64);
    return 0;
}

typedef long (*guest_fn)(void);
static guest_fn arena_fn(size_t word_off) {
    return (guest_fn)(void *)(arena + word_off);
}

/* Host svc outside the arena: must reach the kernel (getpid). */
__attribute__((noinline, naked)) static long host_svc(void) {
    __asm__ volatile(
        "push {r7}\n"
        "mov r7, #20\n"
        "svc #0x80\n"
        "pop {r7}\n"
        "bx lr\n");
}

/* Gate 3: one asm block, no C (hence no TLS access) between
 * swapping TPIDRURW to the guest value and restoring host.
 *
 * First device run: host TPIDRURW read 0 and the gate called it
 * FAIL -- that was the probe's criterion, not a dead gate.
 * Bionic arm32 keeps host TLS in TPIDRURO (c13,c0,3, kernel-set,
 * read-only); TPIDRURW (c13,c0,2) is user scratch and normally
 * 0, which is exactly the register a Darwin guest wants.  Judge:
 * guest value reads back, URW restores to its original, host
 * URO is nonzero and untouched, host TLS still works. */
static uintptr_t read_tpidruro(void) {
    uintptr_t v;
    __asm__ volatile("mrc p15, 0, %0, c13, c0, 3\n" : "=r"(v));
    return v;
}

static int tls_swap(uintptr_t guest_tp, uintptr_t *host_out,
                    uintptr_t *seen_out, uintptr_t *restored_out,
                    uintptr_t *ro_before_out,
                    uintptr_t *ro_after_out) {
    uintptr_t host, seen, restored;
    uintptr_t ro_before = read_tpidruro();
    __asm__ volatile(
        "mrc p15, 0, %0, c13, c0, 2\n"
        "mcr p15, 0, %3, c13, c0, 2\n"
        "mrc p15, 0, %1, c13, c0, 2\n"
        "mcr p15, 0, %0, c13, c0, 2\n"
        "mrc p15, 0, %2, c13, c0, 2\n"
        : "=r"(host), "=r"(seen), "=r"(restored)
        : "r"(guest_tp)
        : "memory");
    uintptr_t ro_after = read_tpidruro();
    *host_out = host;
    *seen_out = seen;
    *restored_out = restored;
    *ro_before_out = ro_before;
    *ro_after_out = ro_after;
    /* Host TLS alive again?  errno is TLS; pthread_self too. */
    errno = 0x2a;
    return seen == guest_tp && restored == host &&
           ro_before != 0 && ro_after == ro_before &&
           errno == 0x2a && pthread_self() != 0;
}

static sigjmp_buf segv_jmp;
static volatile sig_atomic_t segv_guest_seen;
static volatile sig_atomic_t segv_host_seen;
static volatile long segv_pc;

static void on_sigsegv(int sig, siginfo_t *info, void *uctx) {
    (void)sig; (void)info;
    ucontext_t *uc = (ucontext_t *)uctx;
    uintptr_t pc = uc->uc_mcontext.arm_pc;
    segv_pc = (long)pc;
    if (pc >= ARENA_BASE && pc < ARENA_BASE + ARENA_SIZE)
        segv_guest_seen = 1;
    else
        segv_host_seen = 1;
    siglongjmp(segv_jmp, 1);
}

static void *guest_thread(void *arg) {
    (void)arg;
    long exec_ret = arena_fn(0)();
    long svc_ret = arena_fn(4)();
    return (void *)(uintptr_t)(exec_ret == 42 &&
                               svc_ret == PROBE_MAGIC
                                   ? PROBE_MAGIC : 0);
}

int main(void) {
    struct utsname un;
    memset(&un, 0, sizeof(un));
    uname(&un);
    printf("probe=ios-native32-probe2\n");
    printf("exec=ok bits=%zu machine=%s pid=%ld\n",
           sizeof(void *) * 8, un.machine, (long)getpid());
    fflush(stdout);

    if (setup_arena() < 0) {
        printf("arena_exec=FAIL mmap errno=%d (%s)\n",
               errno, strerror(errno));
        printf("verdict=see-failures-above\n");
        return 2;
    }
    long exec_ret = arena_fn(0)();
    int gate_exec = exec_ret == 42;
    printf("arena_exec=%s ret=%ld base=0x%x\n",
           gate_exec ? "ok" : "FAIL", exec_ret, ARENA_BASE);
    fflush(stdout);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_sigsys;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSYS, &sa, NULL) < 0 || install_filter() < 0) {
        printf("allnr_trap=FAIL install errno=%d (%s)\n",
               errno, strerror(errno));
        printf("verdict=see-failures-above\n");
        return 2;
    }
    long pid_before = (long)getpid();
    long svc_ret = arena_fn(4)();
    long traps_after_guest = trap_count;
    long host_ret = host_svc();
    int sub_magic = svc_ret == PROBE_MAGIC;
    int sub_traps = traps_after_guest == 1;
    int sub_r12 = trap_r12 == GUEST_NR;
    int sub_hostpid = host_ret == pid_before;
    int sub_hosttraps = trap_count == traps_after_guest;
    int gate_allnr = sub_magic && sub_traps && sub_r12 &&
                     sub_hostpid && sub_hosttraps;
    printf("allnr_trap=%s ret=0x%lx r12=%ld traps=%ld "
           "host_ret=%ld host_traps=%ld pid=%ld "
           "sub=magic%d,traps%d,r12%d,hostpid%d,hosttraps%d\n",
           gate_allnr ? "ok" : "FAIL", svc_ret, trap_r12,
           traps_after_guest, host_ret,
           (long)trap_count - traps_after_guest, pid_before,
           sub_magic, sub_traps, sub_r12, sub_hostpid,
           sub_hosttraps);
    fflush(stdout);

    static char guest_tp_area[256];
    uintptr_t host_tp = 0, seen_tp = 0, restored_tp = 0;
    uintptr_t ro_before = 0, ro_after = 0;
    int gate_tls = tls_swap((uintptr_t)guest_tp_area,
                            &host_tp, &seen_tp, &restored_tp,
                            &ro_before, &ro_after);
    printf("tls_swap=%s host_urw=0x%lx guest=0x%lx seen=0x%lx "
           "restored=0x%lx host_uro=0x%lx uro_after=0x%lx\n",
           gate_tls ? "ok" : "FAIL", (long)host_tp,
           (long)(uintptr_t)guest_tp_area, (long)seen_tp,
           (long)restored_tp, (long)ro_before, (long)ro_after);
    fflush(stdout);

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_sigsegv;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    if (sigsetjmp(segv_jmp, 1) == 0)
        (void)arena_fn(12)();
    int gate_segv_guest = segv_guest_seen && !segv_host_seen;
    printf("segv_guest=%s pc=0x%lx\n",
           gate_segv_guest ? "ok" : "FAIL", segv_pc);
    if (sigsetjmp(segv_jmp, 1) == 0) {
        volatile uint32_t *bad =
            (volatile uint32_t *)(uintptr_t)0xdead0000u;
        (void)*bad;
    }
    int gate_segv_host = segv_host_seen;
    printf("segv_host=%s pc=0x%lx\n",
           gate_segv_host ? "ok" : "FAIL", segv_pc);
    fflush(stdout);

    pthread_t th;
    void *th_ret = NULL;
    long traps_before = trap_count;
    int gate_thread = pthread_create(&th, NULL, guest_thread,
                                     NULL) == 0 &&
                      pthread_join(th, &th_ret) == 0 &&
                      th_ret == (void *)(uintptr_t)PROBE_MAGIC &&
                      trap_count == traps_before + 1;
    printf("guest_pthread=%s ret=0x%lx traps=%ld\n",
           gate_thread ? "ok" : "FAIL",
           (long)(uintptr_t)th_ret,
           (long)trap_count - traps_before);
    printf("verdict=%s\n",
           gate_exec && gate_allnr && gate_tls &&
                   gate_segv_guest && gate_segv_host && gate_thread
               ? "native32-probe2-viable"
               : "see-failures-above");
    fflush(stdout);
    return 0;
}
