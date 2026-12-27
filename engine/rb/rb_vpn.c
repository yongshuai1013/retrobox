// SPDX-License-Identifier: GPL-2.0-or-later
//
// RetroBox：客體 VpnService 的引擎端（主機端是 native/radiod/vpn.cpp）。
//
//   * 開 /dev/tun → 接到 radiod 的 tun.sock（SEQPACKET，一個訊息一個封包；
//     這個 fd 可以經 binder 傳給 VPN App，照常 read/write）；
//   * TUN 與 tunN 介面的 ioctl（名稱、位址、路由、MTU）轉給 radiod；
//   * VPN 作用中，屬於 VPN 路由的 connect/sendto 改送到 radiod 的本機代理埠，
//     回覆與 getpeername 再換回原本的位址；
//   * VpnService.protect()（SO_BINDTODEVICE／SO_MARK）以 SO_PRIORITY 做記號，
//     保持直連，避免 VPN 自己的連線又繞回 VPN；
//   * netd 的核心事件 socket 換成一對 AF_UNIX，介面移除時由 radiod 通知框架。
#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "qemu/host-utils.h"
#include "qemu.h"
#include "user-internals.h"

#include <arpa/inet.h>
#include <linux/netlink.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/un.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>

#include "rb_vpn.h"

#define RB_MARK        5      /* SO_PRIORITY 記號；IP_TOS 換算不出這個值 */
#define RB_TUN_INDEX   20     /* tunN 的介面索引（radiod 端相同） */
#define RB_PROXY_FIRST 24000  /* radiod 的代理埠範圍 */
#define RB_PROXY_LAST  27999
#if defined(TARGET_AARCH64)
#define RB_IFREQ_SIZE  40     /* LP64 的 struct ifreq */
#else
#define RB_IFREQ_SIZE  32     /* 32 位元 ARM 的 struct ifreq */
#endif
#define RB_MAXFD       4096

/* ------------------------------------------------------------ 與 radiod 通訊 */

static const char *vpn_dir(void)
{
    static const char *dir;
    static int done;

    if (!qatomic_read(&done)) {
        const char *d = getenv("GUEST_VPN");

        dir = d && *d ? d : NULL;
        qatomic_set(&done, 1);
    }
    return dir;
}

static bool vpn_address(struct sockaddr_un *sa, const char *name)
{
    if (!vpn_dir()) {
        return false;
    }
    memset(sa, 0, sizeof(*sa));
    sa->sun_family = AF_UNIX;
    return snprintf(sa->sun_path, sizeof(sa->sun_path), "%s/%s", vpn_dir(),
                    name) < (int)sizeof(sa->sun_path);
}

static int vpn_connect(const char *name)
{
    struct sockaddr_un sa;
    int fd;

    if (!vpn_address(&sa, name)) {
        return -1;
    }
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static ssize_t wait_reply(int fd, char *buf, size_t cap)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    int n;

    do {
        n = poll(&p, 1, 3000);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) {
        return -1;
    }
    return recv(fd, buf, cap - 1, MSG_DONTWAIT);
}

/* 一問一答；pass_fd >= 0 時以 SCM_RIGHTS 附上。 */
static bool G_GNUC_PRINTF(4, 5)
vpn_ask(char *reply, size_t cap, int pass_fd, const char *fmt, ...)
{
    union {
        struct cmsghdr hdr;
        char buf[CMSG_SPACE(sizeof(int))];
    } control;
    char req[256];
    struct iovec iov = { .iov_base = req };
    struct msghdr msg;
    va_list ap;
    ssize_t n;
    int fd;

    va_start(ap, fmt);
    vsnprintf(req, sizeof(req), fmt, ap);
    va_end(ap);
    iov.iov_len = strlen(req);
    fd = vpn_connect("ctl.sock");
    if (fd < 0) {
        return false;
    }
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    if (pass_fd >= 0) {
        struct cmsghdr *c;

        memset(&control, 0, sizeof(control));
        msg.msg_control = control.buf;
        msg.msg_controllen = sizeof(control.buf);
        c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &pass_fd, sizeof(int));
    }
    n = sendmsg(fd, &msg, MSG_NOSIGNAL) < 0 ? -1 : wait_reply(fd, reply, cap);
    close(fd);
    if (n < 0) {
        return false;
    }
    reply[n] = 0;
    return true;
}

static bool vpn_up(void)
{
    char path[PATH_MAX];

    if (!vpn_dir()) {
        return false;
    }
    snprintf(path, sizeof(path), "%s/up", vpn_dir());
    return access(path, F_OK) == 0;
}

static int sock_int(int fd, int opt, int dflt)
{
    int v = dflt;
    socklen_t len = sizeof(v);

    return getsockopt(fd, SOL_SOCKET, opt, &v, &len) == 0 ? v : dflt;
}

/* ---------------------------------------------------------------- /dev/tun */

/* 本行程裡做過 TUNSETIFF 的 fd 與它的介面名稱（TUNGETIFF 用）。 */
static struct {
    int fd;
    char name[16];
} tun_names[8];

bool rb_vpn_open(const char *path, int flags, int *ret)
{
    int fd;

    if (!vpn_dir() || !path) {
        return false;
    }
    if (!strcmp(path, "/proc/net/if_inet6")) {
        /* Android 10 起 App 讀不到；給空清單，免得客體列舉介面時丟例外。 */
        *ret = open("/dev/null", O_RDONLY | (flags & O_CLOEXEC));
        return *ret >= 0;
    }
    if (strcmp(path, "/dev/tun") && strcmp(path, "/dev/net/tun")) {
        return false;
    }
    fd = vpn_connect("tun.sock");
    if (fd < 0) {
        *ret = -TARGET_ENODEV;
        return true;
    }
    if (flags & O_NONBLOCK) {
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    }
    if (!(flags & O_CLOEXEC)) {
        fcntl(fd, F_SETFD, 0);
    }
    {
        int big = 4 * 1024 * 1024;    /* 受 wmem_max 限制；越大越不容易丟包 */

        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &big, sizeof(big));
    }
    *ret = fd;
    return true;
}

static bool is_tun(int fd)
{
    struct sockaddr_un peer, want;
    socklen_t len = sizeof(peer);

    if (!vpn_address(&want, "tun.sock")) {
        return false;
    }
    memset(&peer, 0, sizeof(peer));
    return getpeername(fd, (struct sockaddr *)&peer, &len) == 0 &&
           peer.sun_family == AF_UNIX &&
           !strncmp(peer.sun_path, want.sun_path, sizeof(peer.sun_path));
}

static abi_long tun_setiff(int fd, abi_long arg)
{
    uint8_t *ifr = lock_user(VERIFY_WRITE, arg, RB_IFREQ_SIZE, 1);
    char name[16], reply[16], req[64];
    uint16_t flags;
    ssize_t n;
    int i;

    if (!ifr) {
        return -TARGET_EFAULT;
    }
    flags = lduw_le_p(ifr + 16);
    if ((flags & 0x0f) != 1 /* IFF_TUN */) {
        unlock_user(ifr, arg, 0);
        return -TARGET_EINVAL;
    }
    memcpy(name, ifr, 15);
    name[15] = 0;
    snprintf(req, sizeof(req), "IF %s %u", name[0] ? name : "-", flags);
    if (send(fd, req, strlen(req), MSG_NOSIGNAL) < 0 ||
        (n = wait_reply(fd, reply, sizeof(reply))) <= 0) {
        unlock_user(ifr, arg, 0);
        return -TARGET_EBUSY;
    }
    reply[n] = 0;
    memset(ifr, 0, 16);
    memcpy(ifr, reply, n);
    unlock_user(ifr, arg, RB_IFREQ_SIZE);
    for (i = 0; i < ARRAY_SIZE(tun_names) - 1; i++) {
        if (!tun_names[i].name[0] || tun_names[i].fd == fd) {
            break;
        }
    }
    tun_names[i].fd = fd;
    pstrcpy(tun_names[i].name, sizeof(tun_names[i].name), reply);
    return 0;
}

static abi_long tun_getiff(int fd, abi_long arg)
{
    uint8_t *ifr = lock_user(VERIFY_WRITE, arg, RB_IFREQ_SIZE, 1);
    const char *name = "tun0";
    int i;

    if (!ifr) {
        return -TARGET_EFAULT;
    }
    for (i = 0; i < ARRAY_SIZE(tun_names); i++) {
        if (tun_names[i].name[0] && tun_names[i].fd == fd) {
            name = tun_names[i].name;
        }
    }
    memset(ifr, 0, RB_IFREQ_SIZE);
    pstrcpy((char *)ifr, 16, name);
    stw_le_p(ifr + 16, 1 | 0x1000 /* IFF_TUN | IFF_NO_PI */);
    unlock_user(ifr, arg, RB_IFREQ_SIZE);
    return 0;
}

bool rb_vpn_drop(int fd)
{
    return vpn_dir() && is_tun(fd);
}

/* ---------------------------------------------------- tunN 的位址與路由 */

static bool tun_name(const char *n)
{
    return !strncmp(n, "tun", 3) && n[3] >= '0' && n[3] <= '9';
}

static bool tun_by_index(int index, char name[16])
{
    if (index < RB_TUN_INDEX || index >= RB_TUN_INDEX + 32) {
        return false;
    }
    snprintf(name, 16, "tun%d", index - RB_TUN_INDEX);
    return true;
}

static abi_long reply_status(bool ok, const char *reply)
{
    if (!ok || !strcmp(reply, "nodev")) {
        return -TARGET_ENODEV;
    }
    return strcmp(reply, "err") ? 0 : -TARGET_EINVAL;
}

static bool route_ioctl(int fd, int cmd, abi_long arg, abi_long *ret)
{
    bool add = cmd == 0x890B; /* SIOCADDRT */
    int domain = sock_int(fd, SO_DOMAIN, 0);
    char name[16], ip[INET6_ADDRSTRLEN], reply[16];
    uint8_t *rt;
    int prefix;

    if (domain == AF_INET6) {          /* struct in6_rtmsg（72 位元組） */
        rt = lock_user(VERIFY_READ, arg, 72, 1);
        if (!rt) {
            return false;
        }
        if (!tun_by_index(ldl_le_p(rt + 68), name)) {
            unlock_user(rt, arg, 0);
            return false;
        }
        inet_ntop(AF_INET6, rt, ip, sizeof(ip));
        prefix = lduw_le_p(rt + 52);
        unlock_user(rt, arg, 0);
    } else {                           /* struct rtentry：rt_dev 在位移 68 */
        abi_ulong dev;
        char *s;

        rt = lock_user(VERIFY_READ, arg, 72, 1);
        if (!rt) {
            return false;
        }
        dev = ldl_le_p(rt + 68);
        s = dev ? lock_user_string(dev) : NULL;
        if (!s || !tun_name(s)) {
            if (s) {
                unlock_user(s, dev, 0);
            }
            unlock_user(rt, arg, 0);
            return false;
        }
        pstrcpy(name, sizeof(name), s);
        unlock_user(s, dev, 0);
        inet_ntop(AF_INET, rt + 8, ip, sizeof(ip));         /* rt_dst */
        prefix = ctpop32(ldl_he_p(rt + 40));                /* rt_genmask */
        unlock_user(rt, arg, 0);
    }
    *ret = reply_status(vpn_ask(reply, sizeof(reply), -1, "route %s %s %s/%d",
                                add ? "add" : "del", name, ip, prefix), reply);
    return true;
}

static bool iface_ioctl(int fd, int cmd, abi_long arg, abi_long *ret)
{
    char name[16], value[INET6_ADDRSTRLEN], addr[16], mask[16], reply[128];
    int index, mtu, prefix;
    unsigned flags;
    uint8_t *ifr;
    char *colon;

    switch (cmd) {
    case 0x890B:                       /* SIOCADDRT */
    case 0x890C:                       /* SIOCDELRT */
        return route_ioctl(fd, cmd, arg, ret);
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

    if (cmd == 0x8916 && sock_int(fd, SO_DOMAIN, 0) == AF_INET6) {
        /* struct in6_ifreq：位址、前綴長度、介面索引 */
        ifr = lock_user(VERIFY_READ, arg, 24, 1);
        if (!ifr) {
            return false;
        }
        if (!tun_by_index(ldl_le_p(ifr + 20), name)) {
            unlock_user(ifr, arg, 0);
            return false;
        }
        inet_ntop(AF_INET6, ifr, value, sizeof(value));
        prefix = ldl_le_p(ifr + 16);
        unlock_user(ifr, arg, 0);
        *ret = reply_status(vpn_ask(reply, sizeof(reply), -1, "if %s addr6 %s/%d",
                                    name, value, prefix), reply);
        return true;
    }

    ifr = lock_user(VERIFY_WRITE, arg, RB_IFREQ_SIZE, 1);
    if (!ifr) {
        return false;
    }
    memcpy(name, ifr, 15);
    name[15] = 0;
    colon = strchr(name, ':');         /* tun0:1 之類的位址別名 */
    if (colon) {
        *colon = 0;
    }
    if (!tun_name(name)) {
        unlock_user(ifr, arg, 0);
        return false;
    }

    switch (cmd) {
    case 0x8914:
        *ret = reply_status(vpn_ask(reply, sizeof(reply), -1, "if %s flags %u",
                                    name, lduw_le_p(ifr + 16)), reply);
        break;
    case 0x8922:
        *ret = reply_status(vpn_ask(reply, sizeof(reply), -1, "if %s mtu %d",
                                    name, ldl_le_p(ifr + 16)), reply);
        break;
    case 0x8916:
    case 0x891C:
        inet_ntop(AF_INET, ifr + 20, value, sizeof(value));
        *ret = reply_status(vpn_ask(reply, sizeof(reply), -1, "if %s %s %s", name,
                                    cmd == 0x8916 ? "addr" : "mask", value), reply);
        break;
    case 0x8918:
    case 0x891A:
    case 0x8936:
        *ret = 0;
        break;
    default:
        if (!vpn_ask(reply, sizeof(reply), -1, "if %s get", name) ||
            sscanf(reply, "ok %d %u %d %15s %15s", &index, &flags, &mtu,
                   addr, mask) != 5) {
            *ret = -TARGET_ENODEV;
            break;
        }
        *ret = 0;
        memset(ifr + 16, 0, 16);
        if (cmd == 0x8913) {
            stw_le_p(ifr + 16, flags);
        } else if (cmd == 0x8921) {
            stl_le_p(ifr + 16, mtu);
        } else if (cmd == 0x8933) {
            stl_le_p(ifr + 16, index);
        } else if (cmd == 0x8927) {
            stw_le_p(ifr + 16, 65534 /* ARPHRD_NONE */);
        } else {
            stw_le_p(ifr + 16, AF_INET);
            if (cmd != 0x8919) {       /* 點對點介面沒有廣播位址 */
                inet_pton(AF_INET, cmd == 0x891B ? mask : addr, ifr + 20);
            }
        }
        break;
    }
    unlock_user(ifr, arg, RB_IFREQ_SIZE);
    return true;
}

bool rb_vpn_ioctl(int fd, int cmd, abi_long arg, abi_long *ret)
{
    uint32_t c = cmd;

    if (!vpn_dir()) {
        return false;
    }
    /* TUN ioctl：_IOW／_IOR('T', 200..216, int)；終端機的 'T' 指令沒有這個格式。 */
    if (((c >> 8) == 0x400454 || (c >> 8) == 0x800454) &&
        (c & 0xff) >= 200 && (c & 0xff) <= 216) {
        if (!is_tun(fd)) {
            return false;
        }
        if (c == 0x400454ca) {                 /* TUNSETIFF */
            *ret = tun_setiff(fd, arg);
        } else if (c == 0x800454d2) {          /* TUNGETIFF */
            *ret = tun_getiff(fd, arg);
        } else {
            *ret = 0;                          /* 其餘設定沒有作用 */
        }
        return true;
    }
    return iface_ioctl(fd, cmd, arg, ret);
}

/* ------------------------------------------------------------ netd 事件 */

static uint32_t uevent_fds[RB_MAXFD / 32];

static bool is_uevent(int fd)
{
    return fd >= 0 && fd < RB_MAXFD &&
           (qatomic_read(&uevent_fds[fd / 32]) >> (fd % 32) & 1);
}

int rb_vpn_socket(int domain, int type, int protocol)
{
    char reply[16];
    int sv[2];

    /* 權限形狀第一步：iptables/libiptc 開 SOCK_RAW/IPPROTO_RAW，
     * 宿主 App uid 無 CAP_NET_RAW 直接 EPERM，後面的 GET_INFO
     * 代答根本接不到。給一支普通 UDP fd 當假 raw socket，
     * getsockopt/setsockopt 由 rb_vpn_*sockopt 代答（見下）。 */
    if ((domain == AF_INET || domain == AF_INET6) &&
        (type & 0xf) == SOCK_RAW && exec_path &&
        (g_str_has_suffix(exec_path, "/system/bin/iptables") ||
         g_str_has_suffix(exec_path, "/system/bin/ip6tables"))) {
        int fd = socket(domain,
                        SOCK_DGRAM | (type & (SOCK_CLOEXEC | SOCK_NONBLOCK)),
                        0);
        if (fd >= 0) {
            static unsigned s_raw;
            if (s_raw++ < 8) {
                fprintf(stderr, "rb_vpn: iptables raw socket 代答 fd=%d"
                                "（權限形狀）\n", fd);
            }
            return fd;
        }
        return -1;
    }

    if (!vpn_dir() || domain != AF_NETLINK ||
        protocol != NETLINK_KOBJECT_UEVENT || !exec_path ||
        !g_str_has_suffix(exec_path, "/system/bin/netd")) {
        return -1;
    }
    if (socketpair(AF_UNIX, SOCK_DGRAM | (type & (SOCK_CLOEXEC | SOCK_NONBLOCK)),
                   0, sv) < 0) {
        return -1;
    }
    vpn_ask(reply, sizeof(reply), sv[1], "uevent");
    close(sv[1]);
    if (sv[0] >= RB_MAXFD) {
        close(sv[0]);
        return -1;
    }
    qatomic_or(&uevent_fds[sv[0] / 32], 1u << (sv[0] % 32));
    return sv[0];
}

bool rb_vpn_bind(int fd, abi_long *ret)
{
    if (!is_uevent(fd)) {
        return false;
    }
    *ret = 0;
    return true;
}

void rb_vpn_recvmsg(int fd, struct msghdr *msg, socklen_t namecap, size_t controlcap)
{
    struct sockaddr_nl kernel = { .nl_family = AF_NETLINK, .nl_groups = 1 };

    if (!is_uevent(fd)) {
        return;
    }
    if (msg->msg_name && msg->msg_name != (void *)-1 && namecap) {
        memcpy(msg->msg_name, &kernel, MIN(namecap, sizeof(kernel)));
        msg->msg_namelen = sizeof(kernel);
    }
    if (msg->msg_control && controlcap >= CMSG_SPACE(sizeof(struct ucred))) {
        struct cmsghdr *c;

        msg->msg_controllen = CMSG_SPACE(sizeof(struct ucred));
        memset(msg->msg_control, 0, msg->msg_controllen);
        c = CMSG_FIRSTHDR(msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_CREDENTIALS;   /* 內容全 0：核心（uid 0） */
        c->cmsg_len = CMSG_LEN(sizeof(struct ucred));
    }
    msg->msg_flags = 0;
}

void rb_vpn_close(int fd)
{
    if (is_uevent(fd)) {
        qatomic_and(&uevent_fds[fd / 32], ~(1u << (fd % 32)));
    }
}

/* -------------------------------------------------------------- protect() */

static void set_mark(int fd, int mark)
{
    setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &mark, sizeof(mark));
}

/* iptables 假表狀態（權限形狀）：每次 iptables 都是新行程，SET_REPLACE
 * 寫入的完整表（含 netd 自訂 chain）必須跨行程保存，否則下一次
 * GET_INFO/GET_ENTRIES 只回最小空表，libiptc 找不到 st_*_POSTROUTING
 * 等 chain，VPN establish 被判死（diag 20261227-2339）。
 * 狀態放 GUEST_VPN（<run>/vpn，GuestRunner 每開機清 run），形狀與
 * 核心表同壽命：同場開機內持久、重開機歸零。原樣保存 ipt_replace
 * 載荷，讀表時照核心語意回 hook/underflow/num/size 與 entries。 */
#if defined(TARGET_AARCH64)
#define RB_IPT_REPLACE_HDR 96   /* LP64 ipt_replace 頭（counters 指標 8） */
#else
#define RB_IPT_REPLACE_HDR 92   /* arm32 ipt_replace/ip6t_replace 頭 */
#endif
#define RB_IPT_MAX_SIZE    (1u << 20)

static bool ipt_table_ok(const char *table)
{
    size_t i, n = strlen(table);
    if (!n || n > 16) {
        return false;
    }
    for (i = 0; i < n; i++) {
        if (!((table[i] >= 'a' && table[i] <= 'z') ||
              (table[i] >= '0' && table[i] <= '9') || table[i] == '_')) {
            return false;
        }
    }
    return true;
}

static int ipt_state_lock(void)
{
    char path[PATH_MAX];
    int fd;
    if (!vpn_dir()) {
        return -1;
    }
    mkdir(vpn_dir(), 0755);
    if (snprintf(path, sizeof(path), "%s/ipt-state.lock", vpn_dir()) >=
        (int)sizeof(path)) {
        return -1;
    }
    fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0) {
        flock(fd, LOCK_EX);
    }
    return fd;
}

static bool ipt_state_path(char *path, size_t cap, int level,
                           const char *table)
{
    return vpn_dir() && ipt_table_ok(table) &&
           snprintf(path, cap, "%s/ipt-%d-%s.bin", vpn_dir(), level,
                    table) < (int)cap;
}

/* 保存 SET_REPLACE 載荷；驗證形狀不合就回 false（呼叫端照舊代答成功，
 * 但入誌講清，免得假成功藏死因）。 */
static bool ipt_state_store(int level, const uint8_t *buf, uint32_t len)
{
    char table[32] = { 0 }, path[PATH_MAX], tmp[PATH_MAX];
    uint32_t size, num;
    int lock, fd;
    bool ok = false;

    if (len < RB_IPT_REPLACE_HDR) {
        return false;
    }
    memcpy(table, buf, 31);
    memcpy(&num, buf + 36, 4);
    memcpy(&size, buf + 40, 4);
    if (!ipt_state_path(path, sizeof(path), level, table) ||
        !size || size > RB_IPT_MAX_SIZE || !num || num > 65536 ||
        len < RB_IPT_REPLACE_HDR + size) {
        return false;
    }
    if (snprintf(tmp, sizeof(tmp), "%s.tmp%ld", path, (long)getpid()) >=
        (int)sizeof(tmp)) {
        return false;
    }
    lock = ipt_state_lock();
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) {
        uint32_t total = RB_IPT_REPLACE_HDR + size, done = 0;
        ok = true;
        while (done < total) {
            ssize_t w = write(fd, buf + done, total - done);
            if (w <= 0) {
                ok = false;
                break;
            }
            done += w;
        }
        if (close(fd) < 0) {
            ok = false;
        }
        if (ok && rename(tmp, path) < 0) {
            ok = false;
        }
        if (!ok) {
            unlink(tmp);
        }
    }
    if (lock >= 0) {
        close(lock);
    }
    if (ok) {
        static unsigned s_store;
        if (s_store++ < 16) {
            fprintf(stderr, "rb_vpn: iptables chain 狀態保存 level=%d "
                            "table=%s entries=%u size=%u（權限形狀）\n",
                    level, table, num, size);
        }
    }
    return ok;
}

/* 讀回先前 SET_REPLACE 的表；沒有或形狀不合回 NULL（走最小空表）。 */
static uint8_t *ipt_state_load(int level, const char *table, uint32_t *lenp)
{
    char path[PATH_MAX], name[32] = { 0 };
    struct stat st;
    uint8_t *buf = NULL;
    uint32_t size;
    int lock, fd;

    *lenp = 0;
    if (!ipt_state_path(path, sizeof(path), level, table)) {
        return NULL;
    }
    lock = ipt_state_lock();
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0 && fstat(fd, &st) == 0 &&
        st.st_size >= RB_IPT_REPLACE_HDR &&
        st.st_size <= RB_IPT_REPLACE_HDR + RB_IPT_MAX_SIZE) {
        buf = g_malloc(st.st_size);
        if (read(fd, buf, st.st_size) == st.st_size) {
            memcpy(name, buf, 31);
            memcpy(&size, buf + 40, 4);
            if (!strcmp(name, table) && size &&
                st.st_size >= RB_IPT_REPLACE_HDR + size) {
                *lenp = RB_IPT_REPLACE_HDR + size;
            } else {
                g_free(buf);
                buf = NULL;
            }
        } else {
            g_free(buf);
            buf = NULL;
        }
    }
    if (fd >= 0) {
        close(fd);
    }
    if (lock >= 0) {
        close(lock);
    }
    return buf;
}

bool rb_vpn_setsockopt(int fd, int level, int optname, abi_ulong optval,
                       socklen_t optlen, abi_long *ret)
{
    char name[16] = { 0 };
    uint32_t mark;

    if (is_uevent(fd)) {
        *ret = 0;
        return true;
    }
    /* 權限形狀（永帥定先試權限路、不先替身）：netd 的 iptables
     * 以 SOL_IP/SOL_IPV6 的 IPT_SO_SET_REPLACE(64)/ADD_COUNTERS(65)
     * 寫 netfilter 表，宿主不給 CAP_NET_ADMIN 一律 EPERM，VPN
     * establish 死在 mangle/nat 規則（diag 20261227-2229）。
     * 引擎代答成功：客體流量本來就走 radiod 代理，規則不需真的
     * 進宿主 netfilter。入誌留判準，權限路不通再退替身。 */
    if ((level == 0 /* SOL_IP */ || level == 41 /* SOL_IPV6 */) &&
        (optname == 64 || optname == 65)) {
        static unsigned s_ipt;
        bool saved = true;
        if (optname == 64) {
            /* SET_REPLACE：完整表原樣保存，chain 狀態跨行程持久。 */
            void *p = lock_user(VERIFY_READ, optval, optlen, 1);
            saved = p && ipt_state_store(level, p, optlen);
            if (p) {
                unlock_user(p, optval, 0);
            }
        }
        if (s_ipt++ < 16) {
            fprintf(stderr, "rb_vpn: iptables setsockopt level=%d opt=%d "
                            "代答成功 chain狀態=%s（權限形狀）\n",
                    level, optname, saved ? "已保存" : "未保存");
        }
        *ret = 0;
        return true;
    }
    if (!vpn_dir() || level != TARGET_SOL_SOCKET) {
        return false;
    }
    if (optname == TARGET_SO_BINDTODEVICE) {
        size_t n = MIN(optlen, sizeof(name) - 1);

        if (n && copy_from_user(name, optval, n)) {
            *ret = -TARGET_EFAULT;
            return true;
        }
        if (!strcmp(name, "eth0") || !strcmp(name, "rmnet0") ||
            !strcmp(name, "wlan0")) {
            set_mark(fd, RB_MARK);     /* 綁到實體介面＝protect() */
        } else if (!name[0] || tun_name(name)) {
            if (sock_int(fd, SO_PRIORITY, 0) == RB_MARK) {
                set_mark(fd, 0);
            }
        } else {
            return false;
        }
        *ret = 0;
        return true;
    }
    /* Android 5.0 起：netd 以 fwmark 的 protectedFromVpn 位元標記。 */
    if (optname == TARGET_SO_MARK && optlen >= sizeof(mark) &&
        !get_user_u32(mark, optval) && (mark & (1u << 17))) {
        set_mark(fd, RB_MARK);
    }
    return false;                      /* SO_MARK 照原本處理 */
}


/* iptables 讀表（權限形狀）：IPT_SO_GET_INFO(64)/GET_ENTRIES(65)/
 * GET_REVISION_MATCH(66)/GET_REVISION_TARGET(67)，level SOL_IP/
 * SOL_IPV6。回一張最小空表：每個 valid hook 一條 underflow
 * （標準 target、verdict ACCEPT）＋尾巴一條 ERROR entry，
 * 形狀與真核心空表一致（filter: num=4 size=620），libiptc
 * 才初始化得起來；寫表 SET_REPLACE 代答成功（rb_vpn_setsockopt）。
 * 規則不進宿主 netfilter：客體流量本來就走 radiod 代理。 */
static uint32_t ipt_valid_hooks(const char *table)
{
    if (!strcmp(table, "mangle")) {
        return 0x1f;
    }
    if (!strcmp(table, "nat")) {
        return 0x19;    /* PREROUTING|LOCAL_OUT|POSTROUTING */
    }
    if (!strcmp(table, "raw")) {
        return 0x03;    /* PREROUTING|LOCAL_OUT */
    }
    return 0x0e;        /* filter/security: LOCAL_IN|FORWARD|LOCAL_OUT */
}

bool rb_vpn_getsockopt(int fd, int level, int optname, abi_ulong optval,
                       abi_ulong optlen, abi_long *ret)
{
    uint32_t len, hooks, nhook = 0, hdr, std_sz, err_sz, size, off;
    void *p;
    char table[32] = { 0 };
    int i;

    (void)fd;
    if ((level != 0 && level != 41) || optname < 64 || optname > 67) {
        return false;
    }
    if (get_user_u32(len, optlen)) {
        *ret = -TARGET_EFAULT;
        return true;
    }
    p = lock_user(VERIFY_WRITE, optval, len, 0);
    if (!p) {
        *ret = -TARGET_EFAULT;
        return true;
    }
    if (optname >= 66) {
        /* ipt_get_revision: name[29] revision(u8)；回 0 走基準形狀 */
        if (len >= 32) {
            ((uint8_t *)p)[29] = 0;
        }
        unlock_user(p, optval, len);
        *ret = 0;
        return true;
    }
    memcpy(table, p, 31);
    {
        /* 有保存的表就照核心語意回它（含自訂 chain），不回最小空表。 */
        uint32_t slen = 0, ssize;
        uint8_t *saved = ipt_state_load(level, table, &slen);
        if (saved) {
            memcpy(&ssize, saved + 40, 4);
            if (optname == 64) {
                if (len >= 84) {
                    uint32_t *w = p;
                    memset(p, 0, 84);
                    memcpy(p, table, 32);
                    memcpy(w + 8, saved + 32, 4);    /* valid_hooks */
                    memcpy(w + 9, saved + 44, 20);   /* hook_entry */
                    memcpy(w + 14, saved + 64, 20);  /* underflow */
                    memcpy(w + 19, saved + 36, 4);   /* num_entries */
                    w[20] = ssize;
                }
            } else if (len >= 36) {
                uint32_t avail = len - 36;
                memset(p, 0, len < 36 + ssize ? len : 36 + ssize);
                memcpy(p, table, 32);
                *(uint32_t *)((uint8_t *)p + 32) = ssize;
                memcpy((uint8_t *)p + 36, saved + RB_IPT_REPLACE_HDR,
                       MIN(avail, ssize));
            }
            {
                static unsigned s_load;
                if (s_load++ < 16) {
                    fprintf(stderr, "rb_vpn: iptables getsockopt level=%d "
                                    "opt=%d table=%s 代答保存表 size=%u"
                                    "（權限形狀 chain 狀態）\n",
                            level, optname, table, ssize);
                }
            }
            g_free(saved);
            unlock_user(p, optval, len);
            *ret = 0;
            return true;
        }
    }
    hooks = ipt_valid_hooks(table);
    for (i = 0; i < 5; i++) {
        nhook += (hooks >> i) & 1;
    }
    /* arm32 ipt_entry/ip6t_entry 頭大小與標準/ERROR target 總長 */
    hdr = level == 41 ? 160 : 112;
    std_sz = hdr + 36;
    err_sz = hdr + 64;
    size = nhook * std_sz + err_sz;

    if (optname == 64) {
        /* ipt_getinfo: name[32] valid_hooks hook_entry[5]
         * underflow[5] num_entries size（arm32 佈局 84 bytes） */
        if (len >= 84) {
            uint32_t *w = p;
            memset(p, 0, 84);
            memcpy(p, table, 32);
            w[8] = hooks;
            off = 0;
            for (i = 0; i < 5; i++) {
                if ((hooks >> i) & 1) {
                    w[9 + i] = off;     /* hook_entry */
                    w[14 + i] = off;    /* underflow */
                    off += std_sz;
                }
            }
            w[19] = nhook + 1;          /* num_entries（含 ERROR） */
            w[20] = size;
        }
    } else if (len >= 36) {
        /* ipt_get_entries: name[32] size entrytable[] */
        uint8_t *e = (uint8_t *)p + 36;
        uint32_t avail = len - 36;
        memset(p, 0, len < 36 + size ? len : 36 + size);
        memcpy(p, table, 32);
        *(uint32_t *)((uint8_t *)p + 32) = size;
        off = 0;
        for (i = 0; i < 5 && off + std_sz <= avail; i++) {
            uint8_t *en;
            if (!((hooks >> i) & 1)) {
                continue;
            }
            en = e + off;
            *(uint16_t *)(en + hdr - 24) = hdr;        /* target_offset */
            *(uint16_t *)(en + hdr - 22) = std_sz;     /* next_offset */
            *(uint16_t *)(en + hdr) = 36;              /* target_size */
            *(int32_t *)(en + hdr + 32) = -2;          /* verdict ACCEPT */
            off += std_sz;
        }
        if (off + err_sz <= avail) {
            uint8_t *en = e + off;
            *(uint16_t *)(en + hdr - 24) = hdr;
            *(uint16_t *)(en + hdr - 22) = err_sz;
            *(uint16_t *)(en + hdr) = 64;
            memcpy(en + hdr + 2, "ERROR", 6);
            memcpy(en + hdr + 32, "ERROR", 6);
        }
    }
    unlock_user(p, optval, len);
    static unsigned s_iptg;
    if (s_iptg++ < 8) {
        fprintf(stderr, "rb_vpn: iptables getsockopt level=%d opt=%d "
                        "table=%s 代答最小表 hooks=%x（權限形狀）\n",
                level, optname, table, hooks);
    }
    *ret = 0;
    return true;
}

/* -------------------------------------------------------------- 路由導向 */

typedef struct {
    bool set;
    bool v6;
    uint16_t port;
    uint8_t addr[16];
} RbDst;

/* 代理埠 → 原本的目的地（本行程的快取；沒有時問 radiod）。 */
static RbDst dsts[RB_PROXY_LAST - RB_PROXY_FIRST + 1];

static const uint8_t mapped_loopback[16] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 127, 0, 0, 1
};

/*
 * 問 radiod 某個目的地怎麼走。UDP 每個 sendto 都會問，所以同一目的地的答案
 * 保留 2 秒（radiod 的代理埠至少保留 30 秒）。每個執行緒一份，不需要鎖。
 */
static bool ask_via(char *reply, size_t cap, char kind, const char *ip,
                    unsigned port)
{
    static __thread struct {
        char key[64];
        char reply[32];
        int64_t until;
    } cache[4];
    static __thread unsigned next;
    int64_t now = g_get_monotonic_time();
    char key[64];
    int i;

    snprintf(key, sizeof(key), "%c %s %u", kind, ip, port);
    for (i = 0; i < ARRAY_SIZE(cache); i++) {
        if (cache[i].until > now && !strcmp(cache[i].key, key)) {
            pstrcpy(reply, cap, cache[i].reply);
            return true;
        }
    }
    if (!vpn_ask(reply, cap, -1, "via %s", key)) {
        return false;
    }
    i = next++ % ARRAY_SIZE(cache);
    pstrcpy(cache[i].key, sizeof(cache[i].key), key);
    pstrcpy(cache[i].reply, sizeof(cache[i].reply), reply);
    cache[i].until = now + 2 * G_USEC_PER_SEC;
    return true;
}

int rb_vpn_route(int fd, void *addr, size_t len)
{
    struct sockaddr_in *in = addr;
    struct sockaddr_in6 *in6 = addr;
    char ip[INET6_ADDRSTRLEN], reply[32];
    const uint8_t *a4 = NULL;
    int family, type, proto;
    unsigned local;
    uint16_t port;
    RbDst *d;

    if (!vpn_dir() || !addr || len < sizeof(sa_family_t)) {
        return RB_VPN_DIRECT;
    }
    family = ((struct sockaddr *)addr)->sa_family;
    if (family == AF_INET && len >= sizeof(*in)) {
        a4 = (const uint8_t *)&in->sin_addr;
        port = ntohs(in->sin_port);
    } else if (family == AF_INET6 && len >= sizeof(*in6)) {
        if (IN6_IS_ADDR_LOOPBACK(&in6->sin6_addr) ||
            IN6_IS_ADDR_UNSPECIFIED(&in6->sin6_addr)) {
            return RB_VPN_DIRECT;
        }
        if (IN6_IS_ADDR_V4MAPPED(&in6->sin6_addr)) {
            a4 = in6->sin6_addr.s6_addr + 12;
        }
        port = ntohs(in6->sin6_port);
    } else {
        return RB_VPN_DIRECT;
    }
    /* 本機、以及只存在於引擎裡的虛擬區網 10.0.2.0/24（含 DNS）照原本處理。 */
    if (port == 0 || (a4 && (a4[0] == 127 || !(a4[0] | a4[1] | a4[2] | a4[3]) ||
                             (a4[0] == 10 && a4[1] == 0 && a4[2] == 2)))) {
        return RB_VPN_DIRECT;
    }
    if (sock_int(fd, SO_PRIORITY, 0) == RB_MARK) {
        return RB_VPN_PROTECTED;
    }
    if (!vpn_up()) {
        return RB_VPN_DIRECT;
    }
    type = sock_int(fd, SO_TYPE, 0);
    proto = sock_int(fd, SO_PROTOCOL, 0);
    if (!((type == SOCK_STREAM && proto == IPPROTO_TCP) ||
          (type == SOCK_DGRAM && proto == IPPROTO_UDP))) {
        return RB_VPN_DIRECT;
    }
    if (a4) {
        inet_ntop(AF_INET, a4, ip, sizeof(ip));
    } else {
        inet_ntop(AF_INET6, &in6->sin6_addr, ip, sizeof(ip));
    }
    if (!ask_via(reply, sizeof(reply), type == SOCK_STREAM ? 't' : 'u', ip, port)) {
        return RB_VPN_DIRECT;
    }
    if (!strcmp(reply, "unreach")) {
        return -TARGET_ENETUNREACH;
    }
    if (sscanf(reply, "port %u", &local) != 1 ||
        local < RB_PROXY_FIRST || local > RB_PROXY_LAST) {
        return RB_VPN_DIRECT;
    }
    d = &dsts[local - RB_PROXY_FIRST];
    d->v6 = !a4;
    d->port = port;
    if (a4) {
        memcpy(d->addr, a4, 4);
    } else {
        memcpy(d->addr, &in6->sin6_addr, 16);
    }
    d->set = true;
    if (family == AF_INET) {
        in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        in->sin_port = htons(local);
    } else {
        memcpy(&in6->sin6_addr, mapped_loopback, 16);
        in6->sin6_port = htons(local);
        in6->sin6_scope_id = 0;
    }
    return RB_VPN_ROUTED;
}

static bool lookup(unsigned local, RbDst *out)
{
    RbDst *d = &dsts[local - RB_PROXY_FIRST];
    char reply[128], ip[INET6_ADDRSTRLEN];
    unsigned port;

    if (!d->set) {
        if (!vpn_ask(reply, sizeof(reply), -1, "who %u", local) ||
            sscanf(reply, "%45s %u", ip, &port) != 2) {
            return false;
        }
        d->v6 = strchr(ip, ':') != NULL;
        if (inet_pton(d->v6 ? AF_INET6 : AF_INET, ip, d->addr) != 1) {
            return false;
        }
        d->port = port;
        d->set = true;
    }
    *out = *d;
    return true;
}

bool rb_vpn_restore(void *addr, size_t len)
{
    struct sockaddr_in *in = addr;
    struct sockaddr_in6 *in6 = addr;
    int family;
    unsigned local;
    RbDst d;

    if (!vpn_dir() || !addr || len < sizeof(*in)) {
        return false;
    }
    family = ((struct sockaddr *)addr)->sa_family;
    if (family == AF_INET && ntohl(in->sin_addr.s_addr) == INADDR_LOOPBACK) {
        local = ntohs(in->sin_port);
    } else if (family == AF_INET6 && len >= sizeof(*in6) &&
               !memcmp(&in6->sin6_addr, mapped_loopback, 16)) {
        local = ntohs(in6->sin6_port);
    } else {
        return false;
    }
    if (local < RB_PROXY_FIRST || local > RB_PROXY_LAST || !lookup(local, &d)) {
        return false;
    }
    if (family == AF_INET) {
        if (d.v6) {
            return false;
        }
        memcpy(&in->sin_addr, d.addr, 4);
        in->sin_port = htons(d.port);
    } else {
        if (d.v6) {
            memcpy(&in6->sin6_addr, d.addr, 16);
        } else {
            memcpy(&in6->sin6_addr, mapped_loopback, 12);
            memcpy(in6->sin6_addr.s6_addr + 12, d.addr, 4);
        }
        in6->sin6_port = htons(d.port);
    }
    return true;
}
