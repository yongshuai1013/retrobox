/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * rb_mount.c — virtual mounts for the guest (RetroBox).  See rb_mount.h.
 *
 * Table file format (tab separated, one mount per line):
 *   B \t target \t source
 *   T \t target \t backing-guest-path        (tmpfs)
 *   O \t target \t upperdir \t lower1:lower2:...   (overlay)
 */
#include "qemu/osdep.h"
#include "qemu/path.h"
#include "qemu/thread.h"
#include "rb_mount.h"

#include <sys/file.h>
#include <sys/stat.h>

#define RB_MOUNT_MAX 64
#define RB_MOUNT_PATH_MAX 512

enum rb_mount_kind { RB_MOUNT_BIND = 'B', RB_MOUNT_TMPFS = 'T',
                     RB_MOUNT_OVERLAY = 'O' };

struct rb_mount_entry {
    int kind;
    char target[RB_MOUNT_PATH_MAX];
    char source[RB_MOUNT_PATH_MAX];   /* B: source guest path   */
    char backing[RB_MOUNT_PATH_MAX];  /* T: backing guest path  */
    char upper[RB_MOUNT_PATH_MAX];    /* O: upperdir            */
    char lower[1024];                 /* O: colon-separated     */
};

static struct rb_mount_entry rb_tab[RB_MOUNT_MAX];
static int rb_ntab;
/* Guards rb_tab; held across the file lock in mutate operations so a
 * concurrent resolve never sees a half-updated table. */
static QemuMutex rb_lock_init;
static time_t rb_tab_mtime;
static off_t rb_tab_size;
static bool rb_tab_loaded;

static int rb_enabled_cache = -1;

/* Zero-initialised QemuMutex needs qemu_mutex_init() before use
 * (same pattern as guest_ids.c's ids_init()). */
static pthread_once_t rb_once = PTHREAD_ONCE_INIT;
static void rb_once_init(void)
{
    qemu_mutex_init(&rb_lock_init);
}
static void rb_ensure_init(void)
{
    pthread_once(&rb_once, rb_once_init);
}

bool rb_mount_enabled(void)
{
    rb_ensure_init();
    if (rb_enabled_cache < 0) {
        const char *v = getenv("GUEST_MOUNT_VIRTUAL");
        rb_enabled_cache = (v && v[0] == '1') ? 1 : 0;
    }
    return rb_enabled_cache == 1;
}

static void rb_debug(const char *what, const char *a, const char *b)
{
    if (getenv("RB_MOUNT_DEBUG")) {
        fprintf(stderr, "[rb-mount] %s %s %s\n", what,
                a ? a : "-", b ? b : "-");
    }
}

/* Table file path: $GUEST_MOUNT_TABLE or <tree>/run/rb-mounts.tsv. */
static const char *rb_table_path(void)
{
    static char buf[PATH_MAX];
    static bool done;
    const char *env, *base;

    if (done) {
        return buf[0] ? buf : NULL;
    }
    done = true;
    env = getenv("GUEST_MOUNT_TABLE");
    if (env && env[0]) {
        snprintf(buf, sizeof(buf), "%s", env);
        return buf;
    }
    base = path_prefix();
    if (!base || !base[0]) {
        return NULL;
    }
    snprintf(buf, sizeof(buf), "%s/run/rb-mounts.tsv", base);
    return buf;
}

/* Textually normalise an absolute guest path: collapse "//", "." and
 * ".." components.  Returns out, or NULL when the result does not fit
 * or the input is not absolute. */
static const char *rb_norm(const char *in, char *out, size_t outsz)
{
    char tmp[RB_MOUNT_PATH_MAX];
    char *parts[64];
    int n = 0, i;
    char *save = NULL, *tok, *w;

    if (!in || in[0] != '/' || strlen(in) >= sizeof(tmp)) {
        return NULL;
    }
    snprintf(tmp, sizeof(tmp), "%s", in);
    for (tok = strtok_r(tmp, "/", &save); tok && n < 64;
         tok = strtok_r(NULL, "/", &save)) {
        if (!strcmp(tok, ".")) {
            continue;
        }
        if (!strcmp(tok, "..")) {
            if (n > 0) {
                n--;
            }
            continue;
        }
        parts[n++] = tok;
    }
    if (outsz < 2) {
        return NULL;
    }
    w = out;
    *w++ = '/';
    *w = '\0';
    for (i = 0; i < n; i++) {
        size_t len = strlen(parts[i]);
        if ((size_t)(w - out) + len + 2 > outsz) {
            return NULL;
        }
        memcpy(w, parts[i], len);
        w += len;
        *w++ = '/';
        *w = '\0';
    }
    if (w > out + 1) {
        *--w = '\0';
    }
    return out;
}

/* out = dir + suffix (suffix is "" or "/rest..."). */
static bool rb_join(char *out, size_t outsz, const char *dir,
                    const char *suffix)
{
    int n = snprintf(out, outsz, "%s%s", dir, suffix);
    return n >= 0 && (size_t)n < outsz;
}

/* ---- table load/save; caller holds rb_lock (and the flock) ---- */

static void rb_load_locked(bool force)
{
    const char *path = rb_table_path();
    struct stat st;
    FILE *f;

    if (!path) {
        return;
    }
    if (!force && rb_tab_loaded && stat(path, &st) == 0 &&
        st.st_mtime == rb_tab_mtime && st.st_size == rb_tab_size) {
        return;
    }
    rb_ntab = 0;
    if (stat(path, &st) != 0) {
        rb_tab_mtime = 0;
        rb_tab_size = 0;
        rb_tab_loaded = true;
        return;
    }
    rb_tab_mtime = st.st_mtime;
    rb_tab_size = st.st_size;
    f = fopen(path, "r");
    if (!f) {
        return;
    }
    char line[RB_MOUNT_PATH_MAX * 2 + 1024];
    while (fgets(line, sizeof(line), f) && rb_ntab < RB_MOUNT_MAX) {
        struct rb_mount_entry *e = &rb_tab[rb_ntab];
        char *save = NULL, *kind, *f2, *f3, *f4;
        line[strcspn(line, "\n")] = '\0';
        kind = strtok_r(line, "\t", &save);
        f2 = strtok_r(NULL, "\t", &save);
        f3 = strtok_r(NULL, "\t", &save);
        f4 = strtok_r(NULL, "\t", &save);
        if (!kind || !f2 || !f3) {
            continue;
        }
        memset(e, 0, sizeof(*e));
        e->kind = kind[0];
        snprintf(e->target, sizeof(e->target), "%s", f2);
        if (e->kind == RB_MOUNT_BIND) {
            snprintf(e->source, sizeof(e->source), "%s", f3);
        } else if (e->kind == RB_MOUNT_TMPFS) {
            snprintf(e->backing, sizeof(e->backing), "%s", f3);
        } else if (e->kind == RB_MOUNT_OVERLAY) {
            snprintf(e->upper, sizeof(e->upper), "%s", f3);
            snprintf(e->lower, sizeof(e->lower), "%s", f4 ? f4 : "");
        } else {
            continue;
        }
        rb_ntab++;
    }
    fclose(f);
    rb_tab_loaded = true;
}

static void rb_save_locked(void)
{
    const char *path = rb_table_path();
    char tmp[PATH_MAX];
    FILE *f;
    int i;

    if (!path) {
        return;
    }
    snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    f = fopen(tmp, "w");
    if (!f) {
        return;
    }
    for (i = 0; i < rb_ntab; i++) {
        struct rb_mount_entry *e = &rb_tab[i];
        if (e->kind == RB_MOUNT_OVERLAY) {
            fprintf(f, "O\t%s\t%s\t%s\n", e->target, e->upper, e->lower);
        } else if (e->kind == RB_MOUNT_TMPFS) {
            fprintf(f, "T\t%s\t%s\n", e->target, e->backing);
        } else {
            fprintf(f, "B\t%s\t%s\n", e->target, e->source);
        }
    }
    fclose(f);
    if (rename(tmp, path) == 0) {
        struct stat st;
        if (stat(path, &st) == 0) {
            rb_tab_mtime = st.st_mtime;
            rb_tab_size = st.st_size;
            rb_tab_loaded = true;
        }
    }
}

/* Lock the file, reload the table fresh from disk, wait for the
 * caller to mutate rb_tab, then rb_commit(). */
static int rb_lock_fd = -1;

static void rb_begin_mutate(void)
{
    const char *path = rb_table_path();
    char lockpath[PATH_MAX];

    qemu_mutex_lock(&rb_lock_init);
    if (path) {
        snprintf(lockpath, sizeof(lockpath), "%s.lock", path);
        rb_lock_fd = open(lockpath, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
        if (rb_lock_fd >= 0) {
            flock(rb_lock_fd, LOCK_EX);
        }
    }
    rb_load_locked(true);
}

static void rb_commit_mutate(void)
{
    rb_save_locked();
    if (rb_lock_fd >= 0) {
        flock(rb_lock_fd, LOCK_UN);
        close(rb_lock_fd);
        rb_lock_fd = -1;
    }
    qemu_mutex_unlock(&rb_lock_init);
}

static struct rb_mount_entry *rb_find(const char *target)
{
    int i;
    for (i = rb_ntab - 1; i >= 0; i--) {
        if (!strcmp(rb_tab[i].target, target)) {
            return &rb_tab[i];
        }
    }
    return NULL;
}

static void rb_add(struct rb_mount_entry *e)
{
    struct rb_mount_entry *old = rb_find(e->target);
    if (old) {
        *old = *e;
        return;
    }
    if (rb_ntab < RB_MOUNT_MAX) {
        rb_tab[rb_ntab++] = *e;
    }
}

static void rb_remove(const char *target)
{
    int i;
    for (i = rb_ntab - 1; i >= 0; i--) {
        if (!strcmp(rb_tab[i].target, target)) {
            rb_tab[i] = rb_tab[--rb_ntab];
            return;
        }
    }
}

/* ---- mount() ---- */

/* Extract key=value (comma separated) from overlay mount data. */
static bool rb_data_value(const char *data, const char *key,
                          char *out, size_t outsz)
{
    size_t klen = strlen(key);
    const char *p = data;

    if (!data) {
        return false;
    }
    while (*p) {
        const char *eq = strchr(p, '=');
        const char *comma = strchr(p, ',');
        if (!eq || (comma && comma < eq)) {
            return false;
        }
        if ((size_t)(eq - p) == klen && !strncmp(p, key, klen)) {
            const char *v = eq + 1;
            const char *end = strchr(v, ',');
            size_t len = end ? (size_t)(end - v) : strlen(v);
            if (len >= outsz) {
                len = outsz - 1;
            }
            memcpy(out, v, len);
            out[len] = '\0';
            return true;
        }
        if (!comma) {
            break;
        }
        p = comma + 1;
    }
    return false;
}

int rb_mount_handle(const char *source, const char *target,
                    const char *fstype, unsigned long flags,
                    const char *data)
{
    rb_ensure_init();
    struct rb_mount_entry e;
    char norm_t[RB_MOUNT_PATH_MAX], norm_s[RB_MOUNT_PATH_MAX];
    const char *base, *nt, *ns;

    if (!rb_mount_enabled() || !target || target[0] != '/') {
        return 0;
    }
    if (fstype && !strcmp(fstype, "selinuxfs")) {
        return 0;   /* the existing special case in syscall.c decides */
    }
    nt = rb_norm(target, norm_t, sizeof(norm_t));
    if (!nt) {
        return 0;
    }
    memset(&e, 0, sizeof(e));

    /* MS_REMOUNT (32): success when the target is a known mount. */
    if (flags & 32) {
        int found = 0;
        qemu_mutex_lock(&rb_lock_init);
        rb_load_locked(false);
        found = rb_find(nt) != NULL;
        qemu_mutex_unlock(&rb_lock_init);
        return found;
    }

    /* MS_MOVE (512): retarget an existing mount. */
    if ((flags & 512) && source && source[0] == '/') {
        char norm_src[RB_MOUNT_PATH_MAX];
        const char *nsrc = rb_norm(source, norm_src, sizeof(norm_src));
        struct rb_mount_entry *old;
        int ok = 0;
        if (!nsrc) {
            return 0;
        }
        rb_begin_mutate();
        old = rb_find(nsrc);
        if (old) {
            snprintf(old->target, sizeof(old->target), "%s", nt);
            ok = 1;
        }
        rb_commit_mutate();
        return ok;
    }

    if ((flags & 4096) && source && source[0] == '/') {   /* MS_BIND */
        ns = rb_norm(source, norm_s, sizeof(norm_s));
        if (!ns) {
            return 0;
        }
        e.kind = RB_MOUNT_BIND;
        snprintf(e.target, sizeof(e.target), "%s", nt);
        snprintf(e.source, sizeof(e.source), "%s", ns);
        rb_begin_mutate();
        rb_add(&e);
        rb_commit_mutate();
        rb_debug("bind", ns, nt);
        return 1;
    }

    if (fstype && !strcmp(fstype, "tmpfs")) {
        char backing[RB_MOUNT_PATH_MAX];
        char hostdir[PATH_MAX];

        base = path_prefix();
        if (!base || !base[0]) {
            return 0;
        }
        if (!rb_join(backing, sizeof(backing), "/run/rb-tmpfs", nt)) {
            return 0;
        }
        snprintf(hostdir, sizeof(hostdir), "%s%s", base, backing);
        g_mkdir_with_parents(hostdir, 0755);
        e.kind = RB_MOUNT_TMPFS;
        snprintf(e.target, sizeof(e.target), "%s", nt);
        snprintf(e.backing, sizeof(e.backing), "%s", backing);
        rb_begin_mutate();
        rb_add(&e);
        rb_commit_mutate();
        rb_debug("tmpfs", backing, nt);
        return 1;
    }

    if (fstype && !strcmp(fstype, "overlay")) {
        char upper[RB_MOUNT_PATH_MAX], lower[1024];
        char norm_u[RB_MOUNT_PATH_MAX];
        const char *nu;

        if (!rb_data_value(data, "upperdir", upper, sizeof(upper)) ||
            !rb_data_value(data, "lowerdir", lower, sizeof(lower))) {
            return 0;
        }
        nu = rb_norm(upper, norm_u, sizeof(norm_u));
        if (!nu) {
            return 0;
        }
        /* Normalise each lowerdir component. */
        {
            char *save = NULL, *tok, *w = lower;
            char normed[1024];
            char one[RB_MOUNT_PATH_MAX];
            normed[0] = '\0';
            char *copy = g_strdup(lower);
            for (tok = strtok_r(copy, ":", &save); tok;
                 tok = strtok_r(NULL, ":", &save)) {
                const char *nn = rb_norm(tok, one, sizeof(one));
                if (!nn) {
                    continue;
                }
                if (normed[0]) {
                    strncat(normed, ":", sizeof(normed) - strlen(normed) - 1);
                }
                strncat(normed, nn, sizeof(normed) - strlen(normed) - 1);
            }
            g_free(copy);
            snprintf(lower, sizeof(lower), "%s", normed);
            (void)w;
        }
        e.kind = RB_MOUNT_OVERLAY;
        snprintf(e.target, sizeof(e.target), "%s", nt);
        snprintf(e.upper, sizeof(e.upper), "%s", nu);
        snprintf(e.lower, sizeof(e.lower), "%s", lower);
        rb_begin_mutate();
        rb_add(&e);
        rb_commit_mutate();
        rb_debug("overlay", nu, nt);
        return 1;
    }

    return 0;   /* other fstypes: legacy fake success */
}

int rb_mount_umount(const char *target)
{
    rb_ensure_init();
    char norm_t[RB_MOUNT_PATH_MAX];
    const char *nt;
    int found;

    if (!rb_mount_enabled() || !target || target[0] != '/') {
        return 0;
    }
    nt = rb_norm(target, norm_t, sizeof(norm_t));
    if (!nt) {
        return 0;
    }
    rb_begin_mutate();
    found = rb_find(nt) != NULL;
    if (found) {
        rb_remove(nt);
    }
    rb_commit_mutate();
    if (found) {
        rb_debug("umount", nt, NULL);
    }
    return found;
}

int rb_mount_pivot_root(const char *newroot, const char *putold)
{
    rb_ensure_init();
    (void)newroot;
    (void)putold;
    if (!rb_mount_enabled()) {
        return 0;
    }
    rb_debug("pivot_root(fake)", newroot, putold);
    return 1;
}

/* ---- resolution ---- */

/* Longest-prefix match; boundary must be end-of-string or '/'. */
static bool rb_match(const char *target, const char *path,
                     const char **suffix)
{
    size_t len = strlen(target);
    if (!strncmp(path, target, len) &&
        (path[len] == '\0' || path[len] == '/')) {
        *suffix = path + len;
        return true;
    }
    return false;
}

const char *rb_mount_resolve(const char *guest_path, char *out,
                             unsigned int outsz)
{
    rb_ensure_init();
    struct rb_mount_entry best;
    const char *best_suffix = NULL;
    size_t best_len = 0;
    char norm[RB_MOUNT_PATH_MAX];
    const char *np;
    int i, found = 0;

    if (!rb_mount_enabled() || !guest_path || guest_path[0] != '/') {
        return NULL;
    }
    np = rb_norm(guest_path, norm, sizeof(norm));
    if (!np) {
        return NULL;
    }
    qemu_mutex_lock(&rb_lock_init);
    rb_load_locked(false);
    for (i = 0; i < rb_ntab; i++) {
        const char *suffix;
        if (rb_match(rb_tab[i].target, np, &suffix) &&
            strlen(rb_tab[i].target) >= best_len) {
            best = rb_tab[i];
            best_suffix = suffix;
            best_len = strlen(rb_tab[i].target);
            found = 1;
        }
    }
    qemu_mutex_unlock(&rb_lock_init);
    if (!found) {
        return NULL;
    }

    if (best.kind == RB_MOUNT_BIND) {
        return rb_join(out, outsz, best.source, best_suffix) ? out : NULL;
    }
    if (best.kind == RB_MOUNT_TMPFS) {
        return rb_join(out, outsz, best.backing, best_suffix) ? out : NULL;
    }
    if (best.kind == RB_MOUNT_OVERLAY) {
        const char *base = path_prefix();
        char *copy, *save = NULL, *tok;
        /* First lowerdir that has the file wins (reads); writes and
         * misses land in the upperdir. */
        if (base && base[0]) {
            copy = g_strdup(best.lower);
            for (tok = strtok_r(copy, ":", &save); tok;
                 tok = strtok_r(NULL, ":", &save)) {
                char cand[RB_MOUNT_PATH_MAX], host[PATH_MAX];
                if (rb_join(cand, sizeof(cand), tok, best_suffix)) {
                    snprintf(host, sizeof(host), "%s%s", base, cand);
                    if (access(host, F_OK) == 0) {
                        g_free(copy);
                        snprintf(out, outsz, "%s", cand);
                        return out;
                    }
                }
            }
            g_free(copy);
        }
        return rb_join(out, outsz, best.upper, best_suffix) ? out : NULL;
    }
    return NULL;
}

const char *rb_mount_host_path(const char *guest_path)
{
    static _Thread_local char ring[8][PATH_MAX];
    static _Thread_local unsigned int next;
    char guest[RB_MOUNT_PATH_MAX];
    const char *g, *base;
    char *buf;

    g = rb_mount_resolve(guest_path, guest, sizeof(guest));
    if (!g) {
        return NULL;
    }
    base = path_prefix();
    if (!base || !base[0]) {
        return NULL;
    }
    buf = ring[next++ & 7];
    snprintf(buf, PATH_MAX, "%s%s", base, g);
    return buf;
}
