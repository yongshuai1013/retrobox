// SPDX-License-Identifier: GPL-2.0-or-later
//
// 假的 wpa_supplicant。框架（libhardware_legacy + WifiMonitor）透過
// /dev/socket/wpa_eth0（名稱由啟動設定決定）的資料包 socket 下命令、收事件。
//
// 客體看到一個「無線基地台」，就是手機目前的網路；連上它之後框架照常跑
// DHCP（init.retrobox.rc 的 dhcpcd_eth0 直接填好位址）。實際流量走手機本身。
#include "radiod.h"

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>

namespace rb {

namespace {
enum State { DISCONNECTED = 0, INACTIVE = 1, SCANNING = 2, ASSOCIATING = 3, ASSOCIATED = 4, COMPLETED = 7 };
const char* kStateNames[] = {"DISCONNECTED", "INACTIVE", "SCANNING", "ASSOCIATING",
                             "ASSOCIATED", "4WAY_HANDSHAKE", "GROUP_HANDSHAKE", "COMPLETED"};
const char* kMac = "02:00:5e:10:00:00";
const char* kNoBssid = "00:00:00:00:00:00";

std::string word(const std::string& s, size_t index) {
    size_t a = 0;
    for (size_t i = 0;; i++) {
        size_t b = s.find(' ', a);
        if (i == index) return s.substr(a, b == std::string::npos ? std::string::npos : b - a);
        if (b == std::string::npos) return "";
        a = b + 1;
    }
}

std::string rest(const std::string& s, size_t index) {
    size_t a = 0;
    for (size_t i = 0; i < index; i++) {
        a = s.find(' ', a);
        if (a == std::string::npos) return "";
        a++;
    }
    return s.substr(a);
}

std::string clean(std::string s) {
    for (char& c : s)
        if (c == '\t' || c == '\n' || c == '\r' || c == '"') c = '_';
    return s.substr(0, 32);
}

/** ctrl socket 名 → 介面名（wpa_eth0 → eth0、wpa_wlan0 → wlan0）。 */
std::string ifaceName(const std::string& socket) {
    return socket.rfind("wpa_", 0) == 0 ? socket.substr(4) : socket;
}

/**
 * 4.2 起框架共用一條 supplicant socket，命令帶「IFNAME=wlan0 」前綴指定
 * 介面（WifiNative.mInterfacePrefix）。不剝掉的話第一詞是 IFNAME=wlan0、
 * verb 全對不上，SCAN／STATUS／DRIVER／BSS 一律掉進最後的回 OK，設定頁
 * 就永遠卡在搜尋。舊客體（eth0）不帶前綴，剝不到就原樣回傳，兩邊都通。
 * 只有前綴、沒有 verb 的命令回空字串，呼叫端回 FAIL。
 */
std::string stripIfname(std::string cmd) {
    while (!cmd.empty() && (cmd.back() == '\n' || cmd.back() == '\r')) cmd.pop_back();
    while (cmd.rfind("IFNAME=", 0) == 0) {
        size_t space = cmd.find(' ');
        if (space == std::string::npos) return "";
        cmd = cmd.substr(space + 1);
        while (!cmd.empty() && cmd.front() == ' ') cmd.erase(cmd.begin());
    }
    return cmd;
}
}  // namespace

std::string Wpa::quotedSsid() const { return "\"" + clean(r_.host.ssid) + "\""; }

bool Wpa::start() {
    std::string path = r_.cfg.tree + "/dev/socket/" + r_.cfg.wpaSocket;
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof a.sun_path) {
        logf("socket 路徑太長：%s", path.c_str());
        return false;
    }
    strcpy(a.sun_path, path.c_str());
    unlink(path.c_str());
    fd_ = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd_ < 0 || bind(fd_, (sockaddr*)&a, sizeof a) != 0) {
        logf("無法建立 %s：%s", path.c_str(), strerror(errno));
        return false;
    }
    chmod(path.c_str(), 0660);
    r_.loop.watch(fd_, POLLIN, [this](short) { onPacket(fd_); });
    /* Samsung 2.3 的 WifiHW 不連 /dev/socket/wpa_eth0，連
     * ctrl_interface 目錄下的 /data/misc/wifi/eth0（diag
     * 20261227-2046：ctrl_conn NULL 刷屏、supplicant died 連帶
     * WifiStateTracker NPE 重拉 zygote）。同一個假 supplicant
     * 在該路徑再綁一份 datagram socket，命令/事件形狀相同。 */
    {
        std::string dir = r_.cfg.tree + "/data/misc/wifi";
        std::string alias = dir + "/" + ifaceName(r_.cfg.wpaSocket);
        mkdir((r_.cfg.tree + "/data").c_str(), 0771);
        mkdir((r_.cfg.tree + "/data/misc").c_str(), 0771);
        mkdir(dir.c_str(), 0770);
        if (alias.size() < sizeof a.sun_path) {
            sockaddr_un a2{};
            a2.sun_family = AF_UNIX;
            strcpy(a2.sun_path, alias.c_str());
            unlink(alias.c_str());
            fd2_ = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
            if (fd2_ >= 0 && bind(fd2_, (sockaddr*)&a2, sizeof a2) == 0) {
                chmod(alias.c_str(), 0660);
                r_.loop.watch(fd2_, POLLIN, [this](short) { onPacket(fd2_); });
                logf("wpa ctrl alias %s", alias.c_str());
            } else {
                logf("wpa ctrl alias 綁定失敗 %s：%s", alias.c_str(), strerror(errno));
                if (fd2_ >= 0) { close(fd2_); fd2_ = -1; }
            }
        }
    }
    return true;
}

void Wpa::onPacket(int fd) {
    char buf[4096];
    sockaddr_un from{};
    socklen_t flen = sizeof from;
    ssize_t n = recvfrom(fd, buf, sizeof buf - 1, 0, (sockaddr*)&from, &flen);
    if (n <= 0 || flen <= offsetof(sockaddr_un, sun_path)) return;
    std::string client(from.sun_path, strnlen(from.sun_path, flen - offsetof(sockaddr_un, sun_path)));
    std::string cmd(buf, strnlen(buf, n));
    std::string reply = command(cmd, fd, client);
    debugf("wpa %s → %.60s", cmd.c_str(), reply.c_str());
    /* 空回覆＝不回覆（terminated_ 閘門）：真 supplicant 已退出，
     * datagram 直接丟棄，對方 recv 逾時判死。 */
    if (!reply.empty() && sendto(fd, reply.data(), reply.size(), 0, (sockaddr*)&from, flen) < 0) {
        logf("回覆 wpa 命令失敗：%s", strerror(errno));
        return;
    }
    /* ATTACH 的 OK 回覆之後才重放目前狀態：真 supplicant 的關聯要
     * 花幾秒，框架 monitor 多半先就位；radiod 開機即已 evaluate
     * 完成（主機網路早已線上），COMPLETED 事件可能趕在框架
     * ATTACH 之前就發完，2.3 tracker 只認事件轉狀態（STATUS
     * 只在初次連線時採信），錯過就永遠 DISCONNECTED、不跑 DHCP
     * （diag0950 1.1、diag1036 2.3.3）。延遲 200ms 避免事件跑在
     * ATTACH 的 OK 回覆前面讓 attach 讀到事件當回覆而失敗。 */
    if (word(stripIfname(cmd), 0) == "ATTACH" && state_ == COMPLETED && current_ >= 0) {
        r_.loop.after(200, [this, fd, client]() {
            if (state_ != COMPLETED) return;
            eventTo(fd, client, stateChangeText(COMPLETED, r_.host.bssid));
            eventTo(fd, client, connectedText());
        });
    }
}

bool Wpa::eventTo(int fd, const std::string& client, const std::string& text) {
    // wlan0 客體的事件要帶 IFNAME= 前綴：WifiMonitor 靠它分派到 wlan0 的
    // monitor，沒前綴的事件它當 p2p0 的，掃描／連線事件就被丟掉。原生層
    // （wifi_wait_on_socket）認的形狀是「IFNAME=wlan0 <3>CTRL-…」，它剝掉
    // <3> 後 WifiMonitor 再以空格切出介面名。eth0 舊客體的 WifiMonitor
    // 不認前綴，維持原樣。
    std::string msg = ifaceName(r_.cfg.wpaSocket) == "wlan0" ? "IFNAME=wlan0 <3>" : "<3>";
    msg += text;
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, client.c_str(), sizeof a.sun_path - 1);
    if (sendto(fd, msg.data(), msg.size(), 0, (sockaddr*)&a, sizeof a) < 0 &&
        (errno == ECONNREFUSED || errno == ENOENT)) {
        return false;
    }
    return true;
}

void Wpa::event(const std::string& text) {
    /* 必須從 monitor ATTACH 的那顆 socket 發（見 radiod.h）：
     * Samsung 2.3.3 的 monitor 連在 alias /data/misc/wifi/eth0 上
     * (fd2_)，先前一律用 fd_ 發、被內核依 connect 對端丟棄，
     * tracker 收不到 COMPLETED 事件、DHCP 永遠不啟動（diag1036）。 */
    for (auto it = monitors_.begin(); it != monitors_.end();) {
        if (!eventTo(it->first, it->second, text)) {
            it = monitors_.erase(it);
        } else {
            ++it;
        }
    }
    debugf("wpa 事件 %s", text.c_str());
}

std::string Wpa::stateChangeText(int state, const std::string& bssid) const {
    // 真 wpa_supplicant 的 STATE-CHANGE 尾巴帶 SSID=（未關聯時為空），
    // WifiMonitor.handleSupplicantStateChange 用 lastIndexOf("SSID=") 取
    // 整段尾巴當 WifiSsid。少了這一截，WifiInfo 的 SSID 是空的，4.4
    // 快捷設定磚就退回顯示 BSSID（02:00:5E:…）而不是網路名，設定頁
    // 靠掃描結果顯示名稱所以看起來正常。SSID 必須放最後：名稱含空格
    // 時框架取的是 SSID= 之後的全部。
    const std::string ssid =
        (state == ASSOCIATED || state == COMPLETED) ? clean(r_.host.ssid) : "";
    char line[256];
    snprintf(line, sizeof line, "CTRL-EVENT-STATE-CHANGE id=%d state=%d BSSID=%s SSID=%s",
             current_, state, bssid.c_str(), ssid.c_str());
    return line;
}

std::string Wpa::connectedText() const {
    char line[160];
    snprintf(line, sizeof line,
             "CTRL-EVENT-CONNECTED - Connection to %s completed (auth) [id=%d id_str=]",
             r_.host.bssid.c_str(), current_);
    return line;
}

void Wpa::stateEvent(int state, const std::string& bssid) {
    state_ = state;
    event(stateChangeText(state, bssid));
}

Wpa::Network* Wpa::find(int id) {
    for (auto& n : networks_)
        if (n.id == id) return &n;
    return nullptr;
}

/** 可以連上的網路：啟用中且名稱等於手機目前的網路。 */
Wpa::Network* Wpa::target() {
    if (!r_.host.online) return nullptr;
    for (auto& n : networks_) {
        auto ssid = n.vars.find("ssid");
        if (n.enabled && ssid != n.vars.end() && ssid->second == quotedSsid()) return &n;
    }
    return nullptr;
}

void Wpa::evaluate(int delayMs) {
    if (!running_ || !driver_ || userDisconnected_) {
        r_.loop.cancel(timer_);
        return;
    }
    /* 主機 net 訊息一波波進來時（hostChanged 每次都 evaluate(800)），
     * 已經排程的評估不要一直往後推；只有 ≤200ms 的緊急評估
     * （SELECT/RECONNECT/ENABLE）才重排提前。 */
    if (timer_ > 0 && delayMs > 200) return;
    r_.loop.cancel(timer_);
    timer_ = r_.loop.after(delayMs, [this]() {
        timer_ = 0;
        Network* t = target();
        if (state_ == COMPLETED && t && t->id == current_) return;
        if (state_ == COMPLETED) disconnect(true);
        if (t) {
            associate(t->id);
        } else if (state_ != SCANNING) {
            current_ = -1;
            stateEvent(SCANNING, kNoBssid);
        }
    });
}

void Wpa::associate(int id) {
    current_ = id;
    stateEvent(ASSOCIATING, kNoBssid);
    stateEvent(ASSOCIATED, r_.host.bssid);
    timer_ = r_.loop.after(400, [this]() {
        timer_ = 0;
        stateEvent(COMPLETED, r_.host.bssid);
        r_.wifiConnected = true;
        r_.updateGate();
        event(connectedText());
        logf("WiFi 已連線（網路 %d）", current_);
    });
}

void Wpa::disconnect(bool announce) {
    r_.loop.cancel(timer_);
    bool was = state_ == COMPLETED;
    current_ = -1;
    if (r_.wifiConnected) {
        r_.wifiConnected = false;
        r_.updateGate();
    }
    if (announce && state_ != DISCONNECTED) {
        stateEvent(DISCONNECTED, kNoBssid);
        if (was) event("CTRL-EVENT-DISCONNECTED - Disconnect event - remove keys");
    }
    state_ = DISCONNECTED;
}

std::string Wpa::command(const std::string& raw, int fd, const std::string& from) {
    std::string cmd = stripIfname(raw);
    if (cmd.empty()) return "FAIL\n";
    std::string verb = word(cmd, 0);
    if (terminated_) {
        /* 真 supplicant 收到 TERMINATE 就結束：同一 ctrl 連線的後續
         * 命令（Samsung 2.3 關 Wi-Fi 時在 wifi_stop_supplicant 裡
         * 輪詢 STATUS，diag2145：status(connected) 刷 49 次後
         * exit abnormally、tracker 卡 ERROR）不再回覆，對方逾時便
         * 視為 supplicant 已死。新客戶端 ATTACH（框架重新開啟
         * supplicant 後的新 ctrl 連線）才解除；8 秒上限（見
         * TERMINATE 分支的 termTimer_）給重用同一連線的框架留
         * 復活窗。回空字串＝不回覆（見 onPacket）。 */
        if (verb != "ATTACH") return "";
        terminated_ = false;
        r_.loop.cancel(termTimer_);
        termTimer_ = 0;
    }
    /* 框架還在送命令（STATUS/SCAN 照送）就是 supplicant 還活著：
     * init.svc 的暫態 stopped（stub 被判死、ctl.stop 競態）不該把
     * running_ 關掉。任何命令都先 revive 取消待決定的停止；
     * 真正的關 Wi-Fi 框架會停送命令，寬限期到才會真的收攤。 */
    if (verb != "TERMINATE") revive();
    if (verb == "ATTACH") {
        std::pair<int, std::string> mon{fd, from};
        if (std::find(monitors_.begin(), monitors_.end(), mon) == monitors_.end())
            monitors_.push_back(mon);
        return "OK\n";
    }
    if (verb == "DETACH") {
        monitors_.erase(std::remove_if(monitors_.begin(), monitors_.end(),
                                       [&](const std::pair<int, std::string>& m) {
                                           return m.second == from;
                                       }),
                        monitors_.end());
        return "OK\n";
    }
    if (verb == "PING") return "PONG\n";
    if (verb == "STATUS") {
        // wpa_state 放第一行：Samsung 2.3 WifiStateTracker 靠它判連線
        // （diag 20261228-1037：radiod 已 CONNECTED、STATUS 有 bssid/ssid
        // 但框架仍 DISCONNECTED 不啟 DHCP，wpa_state 排在 cipher 群後
        // 被舊解析器漏掉）。連上時欄位補齊真 supplicant 形狀。
        std::string s = std::string("wpa_state=") + kStateNames[state_] + "\n";
        Network* n = find(current_);
        if (state_ == COMPLETED && n) {
            s += "bssid=" + r_.host.bssid + "\n";
            s += "ssid=" + clean(r_.host.ssid) + "\n";
            s += "id=" + std::to_string(current_) + "\n";
            s += "pairwise_cipher=NONE\ngroup_cipher=NONE\nkey_mgmt=NONE\n";
            s += "freq=" + std::to_string(r_.host.freq) + "\nmode=station\n";
            s += "ip_address=10.0.2.15\n";
        }
        s += std::string("address=") + kMac + "\n";
        return s;
    }
    if (verb == "SCAN") {
        r_.loop.cancel(scanTimer_);
        scanTimer_ = r_.loop.after(800, [this]() {
            scanTimer_ = 0;
            event("CTRL-EVENT-SCAN-RESULTS ");
        });
        return "OK\n";
    }
    if (verb == "SCAN_RESULTS") {
        // 完整行：BSSID 必須是完整 17 字元 MAC，宿主回報形狀
        // 不完整就退回預設假 BSSID，不讓 Samsung 解析器拿到截斷行。
        std::string bssid = r_.host.bssid.size() == 17 ? r_.host.bssid : "02:00:5e:20:00:01";
        std::string s = "bssid / frequency / signal level / flags / ssid\n";
        if (r_.host.online && driver_) {
            char line[256];
            snprintf(line, sizeof line, "%s\t%d\t%d\t[ESS]\t%s\n", bssid.c_str(),
                     r_.host.freq > 0 ? r_.host.freq : 2412,
                     r_.host.rssi != 0 ? r_.host.rssi : -50,
                     clean(r_.host.ssid).c_str());
            s += line;
        }
        return s;
    }
    if (verb == "BSS") {
        // 4.2 起框架不再送 SCAN_RESULTS，WifiNative.scanResults() 改送
        // 「BSS RANGE=ALL MASK=0x1986」，WifiStateMachine.setScanResults()
        // 只認 bssid=/freq=/level=/tsf=/flags=/ssid= 加 ==== 分隔的格式；
        // 回 OK 會被解析成零個結果，設定頁永遠掃不到網路。
        // 只有第一筆（RANGE=ALL／FIRST／0）是我們那台 AP，其餘回空。
        std::string arg = word(cmd, 1);
        if (!r_.host.online || !driver_) return "";
        if (!(arg.empty() || arg == "RANGE=ALL" || arg == "FIRST" || arg == "0")) return "";
        long long tsf = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
        char line[512];
        snprintf(line, sizeof line,
                 "bssid=%s\nfreq=%d\nlevel=%d\ntsf=%lld\nage=0\nflags=[ESS]\nssid=%s\n====\n",
                 r_.host.bssid.c_str(), r_.host.freq, r_.host.rssi, tsf,
                 clean(r_.host.ssid).c_str());
        return line;
    }
    if (verb == "SIGNAL_POLL") {
        char line[160];
        snprintf(line, sizeof line, "RSSI=%d\nLINKSPEED=%d\nNOISE=9999\nFREQUENCY=%d\n",
                 r_.host.rssi, r_.host.speed, r_.host.freq);
        return line;
    }
    if (verb == "LIST_NETWORKS") {
        std::string s = "network id / ssid / bssid / flags\n";
        for (auto& n : networks_) {
            std::string ssid = n.vars.count("ssid") ? n.vars["ssid"] : "";
            if (ssid.size() >= 2 && ssid.front() == '"') ssid = ssid.substr(1, ssid.size() - 2);
            s += std::to_string(n.id) + "\t" + ssid + "\tany\t";
            if (n.id == current_ && state_ == COMPLETED) s += "[CURRENT]";
            else if (!n.enabled) s += "[DISABLED]";
            s += "\n";
        }
        return s;
    }
    if (verb == "ADD_NETWORK") {
        Network n;
        n.id = nextId_++;
        n.enabled = false;
        networks_.push_back(n);
        return std::to_string(n.id) + "\n";
    }
    if (verb == "SET_NETWORK" || verb == "GET_NETWORK" || verb == "ENABLE_NETWORK" ||
        verb == "SELECT_NETWORK" || verb == "DISABLE_NETWORK" || verb == "REMOVE_NETWORK") {
        std::string arg = word(cmd, 1);
        if (arg == "all" && (verb == "ENABLE_NETWORK" || verb == "DISABLE_NETWORK")) {
            for (auto& n : networks_) n.enabled = verb == "ENABLE_NETWORK";
            userDisconnected_ = false;
            evaluate(200);
            return "OK\n";
        }
        char* end = nullptr;
        long id = strtol(arg.c_str(), &end, 10);
        Network* n = end != arg.c_str() ? find(id) : nullptr;
        if (!n) return "FAIL\n";
        if (verb == "SET_NETWORK") {
            std::string key = word(cmd, 2), value = rest(cmd, 3);
            if (key.empty() || value.empty()) return "FAIL\n";
            n->vars[key] = value;
            return "OK\n";
        }
        if (verb == "GET_NETWORK") {
            std::string key = word(cmd, 2);
            auto it = n->vars.find(key);
            if (it == n->vars.end() || key.compare(0, 3, "rb_") == 0) return "FAIL\n";
            if (key == "psk" || key == "password" || key.compare(0, 7, "wep_key") == 0) return "*";
            return it->second;
        }
        if (verb == "ENABLE_NETWORK") {
            n->enabled = true;
        } else if (verb == "SELECT_NETWORK") {
            for (auto& other : networks_) other.enabled = other.id == n->id;
            userDisconnected_ = false;
        } else if (verb == "DISABLE_NETWORK") {
            n->enabled = false;
        } else {
            int removed = n->id;
            networks_.erase(std::remove_if(networks_.begin(), networks_.end(),
                                           [&](const Network& x) { return x.id == removed; }),
                            networks_.end());
        }
        if (verb == "SELECT_NETWORK" && state_ == COMPLETED && n->id == current_) {
            // 已連線時框架再點 connect：重發 STATE-CHANGE+CONNECTED
            // 喚醒 WifiStateTracker，否則它停在 DISCONNECTED 不啟 DHCP。
            r_.loop.after(100, [this]() {
                if (state_ != COMPLETED) return;
                stateEvent(COMPLETED, r_.host.bssid);
                char line[160];
                snprintf(line, sizeof line,
                         "CTRL-EVENT-CONNECTED - Connection to %s completed (auth) [id=%d id_str=]",
                         r_.host.bssid.c_str(), current_);
                event(line);
            });
        }
        evaluate(200);
        return "OK\n";
    }
    if (verb == "SAVE_CONFIG") {
        save();
        return "OK\n";
    }
    if (verb == "RECONNECT" || verb == "REASSOCIATE" || verb == "RECONFIGURE") {
        if (verb == "RECONFIGURE") {
            disconnect(true);
            load();
        }
        userDisconnected_ = false;
        if (verb != "RECONFIGURE" && state_ == COMPLETED) {
            r_.loop.after(100, [this]() {
                if (state_ != COMPLETED) return;
                stateEvent(COMPLETED, r_.host.bssid);
                char line[160];
                snprintf(line, sizeof line,
                         "CTRL-EVENT-CONNECTED - Connection to %s completed (auth) [id=%d id_str=]",
                         r_.host.bssid.c_str(), current_);
                event(line);
            });
        }
        evaluate(200);
        return "OK\n";
    }
    if (verb == "DISCONNECT") {
        userDisconnected_ = true;
        disconnect(true);
        return "OK\n";
    }
    if (verb == "TERMINATE") {
        disconnect(true);
        /* 真 supplicant 回完 OK 就退出：清 monitor、停掃描與寬限
         * timer、關 running，之後同連線命令一律不回（command 入口
         * 的 terminated_ 閘門）。8 秒後自動解除，給先 TERMINATE
         * 再以新連線 ATTACH 重啟的框架（4.4 startSupplicant）與
         * 重用同一連線者留復活窗；新客戶端 ATTACH 提前解除。 */
        terminated_ = true;
        running_ = false;
        monitors_.clear();
        r_.loop.cancel(scanTimer_);
        r_.loop.cancel(stopTimer_);
        r_.loop.cancel(termTimer_);
        termTimer_ = r_.loop.after(8000, [this]() {
            termTimer_ = 0;
            terminated_ = false;
        });
        return "OK\n";
    }
    if (verb == "DRIVER") {
        std::string sub = word(cmd, 1);
        char line[96];
        if (sub == "MACADDR") {
            snprintf(line, sizeof line, "Macaddr = %s\n", kMac);
            return line;
        }
        if (sub == "LINKSPEED") {
            snprintf(line, sizeof line, "LinkSpeed %d\n", r_.host.speed);
            return line;
        }
        if (sub == "RSSI" || sub == "RSSI-APPROX") {
            if (state_ != COMPLETED) return "OK\n";
            snprintf(line, sizeof line, "%s rssi %d\n", clean(r_.host.ssid).c_str(), r_.host.rssi);
            return line;
        }
        if (sub == "WLS_BATCHING") {
            // 批次掃描結果查詢（WifiNative.getBatchedScanResults）。這是查詢
            // 不是設定，回裸 OK 會被 WifiStateMachine 當異常結果丟掉
            // （Unexpected BatchedScanResults :OK）。照它解析的格式回一筆：
            // scancount／一台 AP（==== 收尾）／#### 收一批／---- 全部結束；
            // 離線或驅動未啟動就回空的一批，不捏造 AP。SET／STOP 是設定
            // 指令，維持回 OK。
            if (word(cmd, 2) != "GET") return "OK\n";
            if (!r_.host.online || !driver_) return "scancount=1\n####\n----\n";
            char buf[512];
            snprintf(buf, sizeof buf,
                     "scancount=1\nbssid=%s\nssid=%s\nfreq=%d\nlevel=%d\nage=0\n====\n####\n----\n",
                     r_.host.bssid.c_str(), clean(r_.host.ssid).c_str(), r_.host.freq, r_.host.rssi);
            return buf;
        }
        if (sub == "GETPOWER") return "powermode = 0\n";
        // 4.2 起框架的 DriverStarting／DriverStopping 狀態等
        // CTRL-EVENT-DRIVER-STATE 事件才往下走（掃描、連線、DHCP 都在
        // DriverStarted 之後）。ATTACH 時 driver_ 已先設 true，DRIVER START
        // 若因「已啟動」不發事件，框架就卡在 DriverStarting 永遠不掃描。
        // 所以 START／STOP 不論先前狀態一律回事件。
        if (sub == "STOP") {
            driver_ = false;
            r_.loop.after(100, [this]() {
                disconnect(true);
                event("CTRL-EVENT-DRIVER-STATE STOPPED");
            });
        } else if (sub == "START") {
            driver_ = true;
            r_.loop.after(100, [this]() {
                event("CTRL-EVENT-DRIVER-STATE STARTED");
                evaluate(300);
            });
        }
        return "OK\n";
    }
    // BLACKLIST、AP_SCAN、SCAN_MODE、SET 等設定指令。
    return "OK\n";
}

void Wpa::revive() {
    if (terminated_) return;   /* TERMINATE 後由 ATTACH/serviceState 解除 */
    r_.loop.cancel(stopTimer_);
    if (running_) return;
    running_ = true;
    driver_ = true;
    /* 冷啟動才讀存檔；暫態 stop 後復活不能重讀，網路 id 會被重編號，
     * 客體框架記著的 id 就對不上了（沿用記憶中的網路清單）。 */
    if (networks_.empty()) {
        load();
        // 第一次使用：預先記住手機目前的網路，開啟 WiFi 就直接連上。
        if (networks_.empty()) {
            Network n;
            n.id = nextId_++;
            n.vars["ssid"] = quotedSsid();
            n.vars["key_mgmt"] = "NONE";
            n.vars["rb_auto"] = "1";
            networks_.push_back(n);
            save();
        }
    }
    evaluate(300);
}

void Wpa::serviceState(bool running) {
    if (running) {
        terminated_ = false;
        r_.loop.cancel(termTimer_);
        termTimer_ = 0;
        revive();
        return;
    }
    if (!running_) return;
    /* diag1005（Samsung 2.3.3）：init.svc.wpa_supplicant 會在 stub
     * 佔位程序死亡時變 stopped，但框架的 ctrl 連線從頭到尾沒斷
     * （STATUS 照送、也照常 SELECT_NETWORK）。舊行為在這裡把
     * running_ 關掉就再也沒起來：evaluate 全被 gate 擋死，
     * STATUS 永遠 DISCONNECTED、連線事件永遠不發。
     * 改成寬限制：stop 後 3 秒內有任何命令或再次 start 就取消；
     * 真正關 Wi-Fi 框架會停送命令，逾時才真的收攤。 */
    r_.loop.cancel(stopTimer_);
    stopTimer_ = r_.loop.after(3000, [this]() {
        stopTimer_ = 0;
        if (!running_) return;
        disconnect(true);
        event("CTRL-EVENT-TERMINATING - signal 15 received");
        monitors_.clear();
        r_.loop.cancel(scanTimer_);
        running_ = false;
    });
}

void Wpa::hostChanged() {
    bool renamed = false;
    for (auto& n : networks_) {
        if (n.vars.count("rb_auto") && n.vars["ssid"] != quotedSsid()) {
            n.vars["ssid"] = quotedSsid();
            renamed = true;
        }
    }
    if (renamed) save();
    if (!running_ || !driver_) return;
    if (!r_.host.online && state_ == COMPLETED) disconnect(true);
    evaluate(renamed ? 100 : 800);
    event("CTRL-EVENT-SCAN-RESULTS ");
}

/** 沿用 wpa_supplicant.conf 格式。 */
void Wpa::load() {
    networks_.clear();
    std::string path = r_.cfg.tree + "/data/misc/wifi/wpa_supplicant.conf";
    FILE* f = fopen(path.c_str(), "re");
    if (!f) return;
    char buf[512];
    Network n;
    bool inside = false;
    while (fgets(buf, sizeof buf, f)) {
        std::string line = buf;
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        size_t b = line.find_first_not_of(" \t");
        if (b == std::string::npos) continue;
        line = line.substr(b);
        if (line == "network={") {
            inside = true;
            n = Network{};
            n.id = nextId_++;
        } else if (inside && line == "}") {
            inside = false;
            networks_.push_back(n);
        } else if (inside) {
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string key = line.substr(0, eq), value = line.substr(eq + 1);
            if (key == "disabled") n.enabled = value == "0";
            else if (key == "#rb_auto") n.vars["rb_auto"] = value;
            else n.vars[key] = value;
        }
    }
    fclose(f);
}

void Wpa::save() {
    std::string dir = r_.cfg.tree + "/data/misc/wifi";
    mkdir(dir.c_str(), 0770);
    std::string path = dir + "/wpa_supplicant.conf", tmp = path + ".rb";
    FILE* f = fopen(tmp.c_str(), "we");
    if (!f) {
        logf("無法寫入 %s：%s", tmp.c_str(), strerror(errno));
        return;
    }
    std::string iface = ifaceName(r_.cfg.wpaSocket);
    fprintf(f, "ctrl_interface=%s\nupdate_config=1\n", iface.c_str());
    for (auto& n : networks_) {
        fputs("network={\n", f);
        for (auto& [k, v] : n.vars) fprintf(f, "\t%s%s=%s\n", k == "rb_auto" ? "#" : "", k.c_str(), v.c_str());
        if (!n.enabled) fputs("\tdisabled=1\n", f);
        fputs("}\n", f);
    }
    fclose(f);
    chmod(tmp.c_str(), 0660);
    rename(tmp.c_str(), path.c_str());
}

}  // namespace rb
