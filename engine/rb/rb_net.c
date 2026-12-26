// SPDX-License-Identifier: GPL-2.0-or-later
//
// RetroBox 對 QEMU linux-user 的網路相關補充。
//
// 客體的 socket 就是主機的 socket，網路資料本來就直接走主機。這裡只補
// Android 2.3 的 WiFi／行動數據／藍牙需要、而非特權行程做不到的幾件事：
//
//   * insmod/rmmod WiFi 驅動：只改假的 /proc/modules；
//   * 藍牙 HCI 原始 socket 與 HCIDEVUP 等 ioctl（libbluedroid 開關藍牙用）；
//   * L2CAP／SCO／RFCOMM socket 的替身（免得耳機服務不停重試）；
//   * 路由／介面設定 ioctl 回報成功但不碰主機；
//   * 客體「沒有網路」時擋掉對外連線，讓關閉 WiFi 與行動數據真的斷網。
//
// 只有設定了對應的 GUEST_* 環境變數才生效，否則行為與原本相同。
#include "qemu/osdep.h"
#include "qemu.h"
#include "user-internals.h"

#include <netinet/in.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/un.h>

#include "rb_net.h"

/* ---------------------------------------------------------------- 斷網閘門 */

static const volatile char *gate;

static bool net_emulated(void)
{
    static int state = -1;

    if (state < 0) {
        const char *path = getenv("GUEST_NETGATE");

        state = 0;
        if (path && *path) {
            int fd = open(path, O_RDONLY | O_CLOEXEC);

            if (fd >= 0) {
                void *p = mmap(NULL, 1, PROT_READ, MAP_SHARED, fd, 0);

                close(fd);
                if (p != MAP_FAILED) {
                    gate = p;
                    state = 1;
                }
            }
        }
    }
    return state == 1;
}

static bool loopback4(const uint8_t *a)
{
    /* 127/8 與 0.0.0.0（連到 0.0.0.0 就是本機）。 */
    return a[0] == 127 || (a[0] | a[1] | a[2] | a[3]) == 0;
}

bool rb_net_blocked(const void *addr, size_t len)
{
    const struct sockaddr *sa = addr;

    if (!sa || len < sizeof(sa_family_t) || !net_emulated() || *gate != '0') {
        return false;
    }
    if (sa->sa_family == AF_INET && len >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *in = addr;

        return !loopback4((const uint8_t *)&in->sin_addr);
    }
    if (sa->sa_family == AF_INET6 && len >= sizeof(struct sockaddr_in6)) {
        const struct in6_addr *a = &((const struct sockaddr_in6 *)addr)->sin6_addr;

        if (IN6_IS_ADDR_LOOPBACK(a) || IN6_IS_ADDR_UNSPECIFIED(a)) {
            return false;
        }
        if (IN6_IS_ADDR_V4MAPPED(a)) {
            return !loopback4(a->s6_addr + 12);
        }
        return true;
    }
    return false;
}

/* ------------------------------------------------------ 介面／路由 ioctl */

/* struct ifreq（客體的 ABI）：名稱 16 位元組 + 聯合。
 * 32 位元 ARM 是 32 位元組（聯合 16）；LP64（aarch64）是 40 位元組（聯合 24，
 * 因為 ifmap 的 unsigned long 是 8 位元組）。RetroBox arm64。 */
#if defined(TARGET_AARCH64)
#define RB_IFREQ_SIZE 40
#else
#define RB_IFREQ_SIZE 32
#endif

static int virtual_iface(const uint8_t *name)
{
    /* eth0（2.3 世代）與 wlan0（4.2 起 wifi.interface=wlan0）是同一張
     * 虛擬 WiFi 網卡：同索引、同位址 10.0.2.15，DHCP 填的才對得上
     * netd／框架用 SIOCGIFADDR 讀回來的值。少了 wlan0，ioctl 會穿到
     * 主機、回 ENODEV，4.4 的 setInterfaceConfig 就失敗。 */
    if (!strncmp((const char *)name, "eth0", 16) ||
        !strncmp((const char *)name, "wlan0", 16)) {
        return 0;
    }
    if (!strncmp((const char *)name, "rmnet0", 16)) {
        return 1;
    }
    return -1;
}

static void put_ipv4(uint8_t *sa, uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
    memset(sa, 0, 16);
    stw_le_p(sa, AF_INET);
    sa[4] = a;
    sa[5] = b;
    sa[6] = c;
    sa[7] = d;
}

bool rb_net_ioctl(int cmd, abi_long arg, abi_long *ret)
{
    uint8_t *ifr;
    int idx;

    if (!net_emulated()) {
        return false;
    }
    switch (cmd) {
    case 0x890B: /* SIOCADDRT */
    case 0x890C: /* SIOCDELRT */
    case 0x8914: /* SIOCSIFFLAGS */
    case 0x8916: /* SIOCSIFADDR */
    case 0x8918: /* SIOCSIFDSTADDR */
    case 0x891A: /* SIOCSIFBRDADDR */
    case 0x891C: /* SIOCSIFNETMASK */
    case 0x8922: /* SIOCSIFMTU */
    case 0x8924: /* SIOCSIFHWADDR */
    case 0x8936: /* SIOCDIFADDR */
    case 0x8939: /* SIOCKILLADDR（Android） */
        *ret = 0;
        return true;
    case 0x8913: /* SIOCGIFFLAGS */
    case 0x8915: /* SIOCGIFADDR */
    case 0x8917: /* SIOCGIFDSTADDR */
    case 0x8919: /* SIOCGIFBRDADDR（Java 的 NetworkInterface 會問） */
    case 0x891B: /* SIOCGIFNETMASK */
    case 0x8921: /* SIOCGIFMTU */
    case 0x8927: /* SIOCGIFHWADDR */
    case 0x8933: /* SIOCGIFINDEX */
        break;
    default:
        return false;
    }
    ifr = lock_user(VERIFY_WRITE, arg, RB_IFREQ_SIZE, 1);
    if (!ifr) {
        *ret = -TARGET_EFAULT;
        return true;
    }
    idx = virtual_iface(ifr);
    if (idx < 0) {
        unlock_user(ifr, arg, 0);
        return false;
    }
    switch (cmd) {
    case 0x8913:
        /* IFF_UP | IFF_BROADCAST | IFF_RUNNING | IFF_MULTICAST */
        stw_le_p(ifr + 16, 0x1043);
        break;
    case 0x8915:
        put_ipv4(ifr + 16, 10, 0, 2, 15 + idx);
        break;
    case 0x8917:
        put_ipv4(ifr + 16, 10, 0, 2, 2);
        break;
    case 0x8919:
        put_ipv4(ifr + 16, 10, 0, 2, 255);
        break;
    case 0x891B:
        put_ipv4(ifr + 16, 255, 255, 255, 0);
        break;
    case 0x8921:
        stl_le_p(ifr + 16, 1500);
        break;
    case 0x8927:
        memset(ifr + 16, 0, 16);
        stw_le_p(ifr + 16, 1);              /* ARPHRD_ETHER */
        memcpy(ifr + 18, "\x02\x00\x5e\x10\x00", 5);
        ifr[23] = idx;
        break;
    case 0x8933:
        stl_le_p(ifr + 16, 10 + idx);
        break;
    }
    unlock_user(ifr, arg, RB_IFREQ_SIZE);
    *ret = 0;
    return true;
}

/* -------------------------------------------------------------- 藍牙 socket */

#define RB_AF_BLUETOOTH   31
#define RB_BTPROTO_L2CAP  0
#define RB_BTPROTO_HCI    1
#define RB_BTPROTO_SCO    2
#define RB_BTPROTO_RFCOMM 3
#define RB_BT_MAXFD       4096

typedef struct {
    uint32_t bits[RB_BT_MAXFD / 32];
} RbFdSet;

static RbFdSet hci_fds;    /* HCI 原始 socket（eventfd） */
static RbFdSet link_fds;   /* L2CAP／SCO／RFCOMM（AF_UNIX 替身） */

static bool owns(const RbFdSet *set, int fd)
{
    return fd >= 0 && fd < RB_BT_MAXFD &&
           (qatomic_read(&set->bits[fd / 32]) >> (fd % 32) & 1);
}

int rb_bt_socket(int domain, int type, int protocol)
{
    const char *on = getenv("GUEST_HCI");
    RbFdSet *set;
    int fd;

    if (domain != RB_AF_BLUETOOTH || !on || *on != '1') {
        return -1;
    }
    /* target 的 SOCK_STREAM、SOCK_SEQPACKET、SOCK_CLOEXEC、SOCK_NONBLOCK
     * 在 ARM 與主機（x86_64／arm64）相同。 */
    if (protocol == RB_BTPROTO_HCI) {
        fd = eventfd(0, (type & SOCK_CLOEXEC) ? EFD_CLOEXEC : 0);
        set = &hci_fds;
    } else if (protocol == RB_BTPROTO_L2CAP || protocol == RB_BTPROTO_SCO ||
               protocol == RB_BTPROTO_RFCOMM) {
        fd = socket(AF_UNIX,
                    ((type & 0xf) == SOCK_SEQPACKET ? SOCK_SEQPACKET : SOCK_STREAM) |
                    (type & (SOCK_CLOEXEC | SOCK_NONBLOCK)), 0);
        set = &link_fds;
    } else {
        return -1;
    }
    if (fd < 0 || fd >= RB_BT_MAXFD) {
        if (fd >= 0) {
            close(fd);
        }
        return -1;
    }
    qatomic_or(&set->bits[fd / 32], 1u << (fd % 32));
    return fd;
}

bool rb_bt_bind(int fd, abi_long *ret)
{
    struct sockaddr_un any = { .sun_family = AF_UNIX };

    if (!owns(&link_fds, fd)) {
        return false;
    }
    /* 只給 family：核心自動配一個抽象名稱，之後 listen()/accept() 照常。 */
    if (bind(fd, (struct sockaddr *)&any, sizeof(sa_family_t)) < 0 && errno != EINVAL) {
        *ret = -TARGET_EADDRINUSE;
    } else {
        *ret = 0;
    }
    return true;
}

bool rb_bt_connect(int fd, abi_long *ret)
{
    if (!owns(&link_fds, fd)) {
        return false;
    }
    /* 沒有資料通道：和對方裝置關機時的錯誤一樣。 */
    *ret = -TARGET_EHOSTDOWN;
    return true;
}

bool rb_bt_setsockopt(int fd, int level, abi_long *ret)
{
    if (!owns(&link_fds, fd) || level == TARGET_SOL_SOCKET) {
        return false;
    }
    *ret = 0;
    return true;
}

bool rb_bt_getsockopt(int fd, int level, abi_ulong optval, abi_ulong optlen,
                      abi_long *ret)
{
    uint32_t len;
    void *p;

    if (!owns(&link_fds, fd) || level == TARGET_SOL_SOCKET) {
        return false;
    }
    *ret = -TARGET_EFAULT;
    if (get_user_u32(len, optlen)) {
        return true;
    }
    len = MIN(len, 64);
    p = lock_user(VERIFY_WRITE, optval, len, 0);
    if (p) {
        memset(p, 0, len);
        unlock_user(p, optval, len);
        *ret = 0;
    }
    return true;
}

void rb_bt_close(int fd)
{
    if (owns(&hci_fds, fd)) {
        qatomic_and(&hci_fds.bits[fd / 32], ~(1u << (fd % 32)));
    }
    if (owns(&link_fds, fd)) {
        qatomic_and(&link_fds.bits[fd / 32], ~(1u << (fd % 32)));
    }
}

/* ---------------------------------------------------------------- 藍牙 HCI */

/* GUEST_BDADDR="02:11:22:33:44:55"；核心的 bdaddr_t 是反序存放。 */
static void local_bdaddr(uint8_t out[6])
{
    const char *s = getenv("GUEST_BDADDR");
    unsigned v[6] = { 0x02, 0, 0, 0, 0, 1 };
    int i;

    if (s) {
        sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]);
    }
    for (i = 0; i < 6; i++) {
        out[i] = v[5 - i];
    }
}

bool rb_hci_ioctl(int fd, int cmd, abi_long arg, abi_long *ret)
{
    int nr = cmd & 0xff;

    if (((cmd >> 8) & 0xff) != 'H' || !owns(&hci_fds, fd)) {
        return false;
    }
    *ret = 0;
    if (nr == 211) {                       /* HCIGETDEVINFO：struct hci_dev_info */
        uint8_t *di = lock_user(VERIFY_WRITE, arg, 92, 1);

        if (!di) {
            *ret = -TARGET_EFAULT;
            return true;
        }
        memset(di + 2, 0, 90);
        memcpy(di + 2, "hci0", 4);
        local_bdaddr(di + 10);
        stl_le_p(di + 16, 1 | 1 << 2);      /* HCI_UP | HCI_RUNNING */
        di[20] = 1;                         /* HCI_UART */
        stw_le_p(di + 44, 1021);            /* acl_mtu */
        stw_le_p(di + 46, 8);
        stw_le_p(di + 48, 64);              /* sco_mtu */
        stw_le_p(di + 50, 1);
        unlock_user(di, arg, 92);
    } else if (nr == 210) {                /* HCIGETDEVLIST */
        uint8_t *dl = lock_user(VERIFY_WRITE, arg, 12, 1);

        if (!dl) {
            *ret = -TARGET_EFAULT;
            return true;
        }
        stw_le_p(dl, 1);                    /* dev_num */
        stw_le_p(dl + 4, 0);                /* dev_id */
        stl_le_p(dl + 8, 0);                /* dev_opt */
        unlock_user(dl, arg, 12);
    }
    /* HCIDEVUP / HCIDEVDOWN / HCIDEVRESET 等：直接成功。 */
    return true;
}

/* ------------------------------------------------------------ 核心模組 */

/* 讀整個檔案（模組清單很小）。 */
static char *slurp(const char *path)
{
    char *text = NULL;

    return g_file_get_contents(path, &text, NULL, NULL) ? text : NULL;
}

abi_long rb_module_insert(void)
{
    const char *list = getenv("GUEST_MODULES");
    const char *name = getenv("GUEST_WIFI_MODULE");
    g_autofree char *cur = NULL;
    g_autofree char *next = NULL;
    g_autofree char *tag = NULL;

    if (!list) {
        return -TARGET_ENOSYS;
    }
    if (!name || !*name) {
        name = "bcm4329";
    }
    cur = slurp(list);
    tag = g_strdup_printf("%s ", name);
    if (cur && (g_str_has_prefix(cur, tag) || strstr(cur, tag))) {
        return -TARGET_EEXIST;
    }
    next = g_strdup_printf("%s%s 424000 0 - Live 0x00000000\n",
                           cur ? cur : "", name);
    g_file_set_contents(list, next, -1, NULL);
    return 0;
}

abi_long rb_module_delete(abi_ulong name_addr)
{
    const char *list = getenv("GUEST_MODULES");
    g_autofree char *cur = NULL;
    g_auto(GStrv) lines = NULL;
    g_autoptr(GString) keep = g_string_new("");
    bool found = false;
    char *name;
    size_t n;
    int i;

    if (!list) {
        return -TARGET_ENOSYS;
    }
    name = lock_user_string(name_addr);
    if (!name) {
        return -TARGET_EFAULT;
    }
    n = strlen(name);
    cur = slurp(list);
    lines = g_strsplit(cur ? cur : "", "\n", -1);
    for (i = 0; lines[i]; i++) {
        if (!*lines[i]) {
            continue;
        }
        if (!strncmp(lines[i], name, n) && lines[i][n] == ' ') {
            found = true;
        } else {
            g_string_append_printf(keep, "%s\n", lines[i]);
        }
    }
    unlock_user(name, name_addr, 0);
    if (!found) {
        return -TARGET_ENOENT;
    }
    g_file_set_contents(list, keep->str, keep->len, NULL);
    return 0;
}
