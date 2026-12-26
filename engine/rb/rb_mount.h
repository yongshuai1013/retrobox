/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * rb_mount.h — virtual mounts for the guest (RetroBox).
 *
 * The guest's mount(2) is never executed on the host: the Android app
 * sandbox seccomp kills the process inside the call (see senses patch
 * 0030), and on a desktop host the call would operate on the host's own
 * mount namespace with guest paths.  So mount() used to be a fake
 * success that did nothing.
 *
 * With GUEST_MOUNT_VIRTUAL=1 the mount is recorded in a table file
 * inside the guest tree (<tree>/run/rb-mounts.tsv, shared between all
 * guest processes because each guest program is a separate QEMU
 * process) and path translation in util/path.c consults the table:
 * bind mounts and tmpfs mounts redirect the guest path to the backing
 * path, overlay mounts resolve through lowerdirs (first existing) and
 * fall back to the upperdir for writes.  umount2 removes the entry.
 * pivot_root is a fake success (the tree root never changes).
 *
 * Everything else (other fstypes, selinuxfs, remounts of unknown
 * targets) falls through to the previous fake-success behaviour.
 */
#ifndef RB_MOUNT_H
#define RB_MOUNT_H

#include <stdbool.h>

/* GUEST_MOUNT_VIRTUAL=1 (cached on first use). */
bool rb_mount_enabled(void);

/* Record a mount() call.  Returns 1 when the call was handled
 * virtually (the caller must report success), 0 to fall through to
 * the legacy behaviour.  All strings are guest paths; `data` is the
 * guest mount-data string (may be NULL). */
int rb_mount_handle(const char *source, const char *target,
                    const char *fstype, unsigned long flags,
                    const char *data);

/* Remove the mount at `target` (guest path).  1 if one existed. */
int rb_mount_umount(const char *target);

/* pivot_root() while virtual mounts are on: handled fake success. */
int rb_mount_pivot_root(const char *newroot, const char *putold);

/* Resolve a guest path through the table into `out` (guest path).
 * Returns `out` on a hit, NULL when no mount covers the path. */
const char *rb_mount_resolve(const char *guest_path, char *out,
                             unsigned int outsz);

/* Same, but returns the HOST path (tree prefix applied), kept in a
 * rotating ring buffer so consecutive path() results stay valid.
 * NULL when no mount covers the path.  Used by util/path.c. */
const char *rb_mount_host_path(const char *guest_path);

#endif /* RB_MOUNT_H */
