// SPDX-License-Identifier: GPL-2.0-or-later
//
// RetroBox 對 QEMU linux-user 的網路相關補充。
//
// 客體的 socket 就是主機的 socket，網路資料本來就直接走主機。這裡只補
// Android 2.3 的 WiFi／行動數據／藍牙需要、而非特權行程做不到的幾件事：
//
//   * insmod/rmmod WiFi 驅動：只改假的 /proc/modules；
//   * 藍牙 HCI 原始 socket 與 HCIDEVUP 等 ioctl（libbluedroid 開關藍牙用）；
//   * Bluedroid 的 HCI 傳輸節點（/dev/smd2、/dev/smd3、/dev/ttyHS0）
//     改接假 HCI 控制器，回答 stack 啟動要的指令，讓 adapter 到 ON；
//   * L2CAP／SCO／RFCOMM socket 的替身（免得耳機服務不停重試）；
//   * 路由／介面設定 ioctl 回報成功但不碰主機；
//   * 客體「沒有網路」時擋掉對外連線，讓關閉 WiFi 與行動數據真的斷網。
//
// 只有設定了對應的 GUEST_* 環境變數才生效，否則行為與原本相同。
#include "qemu/osdep.h"
#include "qemu.h"
#include "qemu/path.h"
#include "user-internals.h"

#include <netinet/in.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "rb_net.h"
#include <stdarg.h>

/* rb-hci 入誌：stderr 不進 diag，寫進 GUEST_BINDER_LOG（shim.log）。
 * HTC 1.6 bts abort 前開哪個節點，靠這行在 diag 裡現形。 */
static void rb_hci_log(const char *fmt, ...)
{
    const char *path = getenv("GUEST_BINDER_LOG");
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(stderr, "%s\n", buf);
    if (path && *path && strcmp(path, "-") != 0) {
        FILE *f = fopen(path, "a");
        if (f) { fprintf(f, "[rb-hci pid=%d] %s\n", (int)getpid(), buf); fclose(f); }
    }
}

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
static RbFdSet transport_fds; /* Bluedroid HCI 傳輸（假控制器，見 rb_bt_open） */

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
    if (owns(&transport_fds, fd)) {
        /* 只清登記：socketpair 另一端由假控制器執行緒持有，客體端
         * 關閉後它讀到 EOF 自己收尾，這裡不能替它 close。 */
        qatomic_and(&transport_fds.bits[fd / 32], ~(1u << (fd % 32)));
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

    if (owns(&transport_fds, fd)) {
        /* 假傳輸是 socketpair，不是 tty／SMD：vendor lib 開 UART 後的
         * termios、modem 線、時鐘 ioctl 一律回成功，不然它在
         * USERIAL_OPEN 就判定硬體不存在。ioctl 一併入誌：TI bts 在
         * 0xff36（改 baudrate）後 abort（diag 20261227-1657），
         * 下一場看它 abort 前最後一支 ioctl 是哪支。 */
        rb_hci_log("[rb-hci] ioctl fd=%d cmd=0x%x", fd, cmd);
        *ret = 0;
        if (cmd == 0x5401) {            /* TCGETS：kernel termios 36 位元組 */
            uint8_t *t = lock_user(VERIFY_WRITE, arg, 36, 0);

            if (!t) {
                *ret = -TARGET_EFAULT;
            } else {
                /* 不能回全零：c_cflag=0 是 B0（掛斷），bts 改
                 * baudrate 時 tcgetattr 讀到 B0 再 tcsetattr 回去
                 * 形狀不對。回 B115200|CS8|CREAD|CLOCAL 的正常
                 * UART 形狀（asm-generic termbits）。 */
                memset(t, 0, 36);
                stl_le_p(t + 8, 0x1002 | 0x30 | 0x80 | 0x800);
                unlock_user(t, arg, 36);
            }
        } else if (cmd == 0x5415 || cmd == 0x541B) { /* TIOCMGET／FIONREAD */
            if (put_user_u32(0, arg)) {
                *ret = -TARGET_EFAULT;
            }
        }
        return true;
    }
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

/* -------------------------------------------------- Bluedroid 假 HCI 傳輸 */

/*
 * 4.2 起的 Bluedroid 不走核心 HCI socket：stack 經原廠 libbt-vendor
 * 開傳輸節點直接講 HCI。Qualcomm SMD 世代（Nexus 4）是 MCT 雙通道：
 * /dev/smd3 講 command/event（APPS_RIVA_BT_CMD）、/dev/smd2 講 ACL
 * （APPS_RIVA_BT_ACL；msm_smd_tty 的 smd_configs 與後代 DTS alias
 * 皆然，Build 29 寫反、指令全被 ACL 排水執行緒丟掉），封包不帶 H4 型別
 * 位元組；UART 世代（/dev/ttyHS0）是 H4，型別位元組 0x01/0x02/0x03
 * 在前、event 以 0x04 回。客體沒有這顆晶片，節點不存在時
 * USERIAL_OPEN 直接失敗，preload 等滿 3 秒逾時，adapter 回 OFF。
 *
 * 這裡把節點改接一對 socketpair，另一端由一條只做主機 I/O 的執行緒
 * 扮演控制器：stack 啟動序列送的指令（Reset、讀版本／功能／位址／
 * buffer 大小、寫 scan enable 等）逐一回 Command Complete，讀取類
 * 帶齊 stack 會解析的回傳參數，adapter 才走得到 ON。掃描回空結果
 * （Inquiry 直接 Complete、無裝置），連線類指令回 Command
 * Disallowed——假形狀夠開關與顯示，不假裝能配對。ACL 通道只排水，
 * 沒有對端就不會有資料進來。
 */
typedef enum {
    RB_HCI_MCT_CMD,
    RB_HCI_MCT_ACL,
    RB_HCI_H4,
} RbHciMode;

typedef struct {
    int fd;
    RbHciMode mode;
    bool ti;                            /* GUEST_HCI_TI：TI BTIPS 身份 */
    uint8_t name[248];
    uint8_t cod[3];
    uint8_t scan_enable;
} RbHciConn;

static bool hci_write_all(int fd, const uint8_t *buf, int len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);

        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        buf += n;
        len -= n;
    }
    return true;
}

static bool hci_send_evt(RbHciConn *c, uint8_t code,
                         const uint8_t *params, int len)
{
    uint8_t buf[4 + 255];
    int n = 0;

    if (c->mode == RB_HCI_H4) {
        buf[n++] = 0x04;
    }
    buf[n++] = code;
    buf[n++] = len;
    rb_hci_log("[rb-hci] evt code=0x%02x len=%d", code, len);
    memcpy(buf + n, params, len);
    return hci_write_all(c->fd, buf, n + len);
}

/*
 * Command Complete 的回傳參數（status 之後的部分）。只列 stack 啟動
 * 時會解析長度／內容的讀取類指令；其餘指令回 status 加 16 位元組 0，
 * 解析端讀到的都是合法的零值，不會吃到未初始化的緩衝。
 */
static int hci_reply_params(RbHciConn *c, uint16_t opcode,
                            const uint8_t *req, int req_len, uint8_t *out)
{
    static const uint8_t features[8] = {
        0xFF, 0xFF, 0xFF, 0xFE, 0xDB, 0xFF, 0x7B, 0x87
    };

    memset(out, 0, 16);
    switch (opcode) {
    case 0x0C03: /* Reset：Command Complete 只有 status。舊 TI BTIPS
                  * （HTC 1.6 bts）收到多帶 16 位元組的回應後 abort
                  * （diag 20261227-1600：Reset 後 0x1001 再 abort，
                  * 回應 len=20 超出標準形狀），照標準只回 status。 */
        return 0;
    case 0x1001: /* Read Local Version Information（不是 BD_ADDR，
                  * 那是 0x1009）。回傳參數形狀：status 之後
                  * HCI_Version(1) HCI_Revision(2 LE) LMP_Version(1)
                  * Manufacturer(2 LE) LMP_Subversion(2 LE)，共 8。
                  * HTC 1.6 bts 是 TI BTIPS：它拿 manufacturer +
                  * LMP subversion 選 .bts 初始化腳本，回 Qualcomm
                  * (0x001D) HCI 4.0 選不到腳本就 signal 11 abort
                  * （diag 20261227-1627）。TI 形狀照 BRF6350 真機
                  * 形狀：HCI 2.1(4) rev 0、LMP 2.1(4)、
                  * manufacturer Texas Instruments (13)、
                  * LMP subversion 0x191F。 */
        if (c->ti) {
            out[0] = 4;
            out[3] = 4;
            out[4] = 13;
            out[6] = 0x1F;
            out[7] = 0x19;
        } else {
            out[0] = 6;
            out[3] = 6;
            out[4] = 0x1D;
        }
        return 8;
    case 0x1002: /* Read Local Supported Commands */
        memset(out, 0xFF, 64);
        return 64;
    case 0x1003: /* Read Local Supported Features */
        memcpy(out, features, 8);
        return 8;
    case 0x1004: /* Read Local Extended Features */
        out[0] = req_len > 0 ? req[0] : 0;
        out[1] = 1;                     /* max_page */
        if (out[0] == 0) {
            memcpy(out + 2, features, 8);
        } else {
            out[2] = 0x07;              /* SSP host／LE host／同時使用 */
        }
        return 10;
    case 0x1005: /* Read Buffer Size：ACL 1021、SCO 64 */
        out[0] = 0xFD;
        out[1] = 0x03;
        out[2] = 64;
        out[3] = 8;
        out[5] = 1;
        return 7;
    case 0x1009: /* Read BD_ADDR：status 之後 6 bytes，LSB 先行
                  * （local_bdaddr 已反序，wire 上是位址反著讀）。 */
        local_bdaddr(out);
        return 6;
    case 0x0C14: /* Read Local Name */
        memcpy(out, c->name, 248);
        return 248;
    case 0x0C15: /* Read Connection Accept Timeout */
        out[0] = 0x40;
        out[1] = 0x1F;
        return 2;
    case 0x0C19: /* Read Scan Enable */
        out[0] = c->scan_enable;
        return 1;
    case 0x0C1B: /* Read Page Timeout */
        out[1] = 0x20;
        return 2;
    case 0x0C23: /* Read Class of Device */
        memcpy(out, c->cod, 3);
        return 3;
    case 0x0C25: /* Read Voice Setting：CVSD */
        out[0] = 0x60;
        return 2;
    case 0x0C2D: /* Read Number Of Supported IAC */
        out[0] = 1;
        return 1;
    case 0x0C38: /* Read Current IAC LAP：GIAC */
        out[0] = 1;
        out[1] = 0x33;
        out[2] = 0x8B;
        out[3] = 0x9E;
        return 4;
    case 0x0C44: /* Read Inquiry Mode：extended */
        out[0] = 2;
        return 1;
    case 0x0C51: /* Read Extended Inquiry Response */
        memset(out, 0, 241);
        return 241;
    case 0x0C5C: /* Read Local OOB Data */
        memset(out, 0, 32);
        return 32;
    case 0x0C6B: /* Read LE Host Supported */
        out[0] = 1;
        out[1] = 1;
        return 2;
    case 0x2002: /* LE Read Buffer Size（postload 內部指令會解析） */
        out[0] = 0xFD;
        out[1] = 0x03;
        out[2] = 8;
        return 3;
    case 0x2003: /* LE Read Local Supported Features */
        out[0] = 0x1F;
        return 8;
    case 0x200F: /* LE Read White List Size */
        out[0] = 8;
        return 1;
    case 0x201C: /* LE Read Supported States */
        memset(out, 0xFF, 5);
        out[5] = 0x1F;
        return 8;
    case 0x080C: /* Read Link Policy Settings */
    case 0x080E: /* Read Default Link Policy Settings */
        out[0] = 0x0F;
        return 2;
    case 0x0C4A: /* Read AFH Channel Assessment Mode */
    case 0x0C5A: /* Read Simple Pairing Mode */
        out[0] = 1;
        return 1;
    case 0x0C42: /* Read Page Scan Period Mode */
    case 0x0C46: /* Read Page Scan Mode */
    case 0x0C4B: /* Read Inquiry Scan Type */
    case 0x0C4F: /* Read Page Scan Type */
    case 0x0C58: /* Read Inquiry Response TX Power */
    case 0x2007: /* LE Read Advertising Channel TX Power */
        return 1;
    default:
        /* TI .bts 初始化腳本的 vendor 指令（0xFC00-0xFFFF，如
         * Write BD_ADDR／硬體暫存器寫入）Command Complete 只有
         * status；多帶 16 bytes 零跟 Reset 多帶一樣會讓舊 BTIPS
         * 解析錯位 abort。非 TI 維持原形狀。 */
        if (c->ti && opcode >= 0xFC00) {
            return 0;
        }
        return 16;
    }
}

static bool hci_handle_cmd(RbHciConn *c, uint16_t opcode,
                           const uint8_t *req, int req_len)
{
    uint8_t params[4 + 248];
    int n;

    /* 寫入類先存起來，之後的讀取才回得出一一致的值。 */
    if (opcode == 0x0C13) {             /* Write Local Name */
        memset(c->name, 0, sizeof(c->name));
        memcpy(c->name, req, MIN(req_len, (int)sizeof(c->name)));
    } else if (opcode == 0x0C24 && req_len >= 3) { /* Write Class of Device */
        memcpy(c->cod, req, 3);
    } else if (opcode == 0x0C1A && req_len >= 1) { /* Write Scan Enable */
        c->scan_enable = req[0];
    }

    if (opcode == 0x0401) {
        /* Inquiry：Command Status 後立刻 Inquiry Complete，零裝置。
         * 掃描形狀完整（開始→結束），只是永遠找不到東西。 */
        uint8_t st[4] = { 0, 1, opcode & 0xFF, opcode >> 8 };
        uint8_t done = 0;

        return hci_send_evt(c, 0x0F, st, 4) &&
               hci_send_evt(c, 0x01, &done, 1);
    }
    if (opcode == 0x0405 || opcode == 0x0409 || opcode == 0x040A ||
        opcode == 0x0419 || opcode == 0x200D) {
        /* Create/Accept/Reject Connection、Remote Name Request、
         * LE Create Connection：沒有射頻就誠實拒絕，不假裝連上。 */
        uint8_t st[4] = { 0x0C, 1, opcode & 0xFF, opcode >> 8 };

        return hci_send_evt(c, 0x0F, st, 4);
    }
    params[0] = 1;                      /* Num_HCI_Command_Packets */
    params[1] = opcode & 0xFF;
    params[2] = opcode >> 8;
    params[3] = 0;                      /* status */
    n = hci_reply_params(c, opcode, req, req_len, params + 4);
    if (opcode == 0x1001 || opcode == 0x1009 || opcode >= 0xFC00) {
        /* 判準入誌：回應位元組逐 byte 可核（TI 身份／BD_ADDR 序）。 */
        char hex[3 * 16 + 1];
        int i, m = n < 16 ? n : 16;
        for (i = 0; i < m; i++) {
            snprintf(hex + i * 3, 4, "%02x ", params[4 + i]);
        }
        hex[m * 3] = 0;
        rb_hci_log("[rb-hci] reply opcode=0x%04x ti=%d params=%s",
                   opcode, (int)c->ti, hex);
    }
    return hci_send_evt(c, 0x0E, params, 4 + n);
}

static void *hci_thread(void *arg)
{
    RbHciConn *c = arg;
    uint8_t buf[8192];
    int have = 0;

    if (c->mode == RB_HCI_MCT_ACL) {
        /* ACL 通道只排水：沒有對端，stack 寫什麼都丟棄，
         * 不排水會在緩衝滿時把 stack 的寫入堵住。 */
        {
            ssize_t n;
            bool first = true;
            while ((n = read(c->fd, buf, sizeof(buf))) > 0) {
                if (first) {
                    rb_hci_log("[rb-hci] acl drain first %zd bytes", n);
                    first = false;
                }
            }
        }
        goto out;
    }
    for (;;) {
        int total = -1, hdr = 0;
        uint16_t opcode = 0;
        const uint8_t *req = NULL;
        int req_len = 0;

        if (c->mode == RB_HCI_MCT_CMD) {
            if (have >= 3) {
                hdr = 3;
                total = 3 + buf[2];
                opcode = buf[0] | buf[1] << 8;
                req = buf + 3;
                req_len = buf[2];
            }
        } else if (have >= 1) {         /* H4 */
            if (buf[0] == 0x01 && have >= 4) {
                hdr = 4;
                total = 4 + buf[3];
                opcode = buf[1] | buf[2] << 8;
                req = buf + 4;
                req_len = buf[3];
            } else if (buf[0] == 0x02 && have >= 5) {
                total = 5 + (buf[3] | buf[4] << 8); /* ACL：丟棄 */
            } else if (buf[0] == 0x03 && have >= 4) {
                total = 4 + buf[3];                 /* SCO：丟棄 */
            } else if (buf[0] != 0x01 && buf[0] != 0x02 && buf[0] != 0x03) {
                total = 1;                          /* 對不齊：丟一位元組重同步 */
            }
        }
        if (total > 0 && have >= total) {
            bool ok;
            if (hdr != 0) {
                /* req 位元組一併入誌：TI vendor 指令（0xfe37
                 * Start_VS_Lock、0xff36 Update_Uart_Baudrate）回應
                 * 照 TI 文件是 status-only（diag 20261227-1657 已回
                 * status-only 仍 abort），下一場要看它寫的版本/
                 * baudrate 值與 abort 前最後一支 ioctl。 */
                char hex[3 * 16 + 1];
                int i, m = req_len < 16 ? req_len : 16;
                for (i = 0; i < m; i++) {
                    snprintf(hex + i * 3, 4, "%02x ", req[i]);
                }
                hex[m * 3] = 0;
                rb_hci_log("[rb-hci] cmd opcode=0x%04x req_len=%d req=%s",
                        opcode, req_len, hex);
            }
            ok = hdr == 0 ||
                      hci_handle_cmd(c, opcode, req, req_len);

            memmove(buf, buf + total, have - total);
            have -= total;
            if (!ok) {
                break;
            }
            continue;
        }
        if (have == (int)sizeof(buf)) {
            break;                      /* 不該發生：指令上限 258 位元組 */
        }
        {
            ssize_t n = read(c->fd, buf + have, sizeof(buf) - have);

            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                break;                  /* 客體關閉傳輸（關藍牙／行程結束） */
            }
            have += n;
        }
    }
out:
    rb_hci_log("[rb-hci] thread exit mode=%d", (int)c->mode);
    close(c->fd);
    free(c);
    return NULL;
}

/* HTC 1.6 bts 的 pid：開過 TI UART 節點的行程，之後所有檔案
 * open 都入誌。切 baud（0xff36）後 bts 內部 abort、無下一支
 * opcode/ioctl（diag 20261227-1725），嫌疑是找不到 TI 初始化
 * 腳本（TIInit_*.bts）；普通檔案 open 以前不入誌，這格是盲的。
 * 只鎖這個 pid，不淹全客體。 */
static pid_t rb_bts_pid;

bool rb_bt_open(const char *path, int flags, int *ret)
{
    const char *on = getenv("GUEST_HCI");
    RbHciMode mode;
    RbHciConn *conn;
    pthread_t th;
    int sv[2];

    if (!path || !on || *on != '1') {
        return false;
    }
    if (!strcmp(path, "/dev/smd3")) {
        mode = RB_HCI_MCT_CMD;      /* APPS_RIVA_BT_CMD */
    } else if (!strcmp(path, "/dev/smd2")) {
        mode = RB_HCI_MCT_ACL;      /* APPS_RIVA_BT_ACL */
    } else if (!strcmp(path, "/dev/ttyHS0") || !strcmp(path, "/dev/ttyHS1") ||
               !strcmp(path, "/dev/ttyHS2") ||
               !strcmp(path, "/dev/ttyMSM0") || !strcmp(path, "/dev/ttyMSM1") ||
               !strcmp(path, "/dev/ttyMSM2") ||
               !strcmp(path, "/dev/ttyS0") || !strcmp(path, "/dev/ttyS1") ||
               !strcmp(path, "/dev/ttyS2") || !strcmp(path, "/dev/ttyS3") ||
               !strcmp(path, "/dev/tihci") || !strcmp(path, "/dev/btips") ||
               !strcmp(path, "/dev/s3c2410_serial0") ||
               !strcmp(path, "/dev/s3c2410_serial1")) {
        /* UART 世代的 BT 晶片節點名各廠不同：HTC Tattoo 的 TI BTIPS
         * daemon（/system/bin/bts）開的不是 ttyHS0，節點不存在就
         * abort、藍牙停在 Turning on（diag 20261227-1309）。同形狀
         * H4 假控制器一併接住。 */
        mode = RB_HCI_H4;
    } else if (getenv("GUEST_HCI_TI") && getenv("GUEST_HCI_TI")[0] == '1' &&
               (strstr(path, "TIInit_") || strstr(path, "tiinit_")) &&
               strstr(path, ".bts")) {
        /* TI 初始化腳本（diag 20261227-1834 ENOENT、-1856 stub
         * 沒觸發）：tmpfile() 在宿主 app 行程試 /data/local/tmp
         * 與 /tmp 都寫不了、靜默回 ENOENT，外觀像沒命中。改
         * memfd_create（rb_memfd 已覆蓋舊核心），進分支與每個
         * 失敗路徑都入誌。內容給合法 BTS 形狀：BTSB 32B 檔頭
         * ＋單一 REMARKS action（type=6,size=0，各 u16 小端），
         * bts 驗檔頭也過得去；不塞原廠 firmware 進公開倉。 */
        static const unsigned char bts[] = {
            'B','T','S','B',
            0,0,0,0, 0,0,0,0, 0,0,0,0,
            0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
            6,0, 0,0
        };
        int fd;
        rb_hci_log("[rb-hci] TIInit stub enter %s", path);
        fd = memfd_create("tiinit", 0);
        if (fd < 0) {
            rb_hci_log("[rb-hci] TIInit stub memfd failed errno=%d", errno);
            *ret = -TARGET_ENOENT;
            return true;
        }
        if (write(fd, bts, sizeof bts) != (ssize_t)sizeof bts ||
            lseek(fd, 0, SEEK_SET) != 0) {
            rb_hci_log("[rb-hci] TIInit stub write failed errno=%d", errno);
            close(fd);
            *ret = -TARGET_EIO;
            return true;
        }
        if (!(flags & O_CLOEXEC)) {
            fcntl(fd, F_SETFD, 0);
        }
        rb_hci_log("[rb-hci] TIInit stub %s fd=%d", path, fd);
        *ret = fd;
        return true;
    } else {
        /* HTC 1.6 bts abort 前開哪個節點 diag 看不到（20261227-1435）：
         * tty 類近失入誌，下一場直接看得出沒接住的是哪個名。 */
        if (!strncmp(path, "/dev/tty", 8) || !strncmp(path, "/dev/bt", 7) ||
            !strncmp(path, "/dev/s3c", 8))
            rb_hci_log("[rb-hci] open MISS %s flags=0x%x", path, flags);
        if (rb_bts_pid && getpid() == rb_bts_pid) {
            /* 結果一併入誌：TIInit 腳本是開到還是 ENOENT，
             * 只記路徑分不開（diag 20261227-1742）。stat 客體
             * 樹對應宿主路徑，成功帶大小、失敗帶 errno。 */
            const char *base = path_prefix();
            char host[PATH_MAX];
            struct stat st;
            /* /etc 在客體樹是 -> /system/etc 的絕對連結，宿主
             * stat(tree/etc/...) 會跟到宿主 /system/etc 落空、
             * 誤報 ENOENT（TIInit 腳本在 system/etc/firmware）。
             * 第一個候選落空時再試 tree/system + path。 */
            int stat_ok = 0;
            if (base && path[0] == '/' &&
                snprintf(host, sizeof(host), "%s%s", base, path) <
                    (int)sizeof(host) &&
                stat(host, &st) == 0) {
                stat_ok = 1;
            } else if (base && path[0] == '/' &&
                       snprintf(host, sizeof(host), "%s/system%s",
                                base, path) < (int)sizeof(host) &&
                       stat(host, &st) == 0) {
                stat_ok = 1;
            }
            if (stat_ok) {
                rb_hci_log("[rb-hci] bts file open %s flags=0x%x "
                           "stat=ok size=%lld mode=0%o", path, flags,
                           (long long)st.st_size,
                           (unsigned)(st.st_mode & 07777));
            } else {
                rb_hci_log("[rb-hci] bts file open %s flags=0x%x "
                           "stat=errno=%d", path, flags, errno);
            }
        }
        return false;
    }
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) {
        *ret = -TARGET_ENODEV;
        return true;
    }
    conn = calloc(1, sizeof(*conn));
    if (!conn) {
        close(sv[0]);
        close(sv[1]);
        *ret = -TARGET_ENODEV;
        return true;
    }
    conn->fd = sv[1];
    conn->mode = mode;
    {
        const char *ti = getenv("GUEST_HCI_TI");
        conn->ti = ti && *ti == '1';
    }
    memcpy(conn->name, "RetroBox", 9);
    conn->cod[0] = 0x0C;
    conn->cod[1] = 0x02;
    conn->cod[2] = 0x5A;
    if (pthread_create(&th, NULL, hci_thread, conn) != 0) {
        close(sv[0]);
        close(sv[1]);
        free(conn);
        *ret = -TARGET_ENODEV;
        return true;
    }
    pthread_detach(th);
    if (conn->ti && mode == RB_HCI_H4)
        rb_bts_pid = getpid();
    rb_hci_log("[rb-hci] open %s mode=%d guest_fd=%d flags=0x%x",
            path, (int)mode, sv[0], flags);
    if (flags & O_NONBLOCK) {
        fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK);
    }
    if (!(flags & O_CLOEXEC)) {
        fcntl(sv[0], F_SETFD, 0);
    }
    if (sv[0] < RB_BT_MAXFD) {
        qatomic_or(&transport_fds.bits[sv[0] / 32], 1u << (sv[0] % 32));
    }
    *ret = sv[0];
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
        /* 冪等：已載入即成功。Samsung libhardware_legacy 無
         * is_loaded 守衛，EEXIST 會被當致命錯誤、Wi-Fi 進
         * Error（diag 20261227-1949）。假驅動的期望終態
         * （模組在 /proc/modules 裡）已經成立。 */
        return 0;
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
