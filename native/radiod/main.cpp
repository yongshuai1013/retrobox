// SPDX-License-Identifier: GPL-2.0-or-later
//
// 用法：radiod [-v] --tree <客體根目錄> --run <執行期目錄> --bdaddr <02:…> [--ril N] [--plmn MCCMNC] [--wpa 名稱]
// --ril、--plmn 與 --wpa 依 Android 版本不同，由啟動設定（*.profile）決定。
//
// stdout／stdin 是與主機 App 的行協定（值以 %XX 編碼）：
//   輸出：ready dns=<埠>｜bt scan on|off｜bt pair addr=<位址>｜state …
//   輸入：net online=1 dns=a,b ssid=… bssid=… rssi=… speed=… freq=…
//         bt name name=…｜bt found addr=… class=… rssi=… name=…
//         bt scandone｜bt bonded addr=… ok=1
// 紀錄寫到 stderr。stdin 關閉（App 結束）時本行程也結束。
#include "radiod.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>

namespace rb {

bool gVerbose = false;

static void vlog(const char* fmt, va_list ap) {
    fputs("radiod: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
}

void logf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vlog(fmt, ap);
    va_end(ap);
}

void debugf(const char* fmt, ...) {
    if (!gVerbose) return;
    va_list ap;
    va_start(ap, fmt);
    vlog(fmt, ap);
    va_end(ap);
}

// ------------------------------------------------------------------ Loop

void Loop::watch(int fd, short events, Handler handler) {
    watches_[fd] = Watch{events, std::move(handler), ++generation_};
}

void Loop::setEvents(int fd, short events) {
    auto it = watches_.find(fd);
    if (it != watches_.end()) it->second.events = events;
}

void Loop::unwatch(int fd) { watches_.erase(fd); }

int Loop::after(int ms, std::function<void()> fn) {
    int id = nextTimer_++;
    timers_[id] = Timer{std::chrono::steady_clock::now() + std::chrono::milliseconds(ms), std::move(fn)};
    return id;
}

void Loop::cancel(int& id) {
    if (id > 0) timers_.erase(id);
    id = 0;
}

void Loop::run() {
    std::vector<pollfd> fds;
    std::vector<uint64_t> gens;
    while (!quit_) {
        int timeout = -1;
        auto now = std::chrono::steady_clock::now();
        for (auto& [id, t] : timers_) {
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(t.at - now).count();
            int ms = left < 0 ? 0 : static_cast<int>(left) + 1;
            if (timeout < 0 || ms < timeout) timeout = ms;
        }
        fds.clear();
        gens.clear();
        for (auto& [fd, w] : watches_) {
            fds.push_back({fd, w.events, 0});
            gens.push_back(w.generation);
        }
        int n = poll(fds.data(), fds.size(), timeout);
        if (n < 0 && errno != EINTR) {
            logf("poll 失敗：%s", strerror(errno));
            return;
        }
        for (size_t i = 0; n > 0 && i < fds.size(); i++) {
            if (!fds[i].revents) continue;
            auto it = watches_.find(fds[i].fd);
            if (it == watches_.end() || it->second.generation != gens[i]) continue;
            Handler h = it->second.handler;  // 處理函式可能移除自己
            h(fds[i].revents);
        }
        now = std::chrono::steady_clock::now();
        std::vector<int> due;
        for (auto& [id, t] : timers_)
            if (t.at <= now) due.push_back(id);
        for (int id : due) {
            auto it = timers_.find(id);
            if (it == timers_.end()) continue;
            auto fn = std::move(it->second.fn);
            timers_.erase(it);
            fn();
        }
    }
}

// ----------------------------------------------------------------- Radio

void Radio::updateGate() {
    char v = host.online && (wifiConnected || dataConnected) ? '1' : '0';
    if (gate_ < 0) gate_ = open((cfg.run + "/netgate").c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (gate_ < 0 || v == gateValue_) return;
    if (pwrite(gate_, &v, 1, 0) != 1) logf("寫入閘門失敗：%s", strerror(errno));
    gateValue_ = v;
    debugf("網路閘門 %c（wifi=%d data=%d online=%d）", v, wifiConnected, dataConnected, host.online);
}

void Radio::toHost(const std::string& line) {
    debugf("→ 主機：%s", line.c_str());
    std::string s = line + "\n";
    size_t off = 0;
    while (off < s.size()) {
        ssize_t n = write(STDOUT_FILENO, s.data() + off, s.size() - off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return;
        }
        off += n;
    }
}

}  // namespace rb

using namespace rb;

static std::string percentDecode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) &&
            isxdigit((unsigned char)s[i + 2])) {
            out += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

static std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t a = 0;
    while (a <= s.size()) {
        size_t b = s.find(sep, a);
        if (b == std::string::npos) b = s.size();
        if (b > a) out.push_back(s.substr(a, b - a));
        a = b + 1;
    }
    return out;
}

static int toInt(const Args& a, const char* key, int fallback) {
    auto it = a.find(key);
    if (it == a.end()) return fallback;
    char* end = nullptr;
    long v = strtol(it->second.c_str(), &end, 0);
    return end && end != it->second.c_str() ? static_cast<int>(v) : fallback;
}

int main(int argc, char** argv) {
    Radio radio;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "-v") gVerbose = true;
        else if (a == "--tree" && i + 1 < argc) radio.cfg.tree = argv[++i];
        else if (a == "--run" && i + 1 < argc) radio.cfg.run = argv[++i];
        else if (a == "--bdaddr" && i + 1 < argc) radio.cfg.bdaddr = argv[++i];
        else if (a == "--ril" && i + 1 < argc) radio.cfg.ril = atoi(argv[++i]);
        else if (a == "--plmn" && i + 1 < argc) radio.cfg.plmn = argv[++i];
        else if (a == "--wpa" && i + 1 < argc) radio.cfg.wpaSocket = argv[++i];
        else if (a == "--operator-fields" && i + 1 < argc) radio.cfg.operatorFields = atoi(argv[++i]);
        else {
            fprintf(stderr, "用法：radiod [-v] --tree <dir> --run <dir> --bdaddr <addr> [--ril N] [--plmn MCCMNC] [--wpa 名稱]\n");
            return 2;
        }
    }
    if (radio.cfg.tree.empty() || radio.cfg.run.empty()) {
        fprintf(stderr, "radiod: 缺少 --tree 或 --run\n");
        return 2;
    }
    if (radio.cfg.bdaddr.empty()) radio.cfg.bdaddr = "02:00:00:00:00:01";
    signal(SIGPIPE, SIG_IGN);

    std::string dev = radio.cfg.tree + "/dev";
    mkdir(dev.c_str(), 0755);
    mkdir((dev + "/socket").c_str(), 0755);
    mkdir((dev + "/rb").c_str(), 0777);

    DnsProxy dns(radio);
    Wpa wpa(radio);
    Ril ril(radio);
    Bluez bluez(radio);
    Vpn vpn(radio);
    if (!dns.start() || !wpa.start() || (radio.cfg.ril > 0 && !ril.start()) || !vpn.start()) return 1;
    radio.updateGate();
    bluez.start();

    // init 的屬性觸發器把服務狀態寫到 /dev/rb/{wpa,bt}（見 Tweaks 的 init.retrobox.rc）。
    int ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ino < 0 || inotify_add_watch(ino, (dev + "/rb").c_str(), IN_CLOSE_WRITE) < 0) {
        logf("inotify 失敗：%s", strerror(errno));
        return 1;
    }
    auto readState = [&](const std::string& name) {
        char c = 0;
        int fd = open((dev + "/rb/" + name).c_str(), O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            if (read(fd, &c, 1) != 1) c = 0;
            close(fd);
        }
        return c == '1';
    };
    radio.loop.watch(ino, POLLIN, [&](short) {
        alignas(inotify_event) char buf[4096];
        ssize_t n;
        while ((n = read(ino, buf, sizeof buf)) > 0) {
            for (char* p = buf; p < buf + n;) {
                auto* ev = reinterpret_cast<inotify_event*>(p);
                if (ev->len) {
                    std::string name = ev->name;
                    bool on = readState(name);
                    logf("服務 %s：%s", name.c_str(), on ? "啟動" : "停止");
                    if (name == "wpa") wpa.serviceState(on);
                    else if (name == "bt") bluez.serviceState(on);
                }
                p += sizeof(inotify_event) + ev->len;
            }
        }
    });

    // 主機 App 的訊息。
    std::string pending;
    fcntl(STDIN_FILENO, F_SETFL, fcntl(STDIN_FILENO, F_GETFL) | O_NONBLOCK);
    auto hostLine = [&](const std::string& line) {
        auto words = split(line, ' ');
        if (words.empty()) return;
        Args args;
        std::string verb;
        for (size_t i = 1; i < words.size(); i++) {
            size_t eq = words[i].find('=');
            if (eq == std::string::npos) verb = words[i];
            else args[words[i].substr(0, eq)] = percentDecode(words[i].substr(eq + 1));
        }
        if (words[0] == "net") {
            HostNet& h = radio.host;
            h.online = toInt(args, "online", h.online) != 0;
            if (args.count("dns")) h.dns = split(args["dns"], ',');
            if (args.count("ssid")) h.ssid = args["ssid"].empty() ? "RetroBox" : args["ssid"];
            if (args.count("bssid") && !args["bssid"].empty()) h.bssid = args["bssid"];
            h.rssi = toInt(args, "rssi", h.rssi);
            h.speed = toInt(args, "speed", h.speed);
            h.freq = toInt(args, "freq", h.freq);
            logf("主機網路 online=%d dns=%zu ssid=%s", h.online, h.dns.size(), h.ssid.c_str());
            wpa.hostChanged();
            ril.hostChanged();
            radio.updateGate();
        } else if (words[0] == "bt") {
            bluez.hostEvent(verb, args);
        } else if (words[0] == "sms") {
            ril.injectSms(args["from"], args["text"]);
        } else {
            logf("未知的主機訊息：%s", line.c_str());
        }
    };
    radio.loop.watch(STDIN_FILENO, POLLIN, [&](short) {
        char buf[4096];
        ssize_t n = read(STDIN_FILENO, buf, sizeof buf);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
            logf("主機已斷線，結束");
            radio.loop.quit();
            return;
        }
        if (n < 0) return;
        pending.append(buf, n);
        size_t nl;
        while ((nl = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, nl);
            pending.erase(0, nl + 1);
            hostLine(line);
        }
        if (pending.size() > 65536) pending.clear();
    });

    radio.toHost("ready dns=" + std::to_string(dns.port()));
    radio.loop.run();
    return 0;
}
