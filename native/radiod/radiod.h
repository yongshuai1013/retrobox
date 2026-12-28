// SPDX-License-Identifier: GPL-2.0-or-later
//
// radiod：RetroBox 的主機端「無線硬體」。客體的框架以為自己在跟
// wpa_supplicant、rild 與 bluetoothd 講話，實際上是這個行程。
#pragma once

#include <poll.h>
#include <stdint.h>

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

namespace rb {

void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void debugf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
extern bool gVerbose;

/** 單執行緒事件迴圈：fd 與計時器。 */
class Loop {
public:
    using Handler = std::function<void(short revents)>;

    void watch(int fd, short events, Handler handler);
    void setEvents(int fd, short events);
    void unwatch(int fd);
    /** ms 毫秒後執行一次，回傳可用來取消的編號（>0）。 */
    int after(int ms, std::function<void()> fn);
    void cancel(int& id);
    void run();
    void quit() { quit_ = true; }

private:
    struct Watch {
        short events;
        Handler handler;
        uint64_t generation;
    };
    struct Timer {
        std::chrono::steady_clock::time_point at;
        std::function<void()> fn;
    };
    std::map<int, Watch> watches_;
    std::map<int, Timer> timers_;
    uint64_t generation_ = 0;
    int nextTimer_ = 1;
    bool quit_ = false;
};

struct Config {
    std::string tree;    // 客體根目錄
    std::string run;     // 本次開機的執行期目錄
    std::string bdaddr;  // 客體藍牙位址（02:xx:…）
    // 下面兩項依 Android 版本不同，由啟動設定（*.profile）決定。
    int ril = 0;                       // RIL 協定版本；0 = 不扮演數據機
    std::string plmn = "00101";        // 測試 SIM 的 MCC+MNC
    std::string wpaSocket = "wpa_eth0";  // wpa_ctrl 連到的 /dev/socket/<名稱>
    int operatorFields = 4;              // QUERY_AVAILABLE_NETWORKS 每 operator 欄數（HTC 5、其餘 4）
};

/** 主機（手機）回報的網路狀態。 */
struct HostNet {
    bool online = true;
    std::vector<std::string> dns;
    std::string ssid = "RetroBox";
    std::string bssid = "02:00:5e:20:00:01";
    int rssi = -55;
    int speed = 72;
    int freq = 2437;
};

using Args = std::map<std::string, std::string>;

struct Radio {
    Loop loop;
    Config cfg;
    HostNet host;
    bool wifiConnected = false;
    bool dataConnected = false;

    /** 寫入斷網閘門（engine/rb/rb_net.c 讀取）。 */
    void updateGate();
    /** 傳一行給主機 App（stdout）。 */
    void toHost(const std::string& line);

private:
    int gate_ = -1;
    char gateValue_ = 0;
};

/** DNS 轉送：引擎把客體送往 53 埠的查詢改送到 127.0.0.1:port()。 */
class DnsProxy {
public:
    explicit DnsProxy(Radio& r) : r_(r) {}
    bool start();
    int port() const { return port_; }

private:
    void onUdp();
    void onTcp();
    std::vector<std::string> upstreams();

    Radio& r_;
    int udp_ = -1;
    int tcp_ = -1;
    int port_ = 0;
    size_t preferred_ = 0;
    int pending_ = 0;
};

/** 假的 wpa_supplicant 控制介面（wifi/wpa_supplicant.cpp）。 */
class Wpa {
public:
    explicit Wpa(Radio& r) : r_(r) {}
    bool start();
    /** init 回報 wpa_supplicant 服務啟動或停止。 */
    void serviceState(bool running);
    /** 主機網路狀態改變。 */
    void hostChanged();

private:
    struct Network {
        int id;
        std::map<std::string, std::string> vars;
        bool enabled = true;
    };

    void onPacket(int fd);
    std::string command(const std::string& cmd, int fd, const std::string& from);
    void event(const std::string& text);
    /** 事件必須從 monitor 當初 ATTACH 的那顆 socket 回送：wpa_ctrl
     *  客戶端是 connect() 的 datagram socket，內核只收來自所連
     *  位址的封包，alias 形狀上從主 socket 發的事件會被默默丟棄
     *  （diag1036 Samsung 2.3.3）。回 false＝對端已消失可剔除。 */
    bool eventTo(int fd, const std::string& client, const std::string& text);
    std::string stateChangeText(int state, const std::string& bssid) const;
    std::string connectedText() const;
    void stateEvent(int state, const std::string& bssid);
    void load();
    void save();
    Network* find(int id);
    Network* target();
    void evaluate(int delayMs);
    /** 客體還在用 ctrl socket 就代表 supplicant 活著：取消待決定的停止。 */
    void revive();
    void associate(int id);
    void disconnect(bool announce);
    std::string quotedSsid() const;

    Radio& r_;
    int fd_ = -1;
    int fd2_ = -1;   /* /data/misc/wifi/<iface> alias (Samsung shape) */
    std::vector<std::pair<int, std::string>> monitors_;  // (ATTACH 的 fd, 客戶端路徑)
    std::vector<Network> networks_;
    int nextId_ = 0;
    int state_ = 0;       // android.net.wifi.SupplicantState 的序號
    int current_ = -1;    // 已連線的網路
    int timer_ = 0;
    int scanTimer_ = 0;
    int stopTimer_ = 0;
    int termTimer_ = 0;
    bool running_ = false;
    bool driver_ = true;
    bool userDisconnected_ = false;
    /* 收到 TERMINATE 後的真 supplicant 已退出狀態（diag2145）：
     * 同一 ctrl 連線的後續命令不再回覆，新客戶端 ATTACH 或
     * serviceState(true) 才解除（另有 8 秒上限）。 */
    bool terminated_ = false;
};

class Parcel;
struct RilFormat;

/** 假的 rild（/dev/socket/rild）：一張虛擬 SIM 與一條行動數據連線（telephony/）。 */
class Ril {
public:
    explicit Ril(Radio& r);
    ~Ril();
    bool start();
    void hostChanged();
    /** 宿主選單模擬一封收到的簡訊（UCS2 PDU，UNSOL 1003）。 */
    void injectSms(const std::string& from, const std::string& text);

private:
    void onAccept();
    void onData();
    void drop();
    void handle(const std::vector<uint8_t>& frame);
    void send(const Parcel& p);
    void reply(int32_t serial, int32_t error, const Parcel& data);
    void unsolicited(int32_t what, const Parcel& data);
    void unsolicited(int32_t what);
    int radioState() const;
    void setData(bool connected);

    Radio& r_;
    std::unique_ptr<RilFormat> format_;  // 版本相關的回覆格式
    int listen_ = -1;
    int client_ = -1;
    std::vector<uint8_t> in_;
    bool radioOn_ = false;
    bool online_ = true;
    std::string apn_ = "retrobox";
    std::string imsi_;  // cfg.plmn 加上固定的用戶號碼，共 15 位
};

/** 在客體的 D-Bus 上扮演 org.bluez。 */
class Bluez {
public:
    explicit Bluez(Radio& r) : r_(r) {}
    void start();
    /** init 回報 bluetoothd 服務啟動或停止。 */
    void serviceState(bool running);
    /** 主機 App 傳來的藍牙事件（bt found／bt scandone／bt bonded／bt name）。 */
    void hostEvent(const std::string& verb, const Args& args);

private:
    struct Message;
    class Writer;
    struct Device {
        std::string name;
        uint32_t cls = 0x1f00;
        int rssi = -70;
        bool paired = false;
        bool found = false;    // 本次搜尋中出現
    };

    bool connectBus();
    void disconnectBus();
    void onData();
    void handle(const Message& m);
    void sendMessage(Message& m);
    void reply(const Message& call, const std::string& signature = "",
               const std::vector<uint8_t>& body = {});
    void error(const Message& call, const std::string& name, const std::string& text);
    void signal(const std::string& path, const std::string& iface, const std::string& member,
                const std::string& signature, const std::vector<uint8_t>& body);
    void callBus(const std::string& member, const std::string& signature,
                 const std::vector<uint8_t>& body);
    void updateName();
    void propertyChanged(const std::string& name);
    void devicePropertyChanged(const std::string& address, const std::string& name);
    void writeAdapterProperty(Writer& w, const std::string& name);
    void writeDeviceProperties(Writer& w, const std::string& address, const Device& d);
    void writeDeviceProperty(Writer& w, const std::string& address, const Device& d,
                             const std::string& name);
    std::string devicePath(const std::string& address) const;
    std::string addressOf(const std::string& path) const;
    Device& createDevice(const std::string& address);
    void setDiscovering(bool on);
    void finishPairing(const std::string& address, bool ok);
    void load();
    void save();

    Radio& r_;
    int fd_ = -1;
    std::vector<uint8_t> in_;
    uint32_t serial_ = 0;
    int retry_ = 0;
    bool running_ = false;
    bool everStarted_ = false;  /* 註冊過 org.bluez 後就不再放掉（sticky） */
    bool owned_ = false;

    std::string name_ = "RetroBox";
    bool discoverable_ = false;
    bool pairable_ = false;
    bool discovering_ = false;
    uint32_t discoverableTimeout_ = 120;
    uint32_t pairableTimeout_ = 0;
    int scanTimer_ = 0;
    std::map<std::string, Device> devices_;
    // 位址 → (serial, sender, 配對完成回 uint32 結果碼而非裝置路徑；
    // BlueZ 3 的 org.bluez.Device.Pair 用前者，BlueZ 4 的
    // Adapter.CreatePairedDevice 用後者，diag0950 的 1.1 framework
    // 兩邊都可能走)
    std::map<std::string, std::tuple<uint32_t, std::string, bool>> pendingPairs_;
    uint32_t nextRecord_ = 0x10001;
};

/** 客體 VpnService 的主機端：虛擬 TUN 與把連線轉成 IP 封包（vpn.cpp）。 */
class Vpn {
public:
    explicit Vpn(Radio& r);
    ~Vpn();
    bool start();

private:
    struct Impl;
    Impl* p_;
};

}  // namespace rb
