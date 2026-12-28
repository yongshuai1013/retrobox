// SPDX-License-Identifier: GPL-2.0-or-later
//
// 在客體的系統 D-Bus 上扮演 BlueZ 4（org.bluez）。框架的 BluetoothService／
// BluetoothEventLoop 透過它開關藍牙、搜尋與配對；實際的搜尋與配對由主機
// App 用手機的藍牙完成。真正的 bluetoothd 在 init.rc 中停用。
#include "radiod.h"

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>

namespace rb {

namespace {
const char* kAdapterPath = "/org/bluez/1/hci0";
const char* kBusName = "org.bluez";
constexpr int kBluetoothUid = 1002;
enum { METHOD_CALL = 1, METHOD_RETURN = 2, ERROR = 3, SIGNAL = 4 };
}  // namespace

// -------------------------------------------------------------- D-Bus 編碼

/** D-Bus 小端編碼。對齊以緩衝區開頭計算（訊息本體從 8 的倍數開始）。 */
class Bluez::Writer {
public:
    std::vector<uint8_t> b;

    void align(size_t n) {
        while (b.size() % n) b.push_back(0);
    }
    void byte(uint8_t v) { b.push_back(v); }
    void u16(uint16_t v) {
        align(2);
        b.push_back(v & 0xff);
        b.push_back(v >> 8);
    }
    void u32(uint32_t v) {
        align(4);
        for (int i = 0; i < 4; i++) b.push_back(v >> (8 * i));
    }
    void boolean(bool v) { u32(v); }
    void str(const std::string& s) {  // s 與 o
        u32(s.size());
        b.insert(b.end(), s.begin(), s.end());
        b.push_back(0);
    }
    void sig(const std::string& s) {
        byte(s.size());
        b.insert(b.end(), s.begin(), s.end());
        b.push_back(0);
    }
    /** 開始陣列；回傳給 endArray 的位置。 */
    std::pair<size_t, size_t> beginArray(size_t elementAlign) {
        u32(0);
        size_t lengthAt = b.size() - 4;
        align(elementAlign);
        return {lengthAt, b.size()};
    }
    void endArray(std::pair<size_t, size_t> at) {
        uint32_t len = b.size() - at.second;
        for (int i = 0; i < 4; i++) b[at.first + i] = len >> (8 * i);
    }
    void strArray(const std::vector<std::string>& v) {
        auto a = beginArray(4);
        for (auto& s : v) str(s);
        endArray(a);
    }
};

/** 收到的訊息（只解出需要的欄位）。 */
struct Bluez::Message {
    uint8_t type = 0;
    uint8_t flags = 0;
    uint32_t serial = 0;
    uint32_t replySerial = 0;
    std::string path, iface, member, errorName, destination, sender, signature;
    std::vector<uint8_t> body;
};

namespace {

struct Cursor {
    const uint8_t* p;
    size_t n;
    size_t pos = 0;
    bool ok = true;

    void align(size_t a) { pos = (pos + a - 1) / a * a; }
    uint8_t byte() {
        if (pos + 1 > n) return fail();
        return p[pos++];
    }
    uint32_t u32() {
        align(4);
        if (pos + 4 > n) return fail();
        uint32_t v = p[pos] | p[pos + 1] << 8 | p[pos + 2] << 16 | static_cast<uint32_t>(p[pos + 3]) << 24;
        pos += 4;
        return v;
    }
    uint16_t u16() {
        align(2);
        if (pos + 2 > n) return fail();
        uint16_t v = p[pos] | p[pos + 1] << 8;
        pos += 2;
        return v;
    }
    std::string str() {
        uint32_t len = u32();
        if (!ok || pos + len + 1 > n) {
            fail();
            return "";
        }
        std::string s(reinterpret_cast<const char*>(p + pos), len);
        pos += len + 1;
        return s;
    }
    std::string sig() {
        uint8_t len = byte();
        if (!ok || pos + len + 1 > n) {
            fail();
            return "";
        }
        std::string s(reinterpret_cast<const char*>(p + pos), len);
        pos += len + 1;
        return s;
    }
    uint8_t fail() {
        ok = false;
        pos = n;
        return 0;
    }
};

std::string upper(std::string s) {
    for (auto& c : s) c = toupper((unsigned char)c);
    return s;
}

bool validAddress(const std::string& a) {
    if (a.size() != 17) return false;
    for (size_t i = 0; i < 17; i++) {
        if (i % 3 == 2) {
            if (a[i] != ':') return false;
        } else if (!isxdigit((unsigned char)a[i])) {
            return false;
        }
    }
    return true;
}

std::string hex(const std::string& s) {
    static const char* d = "0123456789abcdef";
    std::string out;
    for (unsigned char c : s) {
        out += d[c >> 4];
        out += d[c & 15];
    }
    return out;
}

/** 藍牙 D-Bus 介面用的屬性名稱與型別。 */
const char* const kAdapterProps[] = {"Address", "Name", "Class", "Powered", "Discoverable",
                                     "DiscoverableTimeout", "Pairable", "PairableTimeout", "Discovering",
                                     "Devices", "UUIDs"};
const char* const kDeviceProps[] = {"Address", "Name", "Alias", "Class", "Icon", "UUIDs", "Services",
                                    "Paired", "Connected", "Trusted", "Blocked", "Adapter",
                                    "LegacyPairing", "RSSI"};

std::string iconFor(uint32_t cls) {
    switch ((cls >> 8) & 0x1f) {
        case 1: return "computer";
        case 2: return "phone";
        case 4: return (cls & 0xfc) == 0x18 ? "audio-headphones" : "audio-card";
        case 5: return "input-keyboard";
        case 6: return "printer";
        default: return "bluetooth";
    }
}

}  // namespace

// ------------------------------------------------------------------ 連線

void Bluez::start() {
    load();
}

bool Bluez::connectBus() {
    if (fd_ >= 0) return true;
    std::string path = r_.cfg.tree + "/dev/socket/dbus";
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof a.sun_path) return false;
    strcpy(a.sun_path, path.c_str());
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    if (connect(fd, (sockaddr*)&a, sizeof a) != 0) {
        close(fd);
        return false;
    }
    // 引擎讓 dbus-daemon 的 SO_PEERCRED 回報 GUEST_CREDS 檔案裡的身分。
    std::string creds = r_.cfg.run + "/creds/" + std::to_string(getpid());
    if (FILE* f = fopen(creds.c_str(), "we")) {
        fprintf(f, "%d %d\n", kBluetoothUid, kBluetoothUid);
        fclose(f);
    }
    timeval tv{3, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    std::string auth = std::string("\0AUTH EXTERNAL ", 15) + hex(std::to_string(kBluetoothUid)) + "\r\n";
    std::string answer;
    if (write(fd, auth.data(), auth.size()) != (ssize_t)auth.size()) answer = "?";
    while (answer.find("\r\n") == std::string::npos) {
        char buf[256];
        ssize_t n = read(fd, buf, sizeof buf);
        if (n <= 0) break;
        answer.append(buf, n);
    }
    if (answer.compare(0, 3, "OK ") != 0 || write(fd, "BEGIN\r\n", 7) != 7) {
        logf("D-Bus 認證失敗：%s", answer.c_str());
        close(fd);
        return false;
    }
    fd_ = fd;
    in_.clear();
    r_.loop.watch(fd_, POLLIN, [this](short) { onData(); });
    callBus("Hello", "", {});
    return true;
}

void Bluez::disconnectBus() {
    if (fd_ < 0) return;
    r_.loop.unwatch(fd_);
    close(fd_);
    fd_ = -1;
    owned_ = false;
}

void Bluez::serviceState(bool running) {
    if (running) {
        running_ = true;
        everStarted_ = true;
        r_.loop.cancel(retry_);
        updateName();
        r_.toHost("state bt=1");
        return;
    }
    /* diag1005（Samsung 2.3.3）：btld stub 一啟動就被判 stopped，
     * /dev/rb/bt 立刻寫回 0。客體 bluedroid 輪詢不到 init.svc.btld
     * （走不到 translated prop service）逾時後改走 D-Bus fallback，
     * 但 org.bluez 已被放掉，BluetoothEventLoop 永遠 ServiceUnknown。
     * org.bluez 註冊過一次就持有不放（sticky）：guest 真的關藍牙由
     * 框架狀態機負責，使用者再開機時廣告名稱還在直接可用。 */
    running_ = false;
    setDiscovering(false);
    pendingPairs_.clear();
    discoverable_ = false;
    r_.toHost("state bt=0");
}

/** bluetoothd/btld 啟動過後就持有 org.bluez，不再放掉（見 serviceState）。 */
void Bluez::updateName() {
    if (!everStarted_) return;
    if (!connectBus()) {
        r_.loop.cancel(retry_);
        retry_ = r_.loop.after(500, [this]() {
            retry_ = 0;
            updateName();
        });
        return;
    }
    if (!owned_) {
        Writer w;
        w.str(kBusName);
        w.u32(4);  // DBUS_NAME_FLAG_DO_NOT_QUEUE
        callBus("RequestName", "su", w.b);
        owned_ = true;
        logf("已在客體 D-Bus 註冊 org.bluez");
    }
}

void Bluez::onData() {
    uint8_t buf[16384];
    ssize_t n = read(fd_, buf, sizeof buf);
    if (n <= 0) {
        logf("D-Bus 連線中斷");
        disconnectBus();
        if (everStarted_) retry_ = r_.loop.after(1000, [this]() {
            retry_ = 0;
            updateName();
        });
        return;
    }
    in_.insert(in_.end(), buf, buf + n);
    while (fd_ >= 0 && in_.size() >= 16) {
        if (in_[0] != 'l') {
            logf("不支援的 D-Bus 位元組順序");
            disconnectBus();
            return;
        }
        Cursor h{in_.data(), in_.size()};
        h.pos = 4;
        uint32_t bodyLen = h.u32();
        uint32_t serial = h.u32();
        uint32_t fieldsLen = h.u32();
        size_t headerLen = (16 + static_cast<size_t>(fieldsLen) + 7) / 8 * 8;
        if (bodyLen > (1 << 20) || fieldsLen > (1 << 16)) {
            disconnectBus();
            return;
        }
        if (in_.size() < headerLen + bodyLen) break;

        Message m;
        m.type = in_[1];
        m.flags = in_[2];
        m.serial = serial;
        Cursor f{in_.data(), 16 + fieldsLen};
        f.pos = 16;
        while (f.ok && f.pos < 16 + fieldsLen) {
            f.align(8);
            if (f.pos >= 16 + fieldsLen) break;
            uint8_t code = f.byte();
            std::string type = f.sig();
            std::string value;
            uint32_t number = 0;
            if (type == "s" || type == "o") value = f.str();
            else if (type == "g") value = f.sig();
            else if (type == "u") number = f.u32();
            else break;
            switch (code) {
                case 1: m.path = value; break;
                case 2: m.iface = value; break;
                case 3: m.member = value; break;
                case 4: m.errorName = value; break;
                case 5: m.replySerial = number; break;
                case 6: m.destination = value; break;
                case 7: m.sender = value; break;
                case 8: m.signature = value; break;
            }
        }
        m.body.assign(in_.begin() + headerLen, in_.begin() + headerLen + bodyLen);
        in_.erase(in_.begin(), in_.begin() + headerLen + bodyLen);
        handle(m);
    }
}

void Bluez::sendMessage(Message& m) {
    if (fd_ < 0) return;
    Writer w;
    w.byte('l');
    w.byte(m.type);
    w.byte(m.flags);
    w.byte(1);
    w.u32(m.body.size());
    w.u32(++serial_);
    m.serial = serial_;
    auto fields = w.beginArray(8);
    auto field = [&](uint8_t code, const char* type, const std::string& value) {
        if (value.empty()) return;
        w.align(8);
        w.byte(code);
        w.sig(type);
        if (type[0] == 'g') w.sig(value);
        else w.str(value);
    };
    field(1, "o", m.path);
    field(2, "s", m.iface);
    field(3, "s", m.member);
    field(4, "s", m.errorName);
    if (m.replySerial) {
        w.align(8);
        w.byte(5);
        w.sig("u");
        w.u32(m.replySerial);
    }
    field(6, "s", m.destination);
    field(8, "g", m.signature);
    w.endArray(fields);
    w.align(8);
    w.b.insert(w.b.end(), m.body.begin(), m.body.end());
    size_t off = 0;
    while (off < w.b.size()) {
        ssize_t n = ::send(fd_, w.b.data() + off, w.b.size() - off, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            disconnectBus();
            return;
        }
        off += n;
    }
}

void Bluez::callBus(const std::string& member, const std::string& signature,
                    const std::vector<uint8_t>& body) {
    Message m;
    m.type = METHOD_CALL;
    m.path = "/org/freedesktop/DBus";
    m.iface = "org.freedesktop.DBus";
    m.destination = "org.freedesktop.DBus";
    m.member = member;
    m.signature = signature;
    m.body = body;
    sendMessage(m);
}

void Bluez::reply(const Message& call, const std::string& signature, const std::vector<uint8_t>& body) {
    if (call.flags & 1) return;  // NO_REPLY_EXPECTED
    Message m;
    m.type = METHOD_RETURN;
    m.flags = 1;
    m.replySerial = call.serial;
    m.destination = call.sender;
    m.signature = signature;
    m.body = body;
    sendMessage(m);
}

void Bluez::error(const Message& call, const std::string& name, const std::string& text) {
    Message m;
    m.type = ERROR;
    m.flags = 1;
    m.replySerial = call.serial;
    m.destination = call.sender;
    m.errorName = name;
    m.signature = "s";
    Writer w;
    w.str(text);
    m.body = w.b;
    sendMessage(m);
}

void Bluez::signal(const std::string& path, const std::string& iface, const std::string& member,
                   const std::string& signature, const std::vector<uint8_t>& body) {
    if (!owned_) return;
    Message m;
    m.type = SIGNAL;
    m.flags = 1;
    m.path = path;
    m.iface = iface;
    m.member = member;
    m.signature = signature;
    m.body = body;
    sendMessage(m);
}

// ---------------------------------------------------------------- 屬性

std::string Bluez::devicePath(const std::string& address) const {
    std::string s = address;
    std::replace(s.begin(), s.end(), ':', '_');
    return std::string(kAdapterPath) + "/dev_" + s;
}

std::string Bluez::addressOf(const std::string& path) const {
    size_t p = path.rfind("/dev_");
    if (p == std::string::npos) return "";
    std::string s = path.substr(p + 5);
    std::replace(s.begin(), s.end(), '_', ':');
    return validAddress(s) ? upper(s) : "";
}

void Bluez::writeAdapterProperty(Writer& w, const std::string& name) {
    auto variant = [&](const char* sig) { w.sig(sig); };
    if (name == "Address") {
        variant("s");
        w.str(upper(r_.cfg.bdaddr));
    } else if (name == "Name") {
        variant("s");
        w.str(name_);
    } else if (name == "Class") {
        variant("u");
        w.u32(0x5a020c);  // 智慧型手機
    } else if (name == "Powered") {
        variant("b");
        w.boolean(true);
    } else if (name == "Discoverable") {
        variant("b");
        w.boolean(discoverable_);
    } else if (name == "DiscoverableTimeout") {
        variant("u");
        w.u32(discoverableTimeout_);
    } else if (name == "Pairable") {
        variant("b");
        w.boolean(pairable_);
    } else if (name == "PairableTimeout") {
        variant("u");
        w.u32(pairableTimeout_);
    } else if (name == "Discovering") {
        variant("b");
        w.boolean(discovering_);
    } else if (name == "Devices") {
        variant("ao");
        std::vector<std::string> paths;
        for (auto& [addr, d] : devices_)
            if (d.paired) paths.push_back(devicePath(addr));
        w.strArray(paths);
    } else {
        variant("as");
        w.strArray({"00001112-0000-1000-8000-00805f9b34fb", "0000111f-0000-1000-8000-00805f9b34fb"});
    }
}

void Bluez::writeDeviceProperty(Writer& w, const std::string& address, const Device& d,
                                const std::string& name) {
    std::string display = d.name;
    if (display.empty()) {
        display = address;
        std::replace(display.begin(), display.end(), ':', '-');
    }
    if (name == "Address") {
        w.sig("s");
        w.str(address);
    } else if (name == "Name" || name == "Alias") {
        w.sig("s");
        w.str(display);
    } else if (name == "Icon") {
        w.sig("s");
        w.str(iconFor(d.cls));
    } else if (name == "Class") {
        w.sig("u");
        w.u32(d.cls);
    } else if (name == "RSSI") {
        w.sig("n");
        w.u16(static_cast<uint16_t>(d.rssi));
    } else if (name == "UUIDs") {
        w.sig("as");
        w.strArray({});
    } else if (name == "Services") {
        w.sig("ao");
        w.strArray({});
    } else if (name == "Paired") {
        w.sig("b");
        w.boolean(d.paired);
    } else if (name == "Trusted") {
        w.sig("b");
        w.boolean(d.paired);
    } else if (name == "Adapter") {
        w.sig("o");
        w.str(kAdapterPath);
    } else {  // Connected、Blocked、LegacyPairing
        w.sig("b");
        w.boolean(false);
    }
}

void Bluez::writeDeviceProperties(Writer& w, const std::string& address, const Device& d) {
    auto dict = w.beginArray(8);
    for (const char* name : kDeviceProps) {
        if (std::string(name) == "RSSI" && !d.found) continue;
        w.align(8);
        w.str(name);
        writeDeviceProperty(w, address, d, name);
    }
    w.endArray(dict);
}

void Bluez::propertyChanged(const std::string& name) {
    Writer w;
    w.str(name);
    writeAdapterProperty(w, name);
    signal(kAdapterPath, "org.bluez.Adapter", "PropertyChanged", "sv", w.b);
}

void Bluez::devicePropertyChanged(const std::string& address, const std::string& name) {
    Writer w;
    w.str(name);
    writeDeviceProperty(w, address, devices_[address], name);
    signal(devicePath(address), "org.bluez.Device", "PropertyChanged", "sv", w.b);
}

// -------------------------------------------------------------- 方法呼叫

Bluez::Device& Bluez::createDevice(const std::string& address) {
    auto it = devices_.find(address);
    if (it == devices_.end()) it = devices_.emplace(address, Device{}).first;
    Writer w;
    w.str(devicePath(address));
    signal(kAdapterPath, "org.bluez.Adapter", "DeviceCreated", "o", w.b);
    return it->second;
}

void Bluez::setDiscovering(bool on) {
    r_.loop.cancel(scanTimer_);
    if (on) {
        for (auto& [addr, d] : devices_) d.found = false;
        // 主機沒有回報結束時的保險。
        scanTimer_ = r_.loop.after(15000, [this]() {
            scanTimer_ = 0;
            setDiscovering(false);
        });
    }
    if (discovering_ == on) return;
    discovering_ = on;
    propertyChanged("Discovering");
    r_.toHost(std::string("bt scan ") + (on ? "on" : "off"));
}

void Bluez::finishPairing(const std::string& address, bool ok) {
    auto it = pendingPairs_.find(address);
    Message call;
    bool waiting = it != pendingPairs_.end();
    bool asUint = false;
    if (waiting) {
        call.serial = std::get<0>(it->second);
        call.sender = std::get<1>(it->second);
        asUint = std::get<2>(it->second);
        pendingPairs_.erase(it);
    }
    Device& d = devices_[address];
    if (ok) {
        bool changed = !d.paired;
        d.paired = true;
        save();
        createDevice(address);
        if (waiting && asUint) {
            // BlueZ 3 Device.Pair：回 uint32 結果碼（0 = 成功）。
            Writer w;
            w.u32(0);
            reply(call, "u", w.b);
        } else if (waiting) {
            Writer w;
            w.str(devicePath(address));
            reply(call, "o", w.b);
        }
        if (changed) devicePropertyChanged(address, "Paired");
    } else if (waiting) {
        error(call, "org.bluez.Error.AuthenticationFailed", "Authentication Failed");
    }
}

void Bluez::handle(const Message& m) {
    if (m.type == ERROR) {
        logf("D-Bus 錯誤回覆：%s", m.errorName.c_str());
        return;
    }
    if (m.type != METHOD_CALL) return;
    debugf("D-Bus %s.%s(%s) %s", m.iface.c_str(), m.member.c_str(), m.signature.c_str(), m.path.c_str());
    Cursor c{m.body.data(), m.body.size()};
    const std::string& fn = m.member;

    if (m.iface == "org.bluez.Manager") {
        if (fn == "DefaultAdapter" || fn == "FindAdapter") {
            Writer w;
            w.str(kAdapterPath);
            return reply(m, "o", w.b);
        }
        if (fn == "ListAdapters") {
            Writer w;
            w.strArray({kAdapterPath});
            return reply(m, "ao", w.b);
        }
        if (fn == "GetProperties") {
            Writer w;
            auto dict = w.beginArray(8);
            w.align(8);
            w.str("Adapters");
            w.sig("ao");
            w.strArray({kAdapterPath});
            // BlueZ 3 的 org.bluez.Manager 只有 Mode 屬性
            // （"on"/"off"/"connect"/"discover"，diag0950 的 1.1
            // framework 讀它判藍牙是否開啟）。radiod 的 bluez 物件
            // 存在就代表 org.bluez 已註冊、藍牙已開。
            w.align(8);
            w.str("Mode");
            w.sig("s");
            w.str("on");
            w.endArray(dict);
            return reply(m, "a{sv}", w.b);
        }
        if (fn == "SetProperty") {
            // Mode 寫入：radiod 在場＝藍牙開著，無條件接受。
            return reply(m);
        }
    }

    if (m.iface == "org.bluez.Adapter") {
        if (fn == "GetProperties") {
            Writer w;
            auto dict = w.beginArray(8);
            for (const char* name : kAdapterProps) {
                w.align(8);
                w.str(name);
                writeAdapterProperty(w, name);
            }
            w.endArray(dict);
            return reply(m, "a{sv}", w.b);
        }
        if (fn == "SetProperty") {
            std::string key = c.str();
            std::string type = c.sig();
            std::string text;
            uint32_t value = 0;
            if (type == "s") text = c.str();
            else value = c.u32();
            if (key == "Name" && type == "s" && !text.empty()) {
                name_ = text.substr(0, 64);
                save();
            } else if (key == "Discoverable") {
                discoverable_ = value;
            } else if (key == "Pairable") {
                pairable_ = value;
            } else if (key == "DiscoverableTimeout") {
                discoverableTimeout_ = value;
            } else if (key == "PairableTimeout") {
                pairableTimeout_ = value;
            }
            reply(m);
            return propertyChanged(key);
        }
        if (fn == "StartDiscovery") {
            reply(m);
            return setDiscovering(true);
        }
        if (fn == "StopDiscovery") {
            reply(m);
            return setDiscovering(false);
        }
        if (fn == "CreatePairedDevice") {
            std::string address = upper(c.str());
            if (!validAddress(address))
                return error(m, "org.bluez.Error.InvalidArguments", "Invalid address");
            if (devices_[address].paired)
                return error(m, "org.bluez.Error.AlreadyExists", "Already Exists");
            pendingPairs_[address] = {m.serial, m.sender, false};
            r_.toHost("bt pair addr=" + address);
            return;
        }
        if (fn == "CancelDeviceCreation") {
            std::string address = upper(c.str());
            auto it = pendingPairs_.find(address);
            if (it != pendingPairs_.end()) {
                finishPairing(address, false);
            }
            return reply(m);
        }
        if (fn == "CreateDevice" || fn == "FindDevice") {
            std::string address = upper(c.str());
            if (!validAddress(address) || (fn == "FindDevice" && !devices_.count(address)))
                return error(m, "org.bluez.Error.DoesNotExist", "Does Not Exist");
            if (fn == "CreateDevice") createDevice(address);
            Writer w;
            w.str(devicePath(address));
            return reply(m, "o", w.b);
        }
        if (fn == "RemoveDevice") {
            std::string path = c.str();
            std::string address = addressOf(path);
            auto it = devices_.find(address);
            if (it == devices_.end()) return error(m, "org.bluez.Error.DoesNotExist", "Does Not Exist");
            bool paired = it->second.paired;
            it->second.paired = false;
            if (paired) devicePropertyChanged(address, "Paired");
            devices_.erase(address);
            save();
            reply(m);
            Writer w;
            w.str(path);
            return signal(kAdapterPath, "org.bluez.Adapter", "DeviceRemoved", "o", w.b);
        }
        if (fn == "ListDevices") {
            std::vector<std::string> paths;
            for (auto& [addr, d] : devices_) paths.push_back(devicePath(addr));
            Writer w;
            w.strArray(paths);
            return reply(m, "ao", w.b);
        }
        if (fn == "AddRfcommServiceRecord" || fn == "AddRecord") {
            Writer w;
            w.u32(nextRecord_++);
            return reply(m, "u", w.b);
        }
        if (fn == "RegisterAgent" || fn == "UnregisterAgent" || fn == "RemoveServiceRecord" ||
            fn == "RemoveRecord" || fn == "RequestSession" || fn == "ReleaseSession" ||
            fn == "SetLinkTimeout" || fn == "UpdateRecord") {
            return reply(m);
        }
    }

    if (m.iface == "org.bluez.Device") {
        std::string address = addressOf(m.path);
        auto it = devices_.find(address);
        if (fn == "Pair") {
            // BlueZ 3 的配對入口：成功回 uint32 0（與 BlueZ 4 的
            // Adapter.CreatePairedDevice 並行，1.1 framework 兩邊
            // 都可能走；走哪邊由 pendingPairs 的第三元決定回覆）。
            // 路徑可能還沒建檔（framework 自己拼路徑直接 Pair），
            // 所以不要求裝置先存在；配對成功時 finishPairing 建檔。
            if (address.empty())
                return error(m, "org.bluez.Error.InvalidArguments", "Invalid device path");
            if (it != devices_.end() && it->second.paired) {
                Writer w;
                w.u32(0);
                return reply(m, "u", w.b);
            }
            pendingPairs_[address] = {m.serial, m.sender, true};
            r_.toHost("bt pair addr=" + address);
            return;
        }
        if (it == devices_.end()) return error(m, "org.bluez.Error.DoesNotExist", "Does Not Exist");
        if (fn == "GetProperties") {
            Writer w;
            writeDeviceProperties(w, address, it->second);
            return reply(m, "a{sv}", w.b);
        }
        if (fn == "DiscoverServices") {
            Writer w;
            auto dict = w.beginArray(8);
            w.endArray(dict);
            return reply(m, "a{us}", w.b);
        }
        if (fn == "SetProperty" || fn == "Disconnect" || fn == "Connect" ||
            fn == "ConnectProfiles" || fn == "CancelDiscovery") return reply(m);
    }

    if (m.iface == "org.freedesktop.DBus.Introspectable" && fn == "Introspect") {
        Writer w;
        w.str("<node/>");
        return reply(m, "s", w.b);
    }
    error(m, "org.freedesktop.DBus.Error.UnknownMethod", "Method not supported");
}

// ------------------------------------------------------------ 主機事件

void Bluez::hostEvent(const std::string& verb, const Args& args) {
    auto get = [&](const char* k) {
        auto it = args.find(k);
        return it == args.end() ? std::string() : it->second;
    };
    std::string address = upper(get("addr"));
    if (verb == "found" && validAddress(address) && discovering_) {
        Device& d = devices_[address];
        if (!get("name").empty()) d.name = get("name").substr(0, 64);
        if (!get("class").empty()) d.cls = strtoul(get("class").c_str(), nullptr, 0);
        if (!get("rssi").empty()) d.rssi = atoi(get("rssi").c_str());
        d.found = true;
        Writer w;
        w.str(address);
        writeDeviceProperties(w, address, d);
        signal(kAdapterPath, "org.bluez.Adapter", "DeviceFound", "sa{sv}", w.b);
    } else if (verb == "scandone") {
        setDiscovering(false);
    } else if (verb == "bonded" && validAddress(address)) {
        finishPairing(address, get("ok") == "1");
    } else if (verb == "name" && !get("name").empty()) {
        // 客體自己改過名稱的話以客體為準。
        if (name_ == "RetroBox") {
            name_ = get("name").substr(0, 64);
            propertyChanged("Name");
        }
    }
}

// -------------------------------------------------------------- 持久化

void Bluez::load() {
    FILE* f = fopen((r_.cfg.tree + "/data/misc/rb_bluetooth").c_str(), "re");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char address[18];
        unsigned cls;
        int at = 0;
        if (strncmp(line, "name ", 5) == 0) {
            name_ = line + 5;
        } else if (sscanf(line, "paired %17s %x %n", address, &cls, &at) >= 2 && validAddress(address)) {
            Device& d = devices_[address];
            d.paired = true;
            d.cls = cls;
            if (at > 0) d.name = line + at;
        }
    }
    fclose(f);
}

void Bluez::save() {
    mkdir((r_.cfg.tree + "/data/misc").c_str(), 0771);
    std::string path = r_.cfg.tree + "/data/misc/rb_bluetooth", tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "we");
    if (!f) return;
    fprintf(f, "name %s\n", name_.c_str());
    for (auto& [address, d] : devices_)
        if (d.paired) fprintf(f, "paired %s %x %s\n", address.c_str(), d.cls, d.name.c_str());
    fclose(f);
    rename(tmp.c_str(), path.c_str());
}

}  // namespace rb
