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
//     保持直連，避免 VPN 自己的連線又繞回 VPN；SO_MARK 在主機端一律
//     EPERM（無 CAP_NET_ADMIN），由這裡假答成功並記住 mark（4.4 的
//     PROTECT_MARK=1、5.0+ fwmark 的 protectedFromVpn 位元）；
//   * netd 的 fwmark 二級表程式化是 netlink RTM_NEWROUTE/NEWRULE
//     （4.4 是 fork /system/bin/ip，5.0+ netd 自己送）：guest_net_answer
//     呼叫 rb_vpn_netlink 翻成 radiod 路由，exempt 規則變成 radiod 的
//     豁免清單，否則 radiod 永遠不知道哪些目的地要走 TUN；
//   * netd 的核心事件 socket 換成一對 AF_UNIX，介面移除時由 radiod 通知框架。
#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "qemu/host-utils.h"
#include "qemu.h"
#include "user-internals.h"

#include <arpa/inet.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/un.h>

#include "rb_vpn.h"

#define RB_MARK        5      /* SO_PRIORITY 記號；IP_TOS 換算不出這個值 */
/* RB_TUN_INDEX 在 rb_vpn.h（guest_net.c 的 GETLINK dump 也要用）。 */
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

    if (domain == AF_INET6) {          /* struct in6_rtmsg */
#if defined(TARGET_AARCH64)
        /* LP64：dst_len@52(u16)、ifindex@76，sizeof 80。舊寫法@68 只對 ILP32。 */
        rt = lock_user(VERIFY_READ, arg, 80, 1);
        if (!rt) {
            return false;
        }
        if (!tun_by_index(ldl_le_p(rt + 76), name)) {
            unlock_user(rt, arg, 0);
            return false;
        }
#else
        /* ILP32：dst_len@52(u16)、ifindex@68，sizeof 72。 */
        rt = lock_user(VERIFY_READ, arg, 72, 1);
        if (!rt) {
            return false;
        }
        if (!tun_by_index(ldl_le_p(rt + 68), name)) {
            unlock_user(rt, arg, 0);
            return false;
        }
#endif
        inet_ntop(AF_INET6, rt, ip, sizeof(ip));
        prefix = lduw_le_p(rt + 52);
        unlock_user(rt, arg, 0);
    } else {                           /* struct rtentry（兩種版位，見下） */
        /*
         * 客體有兩種 rtentry 版位，都要認：
         *   kernel/bionic（linux/route.h，Android 4.4–8.0 的 JNI 都用它）：
         *     rt_pad1 在最前，ARM32: dst 位址@8、genmask 位址@40、dev@68；
         *     aarch64: dst@12、genmask@44、dev@88。
         *   musl（部分測試程式與工具用它）：無 rt_pad1，
         *     ARM32: dst@4、genmask@36、dev@64；aarch64: dst@4、genmask@36、dev@80。
         * 2026-12-27 的修法只把 dev 從 68 改到 60，是對著 musl 版的
         * 原始碼測試程式調的，反而讓真客體（bionic 版）的路由全數落空：
         * 讀到的 dev 是別的行程留 0 的欄位，SIOCADDRT 直接穿到主機。
         * 這裡兩版都試，哪個 dev 指標真的指向 "tunN" 字串就用哪版的
         * dst/genmask 位移，另一版的同位移欄位是 0 或小整數，不會誤認。
         */
#if defined(TARGET_AARCH64)
        static const struct { int dev, dst, mask; } layouts[] = {
            { 88, 12, 44 }, { 80, 4, 36 },
        };
        rt = lock_user(VERIFY_READ, arg, 120, 1);
#else
        static const struct { int dev, dst, mask; } layouts[] = {
            { 68, 8, 40 }, { 64, 4, 36 },
        };
        rt = lock_user(VERIFY_READ, arg, 84, 1);
#endif
        bool found = false;
        size_t i;

        if (!rt) {
            return false;
        }
        for (i = 0; i < ARRAY_SIZE(layouts) && !found; i++) {
            abi_ulong dev;
            char *s;

#if defined(TARGET_AARCH64)
            dev = (abi_ulong)ldl_le_p(rt + layouts[i].dev) |
                  (abi_ulong)ldl_le_p(rt + layouts[i].dev + 4) << 32;
#else
            dev = ldl_le_p(rt + layouts[i].dev);
#endif
            s = dev ? lock_user_string(dev) : NULL;
            if (!s) {
                continue;
            }
            if (tun_name(s)) {
                pstrcpy(name, sizeof(name), s);
                inet_ntop(AF_INET, rt + layouts[i].dst, ip, sizeof(ip));
                prefix = ctpop32(ldl_he_p(rt + layouts[i].mask));
                found = true;
            }
            unlock_user(s, dev, 0);
        }
        unlock_user(rt, arg, 0);
        if (!found) {
            return false;
        }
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

/* 本行程做過 SO_MARK 的 fd 與 mark 值（getsockopt 讀回復原）。位圖無鎖
 * 讀寫同 uevent_fds：fd 生命週期內同一 fd 不會被兩處同時標記。 */
static uint32_t fd_marks[RB_MAXFD];
static uint32_t fd_mark_bits[RB_MAXFD / 32];

static void mark_store(int fd, uint32_t mark)
{
    if (fd < 0 || fd >= RB_MAXFD) {
        return;
    }
    fd_marks[fd] = mark;
    qatomic_or(&fd_mark_bits[fd / 32], 1u << (fd % 32));
}

static bool mark_load(int fd, uint32_t *mark)
{
    if (fd < 0 || fd >= RB_MAXFD ||
        !((qatomic_read(&fd_mark_bits[fd / 32]) >> (fd % 32)) & 1)) {
        return false;
    }
    *mark = fd_marks[fd];
    return true;
}

static void mark_clear(int fd)
{
    if (fd < 0 || fd >= RB_MAXFD) {
        return;
    }
    qatomic_and(&fd_mark_bits[fd / 32], ~(1u << (fd % 32)));
    fd_marks[fd] = 0;
}

/* protect 的 mark 形狀：5.0+ fwmark 的 bit17 protectedFromVpn；
 * 4.4 是 netd NetdConstants 的 PROTECT_MARK=0x1（netId 由 100 起，
 * 低位單一個 1 不會是合法 netId mark）。 */
static bool mark_is_protect(uint32_t mark)
{
    return (mark & (1u << 17)) || mark == 1;
}

void rb_vpn_close(int fd)
{
    mark_clear(fd);
    if (is_uevent(fd)) {
        qatomic_and(&uevent_fds[fd / 32], ~(1u << (fd % 32)));
    }
}

/* -------------------------------------------------------------- protect() */

static void set_mark(int fd, int mark)
{
    setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &mark, sizeof(mark));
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
    if (!vpn_dir() || level != TARGET_SOL_SOCKET) {
        return false;
    }
    if (optname == TARGET_SO_BINDTODEVICE) {
        size_t n = MIN(optlen, sizeof(name) - 1);

        if (n && copy_from_user(name, optval, n)) {
            *ret = -TARGET_EFAULT;
            return true;
        }
        if (!name[0] || tun_name(name)) {
            /* 解綁或綁到 TUN：撤掉 protect 記號，照目的地路由。 */
            if (sock_int(fd, SO_PRIORITY, 0) == RB_MARK) {
                set_mark(fd, 0);
            }
        } else {
            /* 綁到任何非 TUN 介面（eth0／wlan0／rmnet0／pdp0…）＝
             * protect()：流量從實體介面直出，不經 VPN。 */
            set_mark(fd, RB_MARK);
        }
        *ret = 0;
        return true;
    }
    /*
     * SO_MARK 一律假答成功：主機端 setsockopt(SO_MARK) 需要
     * CAP_NET_ADMIN，非特權的引擎行程必 EPERM。舊寫法只記 protect
     * 位元後放行真呼叫，客體 netd 的 FwmarkServer 於是把 -EPERM
     * 回給客戶端，Psiphon 等 App 的 protect()／每次 connect 前的
     * fwmark 標記全數失敗（5.0+ 每個 socket connect 都經 fwmarkd）。
     * mark 記在本行程表裡供 getsockopt 讀回；protect 位元另外譯成
     * SO_PRIORITY 記在 socket 本體，跨行程傳 fd（fwmarkd 在 netd
     * 行程標、App 行程 connect）也保得住。
     */
    if (optname == TARGET_SO_MARK && optlen >= sizeof(mark)) {
        if (get_user_u32(mark, optval)) {
            *ret = -TARGET_EFAULT;
            return true;
        }
        mark_store(fd, mark);
        if (mark_is_protect(mark)) {
            set_mark(fd, RB_MARK);
        } else if (mark == 0 && sock_int(fd, SO_PRIORITY, 0) == RB_MARK) {
            set_mark(fd, 0);           /* 明確清除（含 SELECT_NETWORK 的 UNSET） */
        }
        *ret = 0;
        return true;
    }
    return false;
}

bool rb_vpn_getsockopt(int fd, int level, int optname, abi_ulong optval,
                       abi_ulong optlen_addr, abi_long *ret)
{
    uint32_t mark, len;

    if (!vpn_dir() || level != TARGET_SOL_SOCKET ||
        optname != TARGET_SO_MARK) {
        return false;
    }
    if (get_user_u32(len, optlen_addr)) {
        *ret = -TARGET_EFAULT;
        return true;
    }
    if (!mark_load(fd, &mark)) {
        if (sock_int(fd, SO_PRIORITY, 0) != RB_MARK) {
            return false;              /* 沒人標過：主機回 0 即正確 */
        }
        mark = 1u << 17;               /* 別行程標的 protect：SO_PRIORITY 還在 */
    }
    if (len < sizeof(mark)) {
        *ret = -TARGET_EINVAL;
        return true;
    }
    if (put_user_u32(mark, optval) || put_user_u32(sizeof(mark), optlen_addr)) {
        *ret = -TARGET_EFAULT;
        return true;
    }
    *ret = 0;
    return true;
}

/* --------------------------------------------------- netlink 路由翻譯
 *
 * 客體 netd 程式化路由的兩個世代：
 *   4.4：framework → netd「interface fwmark rule/route/uid/exempt」
 *        → netd fork /system/bin/ip 送 RTM_NEWROUTE／NEWRULE（iptables
 *        的部分由存根假答，ip 的部分沒人管）；
 *   5.0+：netd 的 RouteController 自己用 netlink 送同一批訊息，
 *        table 是 netId，路由帶 RTA_OIF 指向 tun 介面索引。
 * 主機核心沒有 CAP_NET_ADMIN 給引擎行程，兩種都會被 EPERM 擋下，
 * netd 回 400、framework 判 VPN 失敗；就算假答成功，radiod 也不
 * 知道目的地清單（4.4 的路由只存在於二級表，SIOCADDRT 那條路徑
 * 根本不會被走）。guest_net_answer 假答前呼叫 rb_vpn_netlink：
 * 把這些訊息翻成 radiod 的 route/exempt/if 指令，radiod 的路由表
 * 就是單一事實來源，engine 的 connect 導向與 radiod 的 via() 用
 * 同一份清單。
 *
 * 對應關係（radiod 沒有 table 概念，全部壓平到 tunN 的路由清單）：
 *   RTM_NEWROUTE（OIF=tunN）        → route add tunN dst/prefix
 *                                     （二級表 default 路由即 0.0.0.0/0）
 *   RTM_NEWRULE（table=二級表、帶 dst）→ route add <對應 tunN> dst/prefix
 *                                     （4.4 setFwmarkRoute；table→介面由
 *                                     先到的 NEWROUTE default 學，學不到
 *                                     就先存 pending，學到時補送）
 *   RTM_NEWRULE（table=main、帶 dst、無 fwmark）→ exempt（4.4 的
 *                                     fwmark exempt；主機豁免直連）
 *   RTM_NEWADDR（index=tunN）        → if tunN addr/addr6（del 同理）
 * 其餘（eth0/wlan0 的路由、純 fwmark→table 規則、unreachable 路由）
 * radiod 不需要，原樣放行給假答覆。
 */

#define RB_NL_MAX_TABLES 16
#define RB_NL_MAX_PENDING 16

typedef struct {
    char text[96];             /* 一條 radiod ctl 指令 */
} RbNlAction;

typedef struct {
    uint32_t table;
    char iface[16];
} RbNlTable;

typedef struct {
    bool set;
    bool add;
    uint32_t table;
    int family;
    int prefix;
    int addrlen;
    uint8_t addr[16];
} RbNlPending;

static RbNlTable nl_tables[RB_NL_MAX_TABLES];
static unsigned nl_table_next;
static RbNlPending nl_pending[RB_NL_MAX_PENDING];
static unsigned nl_pending_next;
/* 只保護對應表/pending 的快照（不做 I/O）；持有時間是字串拷貝等級。 */
static int nl_spin;

static void nl_lock(void)
{
    while (qatomic_xchg(&nl_spin, 1)) {
        g_usleep(50);
    }
}

static void nl_unlock(void)
{
    qatomic_set(&nl_spin, 0);
}

/* 主機是 LE（x86_64／arm64 手機皆然，guest_net.c 也是這樣直接讀）。 */
static uint16_t nl_rd16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static uint32_t nl_rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

/* RTA_DST 與 FRA_DST 同為 1、RTA_OIF=4、RTA_TABLE/FRA_TABLE 同為 15、
 * FRA_PRIORITY=6、FRA_FWMARK=10（3.4–4.x 穩定值）。 */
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
} RbNlAttrs;

static void nl_collect(const uint8_t *a, size_t len, RbNlAttrs *o)
{
    memset(o, 0, sizeof(*o));
    while (len >= 4) {
        uint16_t alen = nl_rd16(a);
        uint16_t type = nl_rd16(a + 2);
        const uint8_t *data;
        int dlen;
        size_t step;

        if (alen < 4 || alen > len) {
            break;
        }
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
                o->oif = nl_rd32(data);
                o->has_oif = true;
            }
            break;
        case 10:                 /* FRA_FWMARK */
            if (dlen >= 4) {
                o->fwmark = nl_rd32(data);
                o->has_fwmark = true;
            }
            break;
        case 15:                 /* RTA_TABLE／FRA_TABLE */
            if (dlen >= 4) {
                o->table_attr = nl_rd32(data);
                o->has_table = true;
            }
            break;
        default:
            break;
        }
        step = (alen + 3u) & ~3u;
        if (step >= len) {
            break;
        }
        a += step;
        len -= step;
    }
}

static void G_GNUC_PRINTF(4, 5)
nl_act(RbNlAction *acts, int *n, int max, const char *fmt, ...)
{
    va_list ap;

    if (*n >= max) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(acts[*n].text, sizeof(acts[*n].text), fmt, ap);
    va_end(ap);
    (*n)++;
}

static void nl_format_ip(char *out, size_t cap, int family, const uint8_t *bytes,
                         int len)
{
    uint8_t tmp[16] = { 0 };

    if (bytes && len > 0) {
        memcpy(tmp, bytes, MIN(len, 16));
    }
    inet_ntop(family == AF_INET6 || len > 4 ? AF_INET6 : AF_INET, tmp, out, cap);
}

/* table→tun 介面名（呼叫端持 nl_lock）。 */
static bool nl_map_get(uint32_t table, char name[16])
{
    int i;

    for (i = 0; i < RB_NL_MAX_TABLES; i++) {
        if (nl_tables[i].table == table && nl_tables[i].iface[0]) {
            pstrcpy(name, 16, nl_tables[i].iface);
            return true;
        }
    }
    return false;
}

static void nl_map_set(uint32_t table, const char *iface)
{
    int i;

    for (i = 0; i < RB_NL_MAX_TABLES; i++) {
        if ((nl_tables[i].table == table && nl_tables[i].iface[0]) ||
            !nl_tables[i].iface[0]) {
            nl_tables[i].table = table;
            pstrcpy(nl_tables[i].iface, sizeof(nl_tables[i].iface), iface);
            return;
        }
    }
    i = nl_table_next++ % RB_NL_MAX_TABLES;
    nl_tables[i].table = table;
    pstrcpy(nl_tables[i].iface, sizeof(nl_tables[i].iface), iface);
}

static void nl_map_del(uint32_t table)
{
    int i;

    for (i = 0; i < RB_NL_MAX_TABLES; i++) {
        if (nl_tables[i].table == table) {
            nl_tables[i].iface[0] = 0;
        }
    }
}

static void nl_pending_add(uint32_t table, bool add, int family, int prefix,
                           const uint8_t *bytes, int len)
{
    RbNlPending *p = &nl_pending[nl_pending_next++ % RB_NL_MAX_PENDING];

    p->set = true;
    p->table = table;
    p->add = add;
    p->family = family;
    p->prefix = prefix;
    p->addrlen = len;
    memset(p->addr, 0, sizeof(p->addr));
    if (bytes && len > 0) {
        memcpy(p->addr, bytes, MIN(len, 16));
    }
}

/* 學到 table→iface 時把先到的規則補送（呼叫端持鎖）。 */
static void nl_pending_flush(uint32_t table, const char *iface,
                             RbNlAction *acts, int *n, int max)
{
    int i;

    for (i = 0; i < RB_NL_MAX_PENDING; i++) {
        RbNlPending *p = &nl_pending[i];
        char ip[INET6_ADDRSTRLEN];

        if (!p->set || p->table != table) {
            continue;
        }
        nl_format_ip(ip, sizeof(ip), p->family, p->addr, p->addrlen);
        nl_act(acts, n, max, "route %s %s %s/%d", p->add ? "add" : "del",
               iface, ip, p->prefix);
        p->set = false;
    }
}

/* 一個 nlmsg 轉成 0..N 條 radiod 指令（表狀態在鎖內，I/O 在鎖外）。 */
static int nl_translate(const uint8_t *m, size_t len, RbNlAction *acts, int max)
{
    const uint8_t *pay = m + 16;
    size_t paylen = len - 16;
    uint16_t type = nl_rd16(m + 4);
    int n = 0;

    nl_lock();
    switch (type) {
    case 24:                     /* RTM_NEWROUTE */
    case 25: {                   /* RTM_DELROUTE */
        struct { uint8_t family, dst_len, src_len, tos, table; } *rt;
        RbNlAttrs a;
        char name[16], ip[INET6_ADDRSTRLEN];
        uint32_t table;
        bool add = type == 24, secondary;

        if (paylen < 12) {
            break;
        }
        rt = (void *)pay;
        table = rt->table;
        nl_collect(pay + 12, paylen - 12, &a);
        if (a.has_table) {
            table = a.table_attr;
        }
        if (!a.has_oif || !tun_by_index(a.oif, name)) {
            break;               /* 非 TUN 的路由：radiod 不需要 */
        }
        secondary = table != RT_TABLE_UNSPEC && table != RT_TABLE_DEFAULT &&
                    table != RT_TABLE_MAIN && table != RT_TABLE_LOCAL;
        if (secondary && add) {
            nl_map_set(table, name);
        }
        nl_format_ip(ip, sizeof(ip), rt->family, a.dst, a.dstlen);
        nl_act(acts, &n, max, "route %s %s %s/%d", add ? "add" : "del",
               name, ip, rt->dst_len);
        if (secondary) {
            if (add) {
                nl_pending_flush(table, name, acts, &n, max);
            } else {
                nl_map_del(table);
            }
        }
        break;
    }
    case 32:                     /* RTM_NEWRULE */
    case 33: {                   /* RTM_DELRULE */
        RbNlAttrs a;
        char ip[INET6_ADDRSTRLEN], name[16];
        uint32_t table;
        bool add = type == 32;

        if (paylen < 12 || pay[7] != 1 /* FR_ACT_TO_TBL */) {
            break;
        }
        table = pay[4];
        nl_collect(pay + 12, paylen - 12, &a);
        if (a.has_table) {
            table = a.table_attr;
        }
        if (pay[1] == 0 || !a.dst) {
            break;               /* 純 fwmark→table 規則：路由本身走 NEWROUTE */
        }
        nl_format_ip(ip, sizeof(ip), pay[0], a.dst, a.dstlen);
        if (table == RT_TABLE_MAIN && !a.has_fwmark) {
            nl_act(acts, &n, max, "exempt %s %s/%d", add ? "add" : "del",
                   ip, pay[1]);
        } else if (nl_map_get(table, name)) {
            nl_act(acts, &n, max, "route %s %s %s/%d", add ? "add" : "del",
                   name, ip, pay[1]);
        } else if (table != RT_TABLE_MAIN) {
            nl_pending_add(table, add, pay[0], pay[1], a.dst, a.dstlen);
        }
        break;
    }
    case 20:                     /* RTM_NEWADDR */
    case 21: {                   /* RTM_DELADDR */
        RbNlAttrs a;
        char name[16], ip[INET6_ADDRSTRLEN];
        bool add = type == 20;

        if (paylen < 8 || !tun_by_index(nl_rd32(pay + 4), name)) {
            break;
        }
        nl_collect(pay + 8, paylen - 8, &a);
        if (!a.addr) {
            break;
        }
        nl_format_ip(ip, sizeof(ip), pay[0], a.addr, a.addrlen);
        if (pay[0] == AF_INET6) {
            nl_act(acts, &n, max, "if %s %s %s/%d", name,
                   add ? "addr6" : "deladdr6", ip, pay[1]);
        } else {
            nl_act(acts, &n, max, "if %s %s %s", name,
                   add ? "addr" : "deladdr", ip);
        }
        break;
    }
    default:
        break;
    }
    nl_unlock();
    return n;
}

void rb_vpn_netlink(const void *msg, size_t len)
{
    const uint8_t *m = msg;
    size_t off = 0;

    if (!vpn_dir() || !msg || len < 16) {
        return;
    }
    while (off + 16 <= len) {
        uint32_t mlen = nl_rd32(m + off);
        RbNlAction acts[8];
        int n, i;

        if (mlen < 16 || off + mlen > len) {
            break;
        }
        if (nl_rd16(m + off + 6) & 1 /* NLM_F_REQUEST */) {
            char reply[16];

            n = nl_translate(m + off, mlen, acts, ARRAY_SIZE(acts));
            for (i = 0; i < n; i++) {
                vpn_ask(reply, sizeof(reply), -1, "%s", acts[i].text);
            }
        }
        off += (mlen + 3u) & ~3u;
    }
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
