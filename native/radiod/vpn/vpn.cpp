// SPDX-License-Identifier: GPL-2.0-or-later
//
// 客體 VpnService 的主機端（引擎端是 engine/rb/rb_vpn.c）。
//
//   <run>/vpn/tun.sock  客體開 /dev/tun 時接到這裡。SEQPACKET：第一個訊息是
//                       TUNSETIFF，之後一個訊息就是一個 IP 封包。
//   <run>/vpn/ctl.sock  引擎的一問一答：介面與路由設定、某個目的地要不要走 VPN。
//   <run>/vpn/up        VPN 作用中才存在（引擎只在這時詢問）。
//
// 客體的 socket 就是主機的 socket，資料不會自己流進 TUN。所以要走 VPN 的連線由
// 引擎改送到這裡的本機代理埠，再用 lwIP 從 TUN 位址重新發出（反向的
// tun2socks）；VPN App 收到的就是一般的 IP 封包，回來的封包也寫回 TUN。
#include "radiod.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <deque>
#include <memory>
#include <set>

#include "lwip/init.h"
#include "lwip/ip.h"
#include "lwip/ip6.h"
#include "lwip/netif.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"
#include "lwip/udp.h"

extern "C" u32_t sys_now(void) {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<u32_t>(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

namespace rb {

namespace {

constexpr int kTunIndex = 20;             // tunN 的介面索引（引擎端相同）
constexpr uint16_t kTcpPortBase = 24000;  // 代理埠範圍（引擎只還原這一段）
constexpr uint16_t kUdpPortBase = 26000;
constexpr int kPortSpan = 2000;
constexpr size_t kMaxQueued = 1024;       // TUN 寫不進去時最多暫存的封包

std::vector<std::string> words(const std::string& s) {
    std::vector<std::string> out;
    size_t a = 0;
    while (a < s.size()) {
        size_t b = s.find(' ', a);
        if (b == std::string::npos) b = s.size();
        if (b > a) out.push_back(s.substr(a, b - a));
        a = b + 1;
    }
    return out;
}

/** 解析位址；::ffff:a.b.c.d 當成 IPv4。 */
bool parseAddr(const std::string& s, ip_addr_t* out) {
    if (!ipaddr_aton(s.c_str(), out)) return false;
    if (IP_IS_V6(out) && ip6_addr_isipv4mappedipv6(ip_2_ip6(out))) {
        ip4_addr_t a4;
        unmap_ipv4_mapped_ipv6(&a4, ip_2_ip6(out));
        ip_addr_copy_from_ip4(*out, a4);
    }
    return true;
}

bool match4(uint32_t a, uint32_t net, int len) { return len == 0 || ((a ^ net) >> (32 - len)) == 0; }

bool match6(const uint8_t* a, const uint8_t* net, int len) {
    for (int i = 0; i < len / 8; i++)
        if (a[i] != net[i]) return false;
    return len % 8 == 0 || ((a[len / 8] ^ net[len / 8]) & (0xff << (8 - len % 8))) == 0;
}

bool unixListen(const std::string& path, int type, int& fd) {
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    if (path.size() >= sizeof sa.sun_path) return false;
    strcpy(sa.sun_path, path.c_str());
    unlink(path.c_str());
    fd = socket(AF_UNIX, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    return fd >= 0 && bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0 && listen(fd, 128) == 0;
}

void resetClose(int fd) {
    linger lg{1, 0};
    setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof lg);
    close(fd);
}

}  // namespace

struct Vpn::Impl {
    struct Iface {
        Impl* impl = nullptr;
        std::string name;
        int index = 0;
        int fd = -1;
        bool pi = false;  // 沒有 IFF_NO_PI：每個封包前有 4 位元組標頭
        uint16_t flags = IFF_POINTOPOINT | IFF_NOARP | IFF_MULTICAST;
        int mtu = 1500;
        uint32_t addr = 0, mask = 0;  // 主機位元組序
        bool has6 = false;
        std::array<uint8_t, 16> addr6{};
        int prefix6 = 128;
        std::vector<std::pair<uint32_t, int>> routes;
        std::vector<std::pair<std::array<uint8_t, 16>, int>> routes6;
        netif nif{};
        std::deque<std::vector<uint8_t>> outq;
        uint64_t serial = 0;
        uint64_t txPackets = 0, rxPackets = 0;
    };

    /** 一個目的地一個本機代理埠。 */
    struct Proxy {
        int fd = -1;
        bool tcp = true;
        uint16_t port = 0;
        ip_addr_t dst{};
        uint16_t dport = 0;
        int flows = 0;
        u32_t last = 0;
        std::string key;
    };

    struct TcpFlow {
        Impl* impl = nullptr;
        uint64_t id = 0;
        int fd = -1;
        tcp_pcb* pcb = nullptr;
        uint16_t port = 0;  // 代理埠
        Iface* iface = nullptr;
        bool connected = false;
        std::vector<uint8_t> up;    // 本機讀到、lwIP 暫時收不下的資料
        std::deque<uint8_t> down;   // TUN 收到、本機暫時寫不進去的資料
        bool localEof = false;      // 本機端送完了
        bool upClosed = false;      // 已向遠端送 FIN
        bool downFin = false;       // 遠端送完了
        bool downClosed = false;    // 已 shutdown(fd, SHUT_WR)
        bool doomed = false;
    };

    struct UdpFlow {
        Impl* impl = nullptr;
        uint16_t port = 0;  // 代理埠
        udp_pcb* pcb = nullptr;
        Iface* iface = nullptr;
        sockaddr_in client{};
        u32_t last = 0;
        u32_t ttl = 120000;
    };

    Radio& r;
    std::string dir;
    int tunListen = -1;
    int ctlListen = -1;
    int uevent = -1;  // 客體 netd 的核心事件 socket 另一端
    int ueventSeq = 0;
    std::set<int> pendingTun;  // 尚未 TUNSETIFF 的連線
    std::map<std::string, std::unique_ptr<Iface>> ifaces;
    // netd fwmark exempt 的主機清單（RTM_NEWRULE table main 帶 dst）：
    // 命中就直連，不進 VPN（4.4 起的 interface fwmark exempt）。
    std::vector<std::pair<ip_addr_t, int>> exemptions;
    std::map<std::string, uint16_t> byDst;
    std::map<uint16_t, std::unique_ptr<Proxy>> proxies;
    std::map<uint64_t, std::unique_ptr<TcpFlow>> tcpFlows;
    std::map<std::pair<uint16_t, uint16_t>, std::unique_ptr<UdpFlow>> udpFlows;
    uint64_t nextId = 1;
    int nextTcp = 0, nextUdp = 0;
    int tickTimer = 0;
    int houseTimer = 0;
    bool wasUp = false;
    std::vector<uint8_t> buf = std::vector<uint8_t>(65536 + 16);

    explicit Impl(Radio& radio) : r(radio) {}

    // ------------------------------------------------------------ 啟動

    bool start() {
        lwip_init();
        dir = r.cfg.run + "/vpn";
        mkdir(dir.c_str(), 0700);
        unlink((dir + "/up").c_str());
        if (!unixListen(dir + "/tun.sock", SOCK_SEQPACKET, tunListen) ||
            !unixListen(dir + "/ctl.sock", SOCK_SEQPACKET, ctlListen)) {
            logf("VPN：無法建立 socket：%s", strerror(errno));
            return false;
        }
        // stat()／access() 看得到裝置節點；open() 由引擎攔下改接 tun.sock。
        std::string dev = r.cfg.tree + "/dev";
        mkdir((dev + "/net").c_str(), 0755);
        for (const std::string& node : {dev + "/tun", dev + "/net/tun"}) {
            int fd = open(node.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
            if (fd >= 0) close(fd);
        }
        r.loop.watch(tunListen, POLLIN, [this](short) { acceptTun(); });
        r.loop.watch(ctlListen, POLLIN, [this](short) { acceptCtl(); });
        return true;
    }

    // ------------------------------------------------------- 計時器

    void armTimers() {
        if (!tickTimer) tickTimer = r.loop.after(100, [this] { tick(); });
        if (!houseTimer) houseTimer = r.loop.after(5000, [this] { housekeeping(); });
    }

    void tick() {
        tickTimer = 0;
        sys_check_timeouts();
        if (!ifaces.empty() || !tcpFlows.empty()) tickTimer = r.loop.after(100, [this] { tick(); });
    }

    void housekeeping() {
        houseTimer = 0;
        u32_t now = sys_now();
        for (auto it = udpFlows.begin(); it != udpFlows.end();) {
            UdpFlow* f = it->second.get();
            if (now - f->last > f->ttl) {
                closeUdp(f);
                it = udpFlows.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = proxies.begin(); it != proxies.end();) {
            Proxy* p = it->second.get();
            if (p->flows == 0 && now - p->last > 600000) {
                closeProxy(p);
                it = proxies.erase(it);
            } else {
                ++it;
            }
        }
        if (!ifaces.empty() || !udpFlows.empty() || !proxies.empty())
            houseTimer = r.loop.after(5000, [this] { housekeeping(); });
    }

    // ------------------------------------------------------- TUN 連線

    void acceptTun() {
        int fd = accept4(tunListen, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) return;
        pendingTun.insert(fd);
        r.loop.watch(fd, POLLIN, [this, fd](short) { pendingData(fd); });
    }

    /** TUNSETIFF 之前的訊息："IF <名稱或 -> <旗標>"。 */
    void pendingData(int fd) {
        char msg[128];
        ssize_t n = recv(fd, msg, sizeof msg - 1, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        r.loop.unwatch(fd);
        pendingTun.erase(fd);
        if (n <= 0) {
            close(fd);
            return;
        }
        auto w = words(std::string(msg, n));
        if (w.size() < 3 || w[0] != "IF") {
            close(fd);
            return;
        }
        uint16_t flags = static_cast<uint16_t>(strtoul(w[2].c_str(), nullptr, 0));
        std::string name = w[1];
        bool numbered = name.size() > 3 && name.rfind("tun", 0) == 0 &&
                        name.find_first_not_of("0123456789", 3) == std::string::npos;
        if (!numbered || ifaces.count(name)) {
            for (int i = 0;; i++) {
                name = "tun" + std::to_string(i);
                if (!ifaces.count(name)) break;
            }
        }
        auto iface = std::make_unique<Iface>();
        Iface* i = iface.get();
        i->impl = this;
        i->name = name;
        i->index = kTunIndex + atoi(name.c_str() + 3);
        i->fd = fd;
        i->pi = !(flags & 0x1000 /* IFF_NO_PI */);
        i->serial = nextId++;
        ip4_addr_t none;
        ip4_addr_set_zero(&none);
        netif_add(&i->nif, &none, &none, &none, i, &Impl::netifInit, ip_input);
        netif_set_up(&i->nif);
        netif_set_link_up(&i->nif);
        ifaces[name] = std::move(iface);
        sysNodes(*i);
        int big = 4 * 1024 * 1024;
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
        if (send(fd, name.data(), name.size(), MSG_NOSIGNAL) < 0) logf("VPN：回覆失敗");
        r.loop.watch(fd, POLLIN, [this, name](short re) { tunEvent(name, re); });
        logf("VPN：建立介面 %s", name.c_str());
        armTimers();
    }

    /** /sys/class/net/tunN：客體列舉網路介面時看得到 VPN 介面。 */
    void sysNodes(const Iface& i) {
        std::string node = r.cfg.tree + "/sys/class/net/" + i.name;
        mkdir((r.cfg.tree + "/sys/class/net").c_str(), 0755);
        mkdir(node.c_str(), 0755);
        auto put = [&](const char* name, const std::string& value) {
            int fd = open((node + name).c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (fd < 0) return;
            if (write(fd, value.data(), value.size()) < 0) debugf("VPN：寫入 %s 失敗", name);
            close(fd);
        };
        char flags[16];
        snprintf(flags, sizeof flags, "0x%x\n", i.flags);
        put("/ifindex", std::to_string(i.index) + "\n");
        put("/type", "65534\n");
        put("/flags", flags);
        put("/mtu", std::to_string(i.mtu) + "\n");
        put("/address", "\n");
        put("/operstate", "unknown\n");
    }

    static err_t netifInit(netif* nif) {
        nif->name[0] = 't';
        nif->name[1] = 'n';
        nif->mtu = 1500;
#if LWIP_IPV6
        nif->mtu6 = 1500;
        nif->output_ip6 = [](netif* n, pbuf* p, const ip6_addr_t*) { return output(n, p); };
#endif
        nif->output = [](netif* n, pbuf* p, const ip4_addr_t*) { return output(n, p); };
        return ERR_OK;
    }

    static err_t output(netif* nif, pbuf* p) {
        Iface* i = static_cast<Iface*>(nif->state);
        std::vector<uint8_t> pkt(p->tot_len + (i->pi ? 4 : 0));
        size_t off = 0;
        if (i->pi) {
            uint8_t first = 0;
            pbuf_copy_partial(p, &first, 1, 0);
            uint16_t proto = (first >> 4) == 6 ? 0x86dd : 0x0800;
            pkt[0] = pkt[1] = 0;
            pkt[2] = proto >> 8;
            pkt[3] = proto & 0xff;
            off = 4;
        }
        pbuf_copy_partial(p, pkt.data() + off, p->tot_len, 0);
        i->impl->sendPacket(i, std::move(pkt));
        return ERR_OK;
    }

    void sendPacket(Iface* i, std::vector<uint8_t> pkt) {
        if (i->outq.empty()) {
            ssize_t n = send(i->fd, pkt.data(), pkt.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n >= 0) {
                i->txPackets++;
                return;
            }
            if (errno != EAGAIN && errno != ENOBUFS) return;  // 另一端已關，讀取端會處理
            r.loop.setEvents(i->fd, POLLIN | POLLOUT);
        }
        if (i->outq.size() < kMaxQueued) i->outq.push_back(std::move(pkt));
    }

    void tunEvent(const std::string& name, short re) {
        auto it = ifaces.find(name);
        if (it == ifaces.end()) return;
        Iface* i = it->second.get();
        if (re & POLLOUT) {
            while (!i->outq.empty()) {
                auto& pkt = i->outq.front();
                if (send(i->fd, pkt.data(), pkt.size(), MSG_DONTWAIT | MSG_NOSIGNAL) < 0) break;
                i->txPackets++;
                i->outq.pop_front();
            }
            if (i->outq.empty()) r.loop.setEvents(i->fd, POLLIN);
        }
        if (!(re & (POLLIN | POLLHUP | POLLERR))) return;
        for (int k = 0; k < 256; k++) {
            ssize_t n = recv(i->fd, buf.data(), buf.size(), MSG_DONTWAIT);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
            if (n <= 0) {
                removeIface(name);
                return;
            }
            size_t off = i->pi ? 4 : 0;
            if (static_cast<size_t>(n) <= off) continue;
            i->rxPackets++;
            pbuf* p = pbuf_alloc(PBUF_RAW, n - off, PBUF_RAM);
            if (!p) continue;
            pbuf_take(p, buf.data() + off, n - off);
            if (i->nif.input(p, &i->nif) != ERR_OK) pbuf_free(p);
        }
    }

    void removeIface(const std::string& name) {
        auto it = ifaces.find(name);
        if (it == ifaces.end()) return;
        Iface* i = it->second.get();
        logf("VPN：移除介面 %s（送出 %llu、收到 %llu 個封包）", name.c_str(),
             static_cast<unsigned long long>(i->txPackets), static_cast<unsigned long long>(i->rxPackets));
        dropFlows(i);
        r.loop.unwatch(i->fd);
        close(i->fd);
        netif_remove(&i->nif);
        std::string node = r.cfg.tree + "/sys/class/net/" + name;
        for (const char* f : {"/ifindex", "/type", "/flags", "/mtu", "/address", "/operstate"})
            unlink((node + f).c_str());
        rmdir(node.c_str());
        ifaces.erase(it);
        notifyRemoved(name);
        updateUp();
    }

    /** 讓客體 netd 回報「介面已移除」，框架才會收掉 VPN 狀態。 */
    void notifyRemoved(const std::string& name) {
        if (uevent < 0) return;
        std::string path = "/devices/virtual/net/" + name;
        std::string msg = "remove@" + path;
        msg.push_back('\0');
        for (const std::string& kv : {std::string("ACTION=remove"), "DEVPATH=" + path,
                                      std::string("SUBSYSTEM=net"), "INTERFACE=" + name,
                                      "SEQNUM=" + std::to_string(++ueventSeq)}) {
            msg += kv;
            msg.push_back('\0');
        }
        if (send(uevent, msg.data(), msg.size(), MSG_DONTWAIT | MSG_NOSIGNAL) < 0)
            debugf("VPN：netd 事件送不出：%s", strerror(errno));
    }

    // ------------------------------------------------------- 路由判斷

    Iface* active() {
        Iface* best = nullptr;
        for (auto& [name, i] : ifaces)
            if ((i->flags & IFF_UP) && (i->addr || i->has6) && (!best || i->serial > best->serial)) best = i.get();
        return best;
    }

    void updateUp() {
        Iface* i = active();
        bool up = i != nullptr;
        std::string path = dir + "/up";
        if (up) {
            int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
            if (fd >= 0) close(fd);
        } else {
            unlink(path.c_str());
        }
        if (up != wasUp) logf("VPN %s", up ? ("啟用：" + i->name).c_str() : "停用");
        wasUp = up;
    }

    static bool routed4(const Iface* i, uint32_t a) {
        for (auto& [net, len] : i->routes)
            if (match4(a, net, len)) return true;
        return i->addr && i->mask && ((a ^ i->addr) & i->mask) == 0;
    }

    static bool routed6(const Iface* i, const uint8_t* a) {
        for (auto& [net, len] : i->routes6)
            if (match6(a, net.data(), len)) return true;
        return i->has6 && i->prefix6 < 128 && match6(a, i->addr6.data(), i->prefix6);
    }

    /** IPv4 全部走 VPN（0/0，或 OpenVPN 常用的 0/1 + 128/1）。 */
    static bool fullTunnel(const Iface* i) {
        bool low = false, high = false;
        for (auto& [net, len] : i->routes) {
            if (len == 0) return true;
            if (len == 1) ((net >> 31) ? high : low) = true;
        }
        return low && high;
    }

    /** "direct"｜"unreach"｜"port N" */
    std::string via(bool isTcp, const ip_addr_t& dst, uint16_t port) {
        Iface* i = active();
        if (!i) return "direct";
        // fwmark exempt：主機自己宣告直連，優先於 VPN 路由。
        for (const auto& [ea, el] : exemptions) {
            if (IP_IS_V4(&dst) && IP_IS_V4(&ea)) {
                uint32_t da = lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(&dst)));
                uint32_t na = lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(&ea)));
                if (match4(da, na, el)) return "direct";
            } else if (IP_IS_V6(&dst) && IP_IS_V6(&ea)) {
                if (match6(reinterpret_cast<const uint8_t*>(ip_2_ip6(&dst)->addr),
                           reinterpret_cast<const uint8_t*>(ip_2_ip6(&ea)->addr), el))
                    return "direct";
            }
        }
        if (IP_IS_V4(&dst)) {
            uint32_t a = lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(&dst)));
            if ((a >> 24) == 127 || a == 0 || (a >> 28) >= 0xe) return "direct";  // 本機、群播、廣播
            if ((a & 0xffffff00u) == 0x0a000200u) return "direct";                  // 虛擬區網 10.0.2.0/24
            if (a == i->addr || !routed4(i, a)) return "direct";
        } else {
            const ip6_addr_t* a6 = ip_2_ip6(&dst);
            if (ip6_addr_isloopback(a6) || ip6_addr_isany(a6) || ip6_addr_ismulticast(a6) ||
                ip6_addr_islinklocal(a6))
                return "direct";
            if (!routed6(i, reinterpret_cast<const uint8_t*>(a6->addr)))
                return fullTunnel(i) ? "unreach" : "direct";
        }
        Proxy* p = proxyFor(isTcp, dst, port);
        return p ? "port " + std::to_string(p->port) : "unreach";
    }

    // ------------------------------------------------------- 代理埠

    Proxy* proxyFor(bool isTcp, const ip_addr_t& dst, uint16_t dport) {
        std::string key = (isTcp ? "t " : "u ") + std::string(ipaddr_ntoa(&dst)) + " " + std::to_string(dport);
        u32_t now = sys_now();
        auto it = byDst.find(key);
        if (it != byDst.end()) {
            Proxy* p = proxies.at(it->second).get();
            p->last = now;
            return p;
        }
        if (proxies.size() > 1500) {
            for (auto q = proxies.begin(); q != proxies.end();) {
                if (q->second->flows == 0 && now - q->second->last > 30000) {
                    closeProxy(q->second.get());
                    q = proxies.erase(q);
                } else {
                    ++q;
                }
            }
        }
        int& next = isTcp ? nextTcp : nextUdp;
        uint16_t base = isTcp ? kTcpPortBase : kUdpPortBase;
        for (int tries = 0; tries < kPortSpan; tries++) {
            uint16_t port = base + (next++ % kPortSpan);
            if (proxies.count(port)) continue;
            int fd = socket(AF_INET, (isTcp ? SOCK_STREAM : SOCK_DGRAM) | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (fd < 0) return nullptr;
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            sa.sin_port = htons(port);
            if (bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || (isTcp && listen(fd, 64) != 0)) {
                close(fd);
                continue;
            }
            auto p = std::make_unique<Proxy>();
            p->fd = fd;
            p->tcp = isTcp;
            p->port = port;
            p->dst = dst;
            p->dport = dport;
            p->last = now;
            p->key = key;
            Proxy* out = p.get();
            proxies[port] = std::move(p);
            byDst[key] = port;
            if (isTcp) r.loop.watch(fd, POLLIN, [this, port](short) { acceptTcp(port); });
            else r.loop.watch(fd, POLLIN, [this, port](short) { udpLocal(port); });
            debugf("VPN：代理埠 %d → %s", port, key.c_str());
            armTimers();
            return out;
        }
        logf("VPN：沒有可用的代理埠");
        return nullptr;
    }

    void closeProxy(Proxy* p) {
        r.loop.unwatch(p->fd);
        close(p->fd);
        byDst.erase(p->key);
    }

    // ------------------------------------------------------- TCP

    void acceptTcp(uint16_t port) {
        auto it = proxies.find(port);
        if (it == proxies.end()) return;
        Proxy* p = it->second.get();
        int fd = accept4(p->fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) return;
        Iface* i = active();
        tcp_pcb* pcb = i ? tcp_new_ip_type(IP_GET_TYPE(&p->dst)) : nullptr;
        ip_addr_t local;
        if (!pcb || !localAddr(i, p->dst, &local)) {
            if (pcb) tcp_close(pcb);
            resetClose(fd);
            return;
        }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        auto flow = std::make_unique<TcpFlow>();
        TcpFlow* f = flow.get();
        f->impl = this;
        f->id = nextId++;
        f->fd = fd;
        f->pcb = pcb;
        f->port = port;
        f->iface = i;
        tcp_bind_netif(pcb, &i->nif);
        tcp_arg(pcb, f);
        tcp_recv(pcb, &Impl::onRecv);
        tcp_sent(pcb, &Impl::onSent);
        tcp_err(pcb, &Impl::onErr);
        tcp_poll(pcb, &Impl::onPoll, 4);
        tcp_nagle_disable(pcb);
        ip_set_option(pcb, SOF_KEEPALIVE);
        p->flows++;
        p->last = sys_now();
        tcpFlows[f->id] = std::move(flow);
        if (tcp_bind(pcb, &local, 0) != ERR_OK || tcp_connect(pcb, &p->dst, p->dport, &Impl::onConnected) != ERR_OK) {
            doom(f, true);
            return;
        }
        debugf("VPN：TCP %s", p->key.c_str() + 2);
        armTimers();
    }

    static bool localAddr(const Iface* i, const ip_addr_t& dst, ip_addr_t* out) {
        if (IP_IS_V4(&dst)) {
            if (!i->addr) return false;
            ip_addr_set_ip4_u32_val(*out, lwip_htonl(i->addr));
        } else {
            if (!i->has6) return false;
            IP_SET_TYPE_VAL(*out, IPADDR_TYPE_V6);
            memcpy(ip_2_ip6(out)->addr, i->addr6.data(), 16);
            ip6_addr_clear_zone(ip_2_ip6(out));
        }
        return true;
    }

    static err_t onConnected(void* arg, tcp_pcb*, err_t) {
        auto* f = static_cast<TcpFlow*>(arg);
        f->connected = true;
        f->impl->settle(f);
        return ERR_OK;
    }

    static err_t onRecv(void* arg, tcp_pcb* pcb, pbuf* p, err_t) {
        auto* f = static_cast<TcpFlow*>(arg);
        if (!p) {
            f->downFin = true;
        } else {
            size_t at = f->down.size();
            f->down.resize(at + p->tot_len);
            std::vector<uint8_t> tmp(p->tot_len);
            pbuf_copy_partial(p, tmp.data(), p->tot_len, 0);
            std::copy(tmp.begin(), tmp.end(), f->down.begin() + at);
            pbuf_free(p);
        }
        (void)pcb;
        f->impl->flushDown(f);
        f->impl->settle(f);
        return ERR_OK;
    }

    static err_t onSent(void* arg, tcp_pcb*, u16_t) {
        auto* f = static_cast<TcpFlow*>(arg);
        f->impl->pushUp(f);
        f->impl->settle(f);
        return ERR_OK;
    }

    static err_t onPoll(void* arg, tcp_pcb*) {
        auto* f = static_cast<TcpFlow*>(arg);
        if (!f) return ERR_OK;
        f->impl->pushUp(f);
        f->impl->settle(f);
        return ERR_OK;
    }

    static void onErr(void* arg, err_t err) {
        auto* f = static_cast<TcpFlow*>(arg);
        if (!f) return;
        f->pcb = nullptr;  // lwIP 已經釋放
        if (err == ERR_CLSD) {
            f->downFin = true;
            f->impl->settle(f);
        } else {
            debugf("VPN：TCP 中斷（%d）", err);
            f->impl->doom(f, true);
        }
    }

    void pushUp(TcpFlow* f) {
        if (!f->pcb || !f->connected || f->doomed) return;
        while (!f->up.empty()) {
            size_t n = std::min<size_t>({f->up.size(), tcp_sndbuf(f->pcb), 0xffff});
            if (!n || tcp_write(f->pcb, f->up.data(), n, TCP_WRITE_FLAG_COPY) != ERR_OK) break;
            f->up.erase(f->up.begin(), f->up.begin() + n);
        }
        if (f->up.empty() && f->localEof && !f->upClosed && tcp_shutdown(f->pcb, 0, 1) == ERR_OK)
            f->upClosed = true;
        tcp_output(f->pcb);
    }

    void flushDown(TcpFlow* f) {
        if (f->doomed) return;
        while (!f->down.empty()) {
            uint8_t chunk[16384];
            size_t n = std::min(f->down.size(), sizeof chunk);
            std::copy_n(f->down.begin(), n, chunk);
            ssize_t w = send(f->fd, chunk, n, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (w < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN) return;
                doom(f, true);
                return;
            }
            f->down.erase(f->down.begin(), f->down.begin() + w);
            if (f->pcb) {
                size_t left = w;
                while (left) {
                    u16_t step = static_cast<u16_t>(std::min<size_t>(left, 0xffff));
                    tcp_recved(f->pcb, step);
                    left -= step;
                }
            }
        }
    }

    void tcpLocal(uint64_t id, short re) {
        auto it = tcpFlows.find(id);
        if (it == tcpFlows.end()) return;
        TcpFlow* f = it->second.get();
        if (re & (POLLERR | POLLNVAL)) {
            doom(f, true);
            return;
        }
        if (re & POLLOUT) flushDown(f);
        if ((re & (POLLIN | POLLHUP)) && f->connected && !f->localEof && f->up.empty() && f->pcb && !f->doomed) {
            size_t budget = 256 * 1024;
            while (budget) {
                size_t room = std::min<size_t>({tcp_sndbuf(f->pcb), buf.size(), budget, 0xffff});
                if (!room || tcp_sndqueuelen(f->pcb) > TCP_SND_QUEUELEN - 16) break;
                ssize_t n = recv(f->fd, buf.data(), room, MSG_DONTWAIT);
                if (n > 0) {
                    budget -= n;
                    if (tcp_write(f->pcb, buf.data(), n, TCP_WRITE_FLAG_COPY) != ERR_OK) {
                        f->up.assign(buf.begin(), buf.begin() + n);
                        break;
                    }
                    continue;
                }
                if (n == 0) f->localEof = true;
                else if (errno == EINTR) continue;
                else if (errno != EAGAIN) {
                    doom(f, true);
                    return;
                }
                break;
            }
            pushUp(f);
        }
        settle(f);
    }

    /** 依目前狀態決定要不要收尾、以及要監看哪些事件。 */
    void settle(TcpFlow* f) {
        if (f->doomed) return;
        if (f->pcb && f->upClosed && f->downFin) {
            // 兩個方向在 TCP 上都結束了：先放掉 pcb，免得 TIME_WAIT 被回收後懸空。
            detach(f->pcb);
            if (tcp_close(f->pcb) != ERR_OK) logf("VPN：tcp_close 失敗");
            f->pcb = nullptr;
        }
        if (f->downFin && f->down.empty() && !f->downClosed) {
            shutdown(f->fd, SHUT_WR);
            f->downClosed = true;
        }
        if (!f->pcb) {
            // lwIP 端已經結束：只剩把收到的資料交給本機。
            if (!f->downFin) return doom(f, true);
            if (f->down.empty()) return doom(f, false);
        }
        short ev = 0;
        if (f->connected && !f->localEof && f->up.empty() && f->pcb && tcp_sndbuf(f->pcb) > 0 &&
            tcp_sndqueuelen(f->pcb) <= TCP_SND_QUEUELEN - 16)
            ev |= POLLIN;
        if (!f->down.empty()) ev |= POLLOUT;
        if (ev) {
            uint64_t id = f->id;
            r.loop.watch(f->fd, ev, [this, id](short re) { tcpLocal(id, re); });
        } else {
            r.loop.unwatch(f->fd);
        }
    }

    static void detach(tcp_pcb* pcb) {
        tcp_arg(pcb, nullptr);
        tcp_recv(pcb, nullptr);
        tcp_sent(pcb, nullptr);
        tcp_err(pcb, nullptr);
        tcp_poll(pcb, nullptr, 0);
    }

    /** 排定在事件迴圈裡銷毀（回呼中不能直接刪）。 */
    void doom(TcpFlow* f, bool reset) {
        if (f->doomed) return;
        f->doomed = true;
        r.loop.unwatch(f->fd);
        uint64_t id = f->id;
        r.loop.after(0, [this, id, reset] { destroyTcp(id, reset); });
    }

    void destroyTcp(uint64_t id, bool reset) {
        auto it = tcpFlows.find(id);
        if (it == tcpFlows.end()) return;
        TcpFlow* f = it->second.get();
        if (f->pcb) {
            detach(f->pcb);
            if (reset || tcp_close(f->pcb) != ERR_OK) tcp_abort(f->pcb);
            f->pcb = nullptr;
        }
        r.loop.unwatch(f->fd);
        if (reset) resetClose(f->fd);
        else close(f->fd);
        auto p = proxies.find(f->port);
        if (p != proxies.end()) {
            p->second->flows--;
            p->second->last = sys_now();
        }
        tcpFlows.erase(it);
    }

    // ------------------------------------------------------- UDP

    void udpLocal(uint16_t port) {
        auto it = proxies.find(port);
        if (it == proxies.end()) return;
        Proxy* p = it->second.get();
        for (int k = 0; k < 64; k++) {
            sockaddr_in from{};
            socklen_t len = sizeof from;
            ssize_t n = recvfrom(p->fd, buf.data(), buf.size(), MSG_DONTWAIT,
                                 reinterpret_cast<sockaddr*>(&from), &len);
            if (n < 0) return;
            auto key = std::make_pair(port, ntohs(from.sin_port));
            auto f = udpFlows.find(key);
            if (f == udpFlows.end()) {
                UdpFlow* nf = openUdp(p, from);
                if (!nf) continue;
                f = udpFlows.find(key);
            }
            UdpFlow* flow = f->second.get();
            flow->last = sys_now();
            pbuf* pb = pbuf_alloc(PBUF_TRANSPORT, n, PBUF_RAM);
            if (!pb) continue;
            pbuf_take(pb, buf.data(), n);
            err_t e = udp_send(flow->pcb, pb);
            if (e != ERR_OK) debugf("VPN：UDP 送出失敗（%d）", e);
            pbuf_free(pb);
        }
    }

    UdpFlow* openUdp(Proxy* p, const sockaddr_in& client) {
        Iface* i = active();
        ip_addr_t local;
        if (!i || !localAddr(i, p->dst, &local)) return nullptr;
        udp_pcb* pcb = udp_new_ip_type(IP_GET_TYPE(&p->dst));
        if (!pcb) return nullptr;
        auto flow = std::make_unique<UdpFlow>();
        UdpFlow* f = flow.get();
        f->impl = this;
        f->port = p->port;
        f->pcb = pcb;
        f->iface = i;
        f->client = client;
        f->ttl = p->dport == 53 ? 30000 : 120000;
        udp_bind_netif(pcb, &i->nif);
        if (udp_bind(pcb, &local, 0) != ERR_OK || udp_connect(pcb, &p->dst, p->dport) != ERR_OK) {
            udp_remove(pcb);
            return nullptr;
        }
        udp_recv(pcb, &Impl::onDatagram, f);
        p->flows++;
        udpFlows[std::make_pair(p->port, ntohs(client.sin_port))] = std::move(flow);
        debugf("VPN：UDP %s", p->key.c_str() + 2);
        return f;
    }

    static void onDatagram(void* arg, udp_pcb*, pbuf* p, const ip_addr_t*, u16_t) {
        auto* f = static_cast<UdpFlow*>(arg);
        std::vector<uint8_t> data(p->tot_len);
        pbuf_copy_partial(p, data.data(), p->tot_len, 0);
        pbuf_free(p);
        auto it = f->impl->proxies.find(f->port);
        if (it == f->impl->proxies.end()) return;
        f->last = sys_now();
        sendto(it->second->fd, data.data(), data.size(), MSG_DONTWAIT,
               reinterpret_cast<const sockaddr*>(&f->client), sizeof f->client);
    }

    void closeUdp(UdpFlow* f) {
        udp_remove(f->pcb);
        auto p = proxies.find(f->port);
        if (p != proxies.end()) p->second->flows--;
    }

    void dropFlows(Iface* i) {
        std::vector<uint64_t> ids;
        for (auto& [id, f] : tcpFlows)
            if (f->iface == i) ids.push_back(id);
        for (uint64_t id : ids) destroyTcp(id, true);
        for (auto it = udpFlows.begin(); it != udpFlows.end();) {
            if (it->second->iface == i) {
                closeUdp(it->second.get());
                it = udpFlows.erase(it);
            } else {
                ++it;
            }
        }
    }

    // ------------------------------------------------------- 控制 socket

    void acceptCtl() {
        int fd = accept4(ctlListen, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) return;
        if (!ctlRequest(fd)) r.loop.watch(fd, POLLIN, [this, fd](short) {
            if (ctlRequest(fd)) return;
            r.loop.unwatch(fd);
            close(fd);
        });
    }

    /** 回傳 true 表示處理完並已關閉 fd；false 表示資料還沒到。 */
    bool ctlRequest(int fd) {
        char msg[256];
        iovec iov{msg, sizeof msg - 1};
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
        msghdr mh{};
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        mh.msg_control = control;
        mh.msg_controllen = sizeof control;
        ssize_t n = recvmsg(fd, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (n < 0 && errno == EAGAIN) return false;
        int passed = -1;
        cmsghdr* c = n >= 0 ? CMSG_FIRSTHDR(&mh) : nullptr;  // 引擎最多附一個 fd
        if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) memcpy(&passed, CMSG_DATA(c), sizeof passed);
        if (n > 0) {
            std::string reply = command(std::string(msg, n), passed);
            if (send(fd, reply.data(), reply.size(), MSG_DONTWAIT | MSG_NOSIGNAL) < 0)
                debugf("VPN：控制回覆失敗：%s", strerror(errno));
        }
        if (passed >= 0 && passed != uevent) close(passed);
        r.loop.unwatch(fd);
        close(fd);
        return true;
    }

    std::string command(const std::string& line, int passed) {
        auto w = words(line);
        if (w.empty()) return "err";
        const std::string& op = w[0];
        if (op == "via" && w.size() >= 4) {
            ip_addr_t dst;
            if (!parseAddr(w[2], &dst)) return "direct";
            return via(w[1] == "t", dst, static_cast<uint16_t>(atoi(w[3].c_str())));
        }
        if (op == "who" && w.size() >= 2) {
            auto it = proxies.find(static_cast<uint16_t>(atoi(w[1].c_str())));
            if (it == proxies.end()) return "none";
            return std::string(ipaddr_ntoa(&it->second->dst)) + " " + std::to_string(it->second->dport);
        }
        if (op == "uevent" && passed >= 0) {
            if (uevent >= 0) close(uevent);
            uevent = passed;
            debugf("VPN：已接上客體 netd 的事件 socket");
            return "ok";
        }
        if (op == "if" && w.size() >= 3) return ifCommand(w);
        if (op == "route" && w.size() >= 4) return routeCommand(w[1] == "add", w[2], w[3]);
        if (op == "exempt" && w.size() >= 3) return exemptCommand(w[1] == "add", w[2]);
        logf("VPN：未知的要求：%s", line.c_str());
        return "err";
    }

    std::string ifCommand(const std::vector<std::string>& w) {
        auto it = ifaces.find(w[1]);
        if (it == ifaces.end()) return "nodev";
        Iface* i = it->second.get();
        const std::string& key = w[2];
        std::string value = w.size() > 3 ? w[3] : "";
        if (key == "get") {
            in_addr a{htonl(i->addr)}, m{htonl(i->mask)};
            char as[INET_ADDRSTRLEN], ms[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &a, as, sizeof as);
            inet_ntop(AF_INET, &m, ms, sizeof ms);
            return "ok " + std::to_string(i->index) + " " + std::to_string(i->flags) + " " +
                   std::to_string(i->mtu) + " " + as + " " + ms;
        }
        if (key == "flags") {
            uint16_t f = static_cast<uint16_t>(atoi(value.c_str()));
            i->flags = (f & IFF_UP) ? (IFF_UP | IFF_RUNNING | IFF_POINTOPOINT | IFF_NOARP | IFF_MULTICAST)
                                    : (IFF_POINTOPOINT | IFF_NOARP | IFF_MULTICAST);
            if (!(f & IFF_UP)) dropFlows(i);
        } else if (key == "mtu") {
            i->mtu = std::max(576, std::min(atoi(value.c_str()), 65535));
            i->nif.mtu = i->mtu;
            i->nif.mtu6 = i->mtu;
        } else if (key == "addr" || key == "mask") {
            in_addr a{};
            if (inet_pton(AF_INET, value.c_str(), &a) != 1) return "err";
            (key == "addr" ? i->addr : i->mask) = ntohl(a.s_addr);
            ip4_addr_t ip, nm, gw;
            ip4_addr_set_u32(&ip, lwip_htonl(i->addr));
            ip4_addr_set_u32(&nm, lwip_htonl(i->mask ? i->mask : 0xffffffffu));
            ip4_addr_set_zero(&gw);
            netif_set_addr(&i->nif, &ip, &nm, &gw);
            logf("VPN：%s %s %s", i->name.c_str(), key == "addr" ? "位址" : "遮罩", value.c_str());
        } else if (key == "addr6") {
            size_t slash = value.find('/');
            ip_addr_t a;
            if (!ipaddr_aton(value.substr(0, slash).c_str(), &a) || !IP_IS_V6(&a)) return "err";
            i->has6 = true;
            memcpy(i->addr6.data(), ip_2_ip6(&a)->addr, 16);
            i->prefix6 = slash == std::string::npos ? 128 : atoi(value.c_str() + slash + 1);
            netif_ip6_addr_set(&i->nif, 0, ip_2_ip6(&a));
            netif_ip6_addr_set_state(&i->nif, 0, IP6_ADDR_PREFERRED);
            logf("VPN：%s 位址 %s", i->name.c_str(), value.c_str());
        } else if (key == "deladdr") {
            in_addr a{};
            if (inet_pton(AF_INET, value.c_str(), &a) != 1) return "err";
            if (ntohl(a.s_addr) == i->addr) {
                i->addr = 0;
                i->mask = 0;
                ip4_addr_t zero;
                ip4_addr_set_zero(&zero);
                netif_set_addr(&i->nif, &zero, &zero, &zero);
                logf("VPN：%s 移除位址 %s", i->name.c_str(), value.c_str());
            }
        } else if (key == "deladdr6") {
            size_t slash = value.find('/');
            ip_addr_t a;
            if (!ipaddr_aton(value.substr(0, slash).c_str(), &a) || !IP_IS_V6(&a)) return "err";
            if (i->has6 && !memcmp(i->addr6.data(), ip_2_ip6(&a)->addr, 16)) {
                i->has6 = false;
                i->addr6.fill(0);
                netif_ip6_addr_set_state(&i->nif, 0, IP6_ADDR_INVALID);
                logf("VPN：%s 移除位址 %s", i->name.c_str(), value.c_str());
            }
        } else {
            return "err";
        }
        sysNodes(*i);
        updateUp();
        return "ok";
    }

    std::string routeCommand(bool add, const std::string& name, const std::string& prefix) {
        auto it = ifaces.find(name);
        if (it == ifaces.end()) return "nodev";
        Iface* i = it->second.get();
        size_t slash = prefix.find('/');
        if (slash == std::string::npos) return "err";
        int len = atoi(prefix.c_str() + slash + 1);
        ip_addr_t a;
        if (!ipaddr_aton(prefix.substr(0, slash).c_str(), &a)) return "err";
        if (IP_IS_V4(&a)) {
            auto route = std::make_pair(lwip_ntohl(ip4_addr_get_u32(ip_2_ip4(&a))), std::min(len, 32));
            auto pos = std::find(i->routes.begin(), i->routes.end(), route);
            if (add && pos == i->routes.end()) i->routes.push_back(route);
            if (!add && pos != i->routes.end()) i->routes.erase(pos);
        } else {
            std::array<uint8_t, 16> net;
            memcpy(net.data(), ip_2_ip6(&a)->addr, 16);
            auto route = std::make_pair(net, std::min(len, 128));
            auto pos = std::find(i->routes6.begin(), i->routes6.end(), route);
            if (add && pos == i->routes6.end()) i->routes6.push_back(route);
            if (!add && pos != i->routes6.end()) i->routes6.erase(pos);
        }
        debugf("VPN：%s 路由 %s %s", name.c_str(), add ? "+" : "-", prefix.c_str());
        updateUp();
        return "ok";
    }

    std::string exemptCommand(bool add, const std::string& prefix) {
        size_t slash = prefix.find('/');
        if (slash == std::string::npos) return "err";
        int len = atoi(prefix.c_str() + slash + 1);
        ip_addr_t a;
        if (!ipaddr_aton(prefix.substr(0, slash).c_str(), &a) || len < 0) return "err";
        len = std::min(len, IP_IS_V4(&a) ? 32 : 128);
        if (add) {
            bool exists = false;
            for (const auto& [ea, el] : exemptions)
                if (el == len && ip_addr_cmp(&ea, &a)) exists = true;
            if (!exists) exemptions.push_back({a, len});
        } else {
            exemptions.erase(std::remove_if(exemptions.begin(), exemptions.end(),
                                            [&](const auto& e) {
                                                return e.second == len && ip_addr_cmp(&e.first, &a);
                                            }),
                             exemptions.end());
        }
        debugf("VPN：%s exempt %s", add ? "+" : "-", prefix.c_str());
        return "ok";
    }
};

Vpn::Vpn(Radio& r) : p_(new Impl(r)) {}
Vpn::~Vpn() { delete p_; }
bool Vpn::start() { return p_->start(); }

}  // namespace rb
