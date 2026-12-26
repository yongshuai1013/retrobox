/* rb_binder.h — native-mode binder translation for rbself.
 *
 * rb_binder.c is a deliberate adaptation of the SENSES guest_binder.c
 * shim (engine/senses/src/, GPL-2.0-or-later, same project): the
 * shim<->binderd wire protocol (binder_proto.h, "sb00") is unchanged,
 * so the same binderd serves QEMU guests and native guests.  The
 * adaptations are mechanical:
 *  - guest pointers are host pointers (guest VA == host VA in the
 *    rbself window), so g2h/h2g are identities and guest_read via
 *    /proc/self/mem still guards bad pages;
 *  - 64-bit guest only (no 4-byte offsets array path);
 *  - target_mmap becomes an arena bump allocation in the guest window;
 *  - per-thread state is keyed by tid in a table (guest threads are
 *    host clone threads, not pthreads, so pthread_key does not apply;
 *    dead threads are swept by tgkill(tid,0));
 *  - fb/ashmem/input/alarm/fs device hooks are dropped (rbself handles
 *    ashmem itself; the rest is not needed for native boot yet).
 */
#ifndef RB_BINDER_H
#define RB_BINDER_H

#include <stddef.h>
#include <sys/types.h>

/* Returns 1 when path is a binder device handled here (*fd set, -1 on
 * error with errno), 0 when not ours. */
int rb_binder_try_open(const char *guest_path, int *fd);

/* 1 when fd is a binder session and the ioctl was handled; returns
 * 0/-1 with errno set, like a real ioctl. */
int rb_binder_ioctl(int fd, unsigned long req, void *arg);

/* mmap() on a binder fd: 1 handled, *addr is the guest (=host) VA. */
int rb_binder_mmap(int fd, size_t len, void **addr);

/* close() on a binder fd (guest fd itself is closed by the caller). */
void rb_binder_close(int fd);

/* After fork-on-exec in rbself: drop every inherited binder session,
 * thread connection and pump (CLOEXEC semantics for a new program). */
void rb_binder_after_fork_exec(void);

void rb_binder_init(void);

/* Implemented in rbself.c (guest virtual identity / arena). */
uid_t rbself_uid(void);
gid_t rbself_gid(void);
void *rbself_map_anon(size_t len);
int rbself_unmap(void *addr, size_t len);

#endif
