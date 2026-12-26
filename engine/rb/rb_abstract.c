/* RetroBox：抽象 socket 名稱的前綴（見 rb_abstract.h）。 */
#include "qemu/osdep.h"

#include <sys/un.h>

#include "rb_abstract.h"

static const char *prefix(size_t *n)
{
    static const char *value;
    static size_t len;
    static int ready;

    if (!ready) {
        const char *env = getenv("GUEST_ABSTRACT");

        value = env && *env ? env : NULL;
        len = value ? strlen(value) : 0;
        ready = 1;
    }
    *n = len;
    return value;
}

/* 核心自動取名（autobind）是 5 個十六進位字元，不能改：對方用原名連回來。 */
static int autobound(const char *name, size_t n)
{
    size_t i;

    if (n != 5) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        if (!g_ascii_isxdigit(name[i])) {
            return 0;
        }
    }
    return 1;
}

static int abstract(const void *addr, socklen_t len)
{
    const struct sockaddr_un *un = addr;
    size_t off = offsetof(struct sockaddr_un, sun_path);

    return len > off + 1 && len <= sizeof(*un) && un->sun_family == AF_UNIX &&
           un->sun_path[0] == '\0';
}

socklen_t rb_abstract_to_host(void *addr, socklen_t len)
{
    struct sockaddr_un *un = addr;
    size_t plen, n;
    const char *p = prefix(&plen);

    if (!p || !abstract(addr, len)) {
        return len;
    }
    n = len - offsetof(struct sockaddr_un, sun_path) - 1;
    if (autobound(un->sun_path + 1, n) || 1 + plen + n > sizeof(un->sun_path)) {
        return len;
    }
    memmove(un->sun_path + 1 + plen, un->sun_path + 1, n);
    memcpy(un->sun_path + 1, p, plen);
    return len + plen;
}

socklen_t rb_abstract_to_guest(void *addr, socklen_t len)
{
    struct sockaddr_un *un = addr;
    size_t plen, n;
    const char *p = prefix(&plen);

    if (!p || !abstract(addr, len)) {
        return len;
    }
    n = len - offsetof(struct sockaddr_un, sun_path) - 1;
    if (n < plen || memcmp(un->sun_path + 1, p, plen) != 0) {
        return len;
    }
    memmove(un->sun_path + 1, un->sun_path + 1 + plen, n - plen);
    return len - plen;
}
