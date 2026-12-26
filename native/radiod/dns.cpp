// SPDX-License-Identifier: GPL-2.0-or-later
//
// DNS 轉送：客體（bionic 2.3）的查詢由引擎改送到這裡，再轉給手機目前
// 網路的 DNS 伺服器。引擎會在客體收到回覆時把來源位址改回客體原本詢問的
// 伺服器（SENSES 修補 0045），否則 bionic 會丟棄回覆。
//
// AAAA 查詢直接回空答案：客體的虛擬網卡只有 IPv4。
#include "radiod.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <memory>

namespace rb {

namespace {

bool parseV4(const std::string& s, sockaddr_in& out) {
    memset(&out, 0, sizeof out);
    out.sin_family = AF_INET;
    out.sin_port = htons(53);
    return inet_pton(AF_INET, s.c_str(), &out.sin_addr) == 1;
}

/** 問題區的型別；格式不對回傳 0。 */
int questionType(const uint8_t* q, size_t n) {
    if (n < 12 || (q[4] << 8 | q[5]) != 1) return 0;
    size_t p = 12;
    while (p < n && q[p] != 0) {
        if (q[p] & 0xc0) return 0;
        p += q[p] + 1;
    }
    if (p + 5 > n) return 0;
    return q[p + 1] << 8 | q[p + 2];
}

size_t questionEnd(const uint8_t* q, size_t n) {
    size_t p = 12;
    while (p < n && q[p] != 0) p += q[p] + 1;
    return std::min(n, p + 5);
}

}  // namespace

std::vector<std::string> DnsProxy::upstreams() {
    std::vector<std::string> out;
    sockaddr_in tmp;
    for (const auto& s : r_.host.dns)
        if (parseV4(s, tmp)) out.push_back(s);
    if (out.empty()) {
        // 桌面測試時沒有 App 回報，沿用主機的設定。
        if (FILE* f = fopen("/etc/resolv.conf", "re")) {
            char line[256], ip[64];
            while (fgets(line, sizeof line, f))
                if (sscanf(line, "nameserver %63s", ip) == 1 && parseV4(ip, tmp)) out.emplace_back(ip);
            fclose(f);
        }
    }
    out.emplace_back("8.8.8.8");
    out.emplace_back("1.1.1.1");
    return out;
}

bool DnsProxy::start() {
    for (int attempt = 0; attempt < 16; attempt++) {
        udp_ = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        tcp_ = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof a;
        if (udp_ >= 0 && tcp_ >= 0 && bind(udp_, (sockaddr*)&a, sizeof a) == 0 &&
            getsockname(udp_, (sockaddr*)&a, &len) == 0 && bind(tcp_, (sockaddr*)&a, sizeof a) == 0 &&
            listen(tcp_, 8) == 0) {
            port_ = ntohs(a.sin_port);
            r_.loop.watch(udp_, POLLIN, [this](short) { onUdp(); });
            r_.loop.watch(tcp_, POLLIN, [this](short) { onTcp(); });
            return true;
        }
        if (udp_ >= 0) close(udp_);
        if (tcp_ >= 0) close(tcp_);
        udp_ = tcp_ = -1;
    }
    logf("DNS 轉送無法啟動：%s", strerror(errno));
    return false;
}

void DnsProxy::onUdp() {
    uint8_t q[4096];
    sockaddr_in client{};
    socklen_t clen = sizeof client;
    ssize_t n = recvfrom(udp_, q, sizeof q, 0, (sockaddr*)&client, &clen);
    if (n < 12) return;

    if (questionType(q, n) == 28) {  // AAAA
        size_t end = questionEnd(q, n);
        std::vector<uint8_t> a(q, q + end);
        a[2] = 0x80 | (q[2] & 0x79);  // QR=1，保留 opcode 與 RD
        a[3] = 0x80;                  // RA=1，NOERROR
        memset(&a[6], 0, 6);          // AN/NS/AR = 0
        sendto(udp_, a.data(), a.size(), 0, (sockaddr*)&client, clen);
        return;
    }
    if (pending_ >= 64 || !r_.host.online) return;

    auto servers = upstreams();
    size_t index = preferred_ % servers.size();
    sockaddr_in up;
    parseV4(servers[index], up);
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return;
    if (connect(fd, (sockaddr*)&up, sizeof up) != 0 || send(fd, q, n, 0) != n) {
        debugf("DNS %s 無法送出：%s", servers[index].c_str(), strerror(errno));
        preferred_++;
        close(fd);
        return;
    }
    pending_++;
    auto timer = std::make_shared<int>(0);
    auto done = [this, fd, timer]() {
        r_.loop.cancel(*timer);
        r_.loop.unwatch(fd);
        close(fd);
        pending_--;
    };
    *timer = r_.loop.after(4000, [this, done, index]() {
        debugf("DNS 伺服器 #%zu 逾時", index);
        if (preferred_ == index) preferred_++;
        done();
    });
    r_.loop.watch(fd, POLLIN, [this, fd, client, clen, done](short) {
        uint8_t a[4096];
        ssize_t m = recv(fd, a, sizeof a, 0);
        if (m > 0) sendto(udp_, a, m, 0, (const sockaddr*)&client, clen);
        done();
    });
}

/** TCP（回覆被截斷時的重試）：原樣轉接到上游的 53 埠。 */
void DnsProxy::onTcp() {
    int c = accept4(tcp_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (c < 0) return;
    auto servers = upstreams();
    sockaddr_in up;
    parseV4(servers[preferred_ % servers.size()], up);
    int u = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (u < 0 || (connect(u, (sockaddr*)&up, sizeof up) != 0 && errno != EINPROGRESS)) {
        if (u >= 0) close(u);
        close(c);
        return;
    }
    struct Pipe {
        int timer = 0;
        std::string toUp;
        bool open = true;
    };
    auto p = std::make_shared<Pipe>();
    auto done = [this, c, u, p]() {
        if (!p->open) return;
        p->open = false;
        r_.loop.cancel(p->timer);
        r_.loop.unwatch(c);
        r_.loop.unwatch(u);
        close(c);
        close(u);
    };
    p->timer = r_.loop.after(15000, done);
    r_.loop.watch(c, POLLIN, [this, c, u, p, done](short) {
        char buf[4096];
        ssize_t n = read(c, buf, sizeof buf);
        if (n <= 0 || p->toUp.size() > 65536) return done();
        p->toUp.append(buf, n);
        r_.loop.setEvents(u, POLLIN | POLLOUT);
    });
    r_.loop.watch(u, POLLOUT, [this, c, u, p, done](short revents) {
        if (revents & POLLOUT) {
            if (!p->toUp.empty()) {
                ssize_t n = write(u, p->toUp.data(), p->toUp.size());
                if (n < 0) return done();
                p->toUp.erase(0, n);
            }
            if (p->toUp.empty()) r_.loop.setEvents(u, POLLIN);
        }
        if (revents & (POLLIN | POLLERR | POLLHUP)) {
            char buf[4096];
            ssize_t n = read(u, buf, sizeof buf);
            if (n <= 0 || write(c, buf, n) != n) return done();
        }
    });
}

}  // namespace rb
