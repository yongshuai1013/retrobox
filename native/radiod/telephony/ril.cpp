// SPDX-License-Identifier: GPL-2.0-or-later
//
// 假的 rild：直接實作 RIL.java 與 rild 之間的協定
// （4 位元組大端長度 + Parcel）。隨版本不同的回覆格式在 ril_v*.cpp。插著一張
// 測試 SIM（預設 001/01，啟動設定 [telephony] plmn 可改），有訊號、可以註冊網路、建立資料連線；沒有語音通話與簡訊。
//
// 資料連線成功後，框架從屬性 net.rmnet0.{gw,dns1,dns2} 取得路由與 DNS
// （init.retrobox.rc 預先設好），實際流量走手機的網路。
#include "radiod.h"
#include "telephony/ril_format.h"

#include <arpa/inet.h>
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace rb {

namespace {

// 編號取自韌體的 RIL.requestToString／responseToString。
enum Request {
    GET_SIM_STATUS = 1, GET_CURRENT_CALLS = 9, DIAL = 10, GET_IMSI = 11, HANGUP = 12,
    LAST_CALL_FAIL_CAUSE = 18, SIGNAL_STRENGTH = 19, REGISTRATION_STATE = 20,
    GPRS_REGISTRATION_STATE = 21, OPERATOR = 22, RADIO_POWER = 23, DTMF = 24, SEND_SMS = 25,
    SEND_SMS_EXPECT_MORE = 26, SETUP_DATA_CALL = 27, SIM_IO = 28, SEND_USSD = 29,
    GET_CLIR = 31, SET_CLIR = 32, QUERY_CALL_FORWARD_STATUS = 33, QUERY_CALL_WAITING = 35,
    SMS_ACKNOWLEDGE = 37, GET_IMEI = 38, GET_IMEISV = 39, DEACTIVATE_DATA_CALL = 41,
    QUERY_FACILITY_LOCK = 42, QUERY_NETWORK_SELECTION_MODE = 45,
    SET_NETWORK_SELECTION_AUTOMATIC = 46, SET_NETWORK_SELECTION_MANUAL = 47,
    QUERY_AVAILABLE_NETWORKS = 48, DTMF_START = 49, DTMF_STOP = 50, BASEBAND_VERSION = 51,
    SET_MUTE = 53, GET_MUTE = 54, QUERY_CLIP = 55, LAST_DATA_CALL_FAIL_CAUSE = 56,
    DATA_CALL_LIST = 57, SCREEN_STATE = 61, SET_SUPP_SVC_NOTIFICATION = 62, SET_BAND_MODE = 65,
    SET_PREFERRED_NETWORK_TYPE = 73, GET_PREFERRED_NETWORK_TYPE = 74, GET_NEIGHBORING_CELL_IDS = 75,
    OEM_HOOK_STRINGS = 60,
    SET_LOCATION_UPDATES = 76, SET_TTY_MODE = 80, QUERY_TTY_MODE = 81, GSM_GET_BROADCAST_CONFIG = 89,
    GSM_SET_BROADCAST_CONFIG = 90, GSM_BROADCAST_ACTIVATION = 91, DEVICE_IDENTITY = 98,
    GET_SMSC_ADDRESS = 100, SET_SMSC_ADDRESS = 101, REPORT_SMS_MEMORY_STATUS = 102,
    REPORT_STK_SERVICE_IS_RUNNING = 103,
};

enum Unsolicited {
    UNSOL_RADIO_STATE_CHANGED = 1000, UNSOL_NETWORK_STATE_CHANGED = 1002, UNSOL_SIGNAL_STRENGTH = 1009,
    UNSOL_DATA_CALL_LIST_CHANGED = 1010, UNSOL_SIM_STATUS_CHANGED = 1019, UNSOL_RIL_CONNECTED = 1034,
    UNSOL_RESPONSE_NEW_SMS = 1003,
};

enum { SUCCESS = 0, GENERIC_FAILURE = 2, REQUEST_NOT_SUPPORTED = 6 };
enum { RADIO_OFF = 0 };

const char* kImei = "356938035643809";
const char* kOperator = "RetroBox";

}  // namespace

namespace {

struct Reader {
    const std::vector<uint8_t>& d;
    size_t pos = 0;

    int32_t i32() {
        if (pos + 4 > d.size()) {
            pos = d.size();
            return 0;
        }
        uint32_t v = 0;
        for (int i = 0; i < 4; i++) v |= static_cast<uint32_t>(d[pos + i]) << (8 * i);
        pos += 4;
        return static_cast<int32_t>(v);
    }
    std::string str() {
        int32_t n = i32();
        if (n < 0 || pos + (static_cast<size_t>(n) + 1) * 2 > d.size()) return "";
        std::string s;
        for (int32_t i = 0; i < n; i++) s += static_cast<char>(d[pos + 2 * i]);
        pos += ((n + 1) * 2 + 3) & ~3;
        return s;
    }
};

}  // namespace

Ril::Ril(Radio& r) : r_(r), format_(makeRilFormat(r.cfg.ril)), imsi_((r.cfg.plmn + "0123456789").substr(0, 15)) {}

Ril::~Ril() = default;

bool Ril::start() {
    std::string path = r_.cfg.tree + "/dev/socket/rild";
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof a.sun_path) {
        logf("socket 路徑太長：%s", path.c_str());
        return false;
    }
    strcpy(a.sun_path, path.c_str());
    unlink(path.c_str());
    listen_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_ < 0 || bind(listen_, (sockaddr*)&a, sizeof a) != 0 || listen(listen_, 4) != 0) {
        logf("無法建立 %s：%s", path.c_str(), strerror(errno));
        return false;
    }
    chmod(path.c_str(), 0660);
    r_.loop.watch(listen_, POLLIN, [this](short) { onAccept(); });
    return true;
}

void Ril::onAccept() {
    int c = accept4(listen_, nullptr, nullptr, SOCK_CLOEXEC);
    if (c < 0) return;
    drop();
    client_ = c;
    in_.clear();
    radioOn_ = false;
    logf("電話程式已連上 rild");
    r_.loop.watch(client_, POLLIN, [this](short) { onData(); });
    if (int v = format_->connectedVersion()) unsolicited(UNSOL_RIL_CONNECTED, Parcel().ints({v}));
    unsolicited(UNSOL_RADIO_STATE_CHANGED, Parcel().i32(radioState()));
}

void Ril::drop() {
    if (client_ < 0) return;
    r_.loop.unwatch(client_);
    close(client_);
    client_ = -1;
    setData(false);
}

void Ril::onData() {
    char buf[8192];
    ssize_t n = read(client_, buf, sizeof buf);
    if (n <= 0) {
        drop();
        return;
    }
    in_.insert(in_.end(), buf, buf + n);
    while (client_ >= 0 && in_.size() >= 4) {
        uint32_t len;
        memcpy(&len, in_.data(), 4);
        len = ntohl(len);
        if (len > 65536) {
            logf("RIL 封包長度異常：%u", len);
            drop();
            return;
        }
        if (in_.size() < 4 + len) break;
        std::vector<uint8_t> frame(in_.begin() + 4, in_.begin() + 4 + len);
        in_.erase(in_.begin(), in_.begin() + 4 + len);
        handle(frame);
    }
}

void Ril::send(const Parcel& p) {
    if (client_ < 0) return;
    std::vector<uint8_t> out(4);
    uint32_t len = htonl(p.data.size());
    memcpy(out.data(), &len, 4);
    out.insert(out.end(), p.data.begin(), p.data.end());
    size_t off = 0;
    while (off < out.size()) {
        ssize_t n = ::send(client_, out.data() + off, out.size() - off, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            drop();
            return;
        }
        off += n;
    }
}

void Ril::reply(int32_t serial, int32_t error, const Parcel& body) {
    Parcel p;
    p.i32(0).i32(serial).i32(error);
    p.data.insert(p.data.end(), body.data.begin(), body.data.end());
    send(p);
}

void Ril::unsolicited(int32_t what, const Parcel& body) {
    Parcel p;
    p.i32(1).i32(what);
    p.data.insert(p.data.end(), body.data.begin(), body.data.end());
    send(p);
}

void Ril::unsolicited(int32_t what) { unsolicited(what, Parcel()); }

int Ril::radioState() const { return radioOn_ ? format_->radioOnState() : RADIO_OFF; }

void Ril::setData(bool connected) {
    if (r_.dataConnected == connected) return;
    r_.dataConnected = connected;
    r_.updateGate();
    r_.toHost(std::string("state data=") + (connected ? "1" : "0"));
    logf("行動數據%s", connected ? "已連線" : "已中斷");
}

void Ril::hostChanged() {
    if (online_ == r_.host.online) return;
    online_ = r_.host.online;
    // 手機沒有網路時，客體也「沒有服務」。
    if (!online_) setData(false);
    unsolicited(UNSOL_NETWORK_STATE_CHANGED);
    Parcel list;
    format_->dataCallChanged(list, r_.dataConnected);
    unsolicited(UNSOL_DATA_CALL_LIST_CHANGED, list);
}


void Ril::injectSms(const std::string& from, const std::string& text) {
    if (client_ < 0) { logf("模擬簡訊：電話程式未連上，略過"); return; }
    // GSM SMS-DELIVER TPDU（UCS2，DCS=0x08）：中文與 ASCII 都走這條，
    // 上限 70 個 UTF-16 code unit。RILJ 以 responseString 讀 PDU hex，
    // SmsMessage.newFromCMT 解析（a[0]=SMSC 為 null、a[1]=本 PDU）。
    std::string digits;
    for (char c : from) if (c >= '0' && c <= '9') digits += c;
    if (digits.empty()) digits = "10086";
    if (digits.size() > 20) digits.resize(20);
    // UTF-8 -> UTF-16BE
    std::vector<uint8_t> ud;
    for (size_t i = 0; i < text.size() && ud.size() < 140;) {
        uint32_t cp; unsigned char c = text[i];
        if (c < 0x80) { cp = c; i += 1; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < text.size()) { cp = ((c & 0x1F) << 6) | (text[i+1] & 0x3F); i += 2; }
        else if ((c & 0xF0) == 0xE0 && i + 2 < text.size()) { cp = ((c & 0x0F) << 12) | ((text[i+1] & 0x3F) << 6) | (text[i+2] & 0x3F); i += 3; }
        else if ((c & 0xF8) == 0xF0 && i + 3 < text.size()) { cp = ((c & 0x07) << 18) | ((text[i+1] & 0x3F) << 12) | ((text[i+2] & 0x3F) << 6) | (text[i+3] & 0x3F); i += 4; }
        else { cp = '?'; i += 1; }
        if (cp >= 0x10000) { // surrogate pair
            cp -= 0x10000;
            uint32_t hi = 0xD800 + (cp >> 10), lo = 0xDC00 + (cp & 0x3FF);
            ud.push_back(hi >> 8); ud.push_back(hi & 0xFF);
            if (ud.size() < 140) { ud.push_back(lo >> 8); ud.push_back(lo & 0xFF); }
        } else { ud.push_back(cp >> 8); ud.push_back(cp & 0xFF); }
    }
    std::vector<uint8_t> pdu;
    pdu.push_back(0x00); // SMSC 長度 0：parsePdu 先讀此欄，a[0]=null 不能省
                         // （缺此 byte 全欄錯位，diag 20261227-1948）
    pdu.push_back(0x04); // FO: SMS-DELIVER
    pdu.push_back((uint8_t)digits.size());
    pdu.push_back(0x91); // international
    for (size_t i = 0; i < digits.size(); i += 2) {
        int lo = digits[i] - '0';
        int hi = (i + 1 < digits.size()) ? digits[i+1] - '0' : 0x0F;
        pdu.push_back((uint8_t)((hi << 4) | lo));
    }
    pdu.push_back(0x00); // PID
    pdu.push_back(0x08); // DCS UCS2
    // SCTS：固定 2026-01-01 12:00:00 +08（BCD nibble 交換）
    const uint8_t scts[] = {0x62,0x10,0x10,0x21,0x00,0x00,0x32};
    pdu.insert(pdu.end(), scts, scts + 7);
    pdu.push_back((uint8_t)ud.size()); // UDL (bytes for UCS2)
    pdu.insert(pdu.end(), ud.begin(), ud.end());
    static const char* hex = "0123456789ABCDEF";
    std::string h;
    for (uint8_t b : pdu) { h += hex[b >> 4]; h += hex[b & 15]; }
    logf("模擬簡訊 from=%s len=%zu", digits.c_str(), ud.size() / 2);
    unsolicited(UNSOL_RESPONSE_NEW_SMS, Parcel().str(h.c_str()));
}

void Ril::handle(const std::vector<uint8_t>& frame) {
    Reader in{frame};
    int32_t request = in.i32();
    int32_t serial = in.i32();
    bool registered = radioOn_ && online_;
    Parcel out;
    int32_t error = SUCCESS;

    switch (request) {
        case GET_SIM_STATUS:
            format_->simStatus(out);
            break;
        case GET_IMSI:
            out.str(imsi_.c_str());
            break;
        case SIM_IO: {
            int32_t command = in.i32();
            if (command == 0xf2) {  // STATUS
                // HTC Tattoo 1.6 的 IccFileHandler 不查 sw，直接讀 payload[18..21]
                // （低 nibble 依序 3、10、3、10）；payload 為 null 會 NPE 崩掉
                // com.android.phone。回 22 bytes 的 hex 字串，前 18 bytes 填零。
                out.i32(0x90).i32(0x00).str("000000000000000000"
                                            "000000000000000000"
                                            "030A030A");
            } else {
                out.i32(0x94).i32(0x04).str(nullptr);  // 找不到檔案
            }
            break;
        }
        case SIGNAL_STRENGTH:
            format_->signalStrength(out, registered);
            break;
        case REGISTRATION_STATE:
        case GPRS_REGISTRATION_STATE:
            out.strings({registered ? "1" : "0", "0001", "00000001", "3"});  // 3 = UMTS
            break;
        case OPERATOR:
            if (registered) out.strings({kOperator, kOperator, r_.cfg.plmn.c_str()});
            else out.strings({nullptr, nullptr, nullptr});
            break;
        case QUERY_NETWORK_SELECTION_MODE:
            out.ints({0});
            break;
        case QUERY_AVAILABLE_NETWORKS:
            // 每個 operator 的欄數由 profile 決定：HTC RILJ 要五欄
            // （long/short/numeric/status/RAT，diag 20261227-1435），
            // AOSP/Samsung 要四欄（diag 20261227-1950）；兩者 ril
            // 同版分不開，只能靠 profile 傳 operatorFields。
            if (r_.cfg.operatorFields == 5)
                out.strings({kOperator, kOperator, r_.cfg.plmn.c_str(), "current", "UMTS"});
            else
                out.strings({kOperator, kOperator, r_.cfg.plmn.c_str(), "current"});
            break;
        case OEM_HOOK_STRINGS:
            // HTC phone 反覆送 OEM hook 字串（diag 20261227-1309 全場
            // 56 次 REQUEST_NOT_SUPPORTED），網路選擇那格也走這條。
            // 回空字串陣列成功，框架當「沒有額外資訊」繼續，不再報錯。
            out.i32(0);
            break;
        case RADIO_POWER: {
            in.i32();
            bool on = in.i32() != 0;
            reply(serial, SUCCESS, out);
            if (on != radioOn_) {
                radioOn_ = on;
                if (!on) setData(false);
                unsolicited(UNSOL_RADIO_STATE_CHANGED, Parcel().i32(radioState()));
                if (on) {
                    if (format_->unsolSimStatus()) unsolicited(UNSOL_SIM_STATUS_CHANGED);
                    Parcel strength;
                    format_->signalStrength(strength, online_);
                    unsolicited(UNSOL_SIGNAL_STRENGTH, strength);
                }
                unsolicited(UNSOL_NETWORK_STATE_CHANGED);
                logf("無線電%s", on ? "開啟" : "關閉");
            }
            return;
        }
        case SETUP_DATA_CALL: {
            int count = in.i32();
            std::vector<std::string> a;
            for (int i = 0; i < count && i < 16; i++) a.push_back(in.str());
            if (a.size() > 2) apn_ = a[2];
            if (!registered) {
                error = GENERIC_FAILURE;
                break;
            }
            logf("建立資料連線，APN=%s", apn_.c_str());
            setData(true);
            format_->setupDataCall(out);
            reply(serial, SUCCESS, out);
            return;
        }
        case DEACTIVATE_DATA_CALL:
            setData(false);
            reply(serial, SUCCESS, out);
            /* 圖標刷新（diag 20261227-1836：Wi-Fi 連上 PDP 有斷、
             * 關 Wi-Fi 有恢復，但狀態列 3G 圖標不消失）。斷開後
             * 主動送 DATA_CALL_LIST_CHANGED（空清單），讓
             * DataConnectionTracker/Phone 狀態列吃到這筆斷開，
             * 不只靠 ConnectivityService 廣播。
             * 但 Donut–Honeycomb（V2/V3/V5，connectedVersion==0）不能
             * 這樣：GB 的 GsmDataConnectionTracker 收到空清單且狀態是
             * CONNECTED 就判 PDP dropped；Samsung MultiDCT 斷開後立刻
             * 重連（無退避），客體的假 rild 回覆又快，回覆佇列裡的空
             * 清單在下一次 setup 完成後才被處理，變成過期事件把新連線
             * 拆掉（diag2020：setup SUCCESS → pdpDropped → deactivate
             * 無限循環，資料面不斷開關，inet condition 一直被重置，
             * 狀態列訊號恆灰）。這世代從 DEACTIVATE 回覆本身就知道
             * 斷開，不需要這支 unsolicited；ICS+（V6）才補送。 */
            if (format_->connectedVersion() != 0) {
                Parcel list;
                format_->dataCallChanged(list, false);
                unsolicited(UNSOL_DATA_CALL_LIST_CHANGED, list);
            }
            unsolicited(UNSOL_NETWORK_STATE_CHANGED);
            return;
        case DATA_CALL_LIST:
            format_->dataCallList(out, r_.dataConnected, apn_);
            break;
        case LAST_DATA_CALL_FAIL_CAUSE:
        case LAST_CALL_FAIL_CAUSE:
            out.ints({0});
            break;
        case GET_CURRENT_CALLS:
        case GET_NEIGHBORING_CELL_IDS:
            out.i32(0);
            break;
        case GET_IMEI:
            out.str(kImei);
            break;
        case GET_IMEISV:
            out.str("01");
            break;
        case DEVICE_IDENTITY:
            out.strings({kImei, "01", "", ""});
            break;
        case BASEBAND_VERSION:
            out.str("RetroBox radiod");
            break;
        case GET_PREFERRED_NETWORK_TYPE:
        case QUERY_TTY_MODE:
        case QUERY_FACILITY_LOCK:
        case GET_MUTE:
        case QUERY_CLIP:
            out.ints({0});
            break;
        case GET_CLIR:
        case QUERY_CALL_WAITING:
            out.ints({0, 0});
            break;
        case QUERY_CALL_FORWARD_STATUS:
            out.i32(0);
            break;
        case GET_SMSC_ADDRESS:
            out.str("+000000");
            break;
        case GSM_GET_BROADCAST_CONFIG:
            out.i32(0);
            break;
        case SET_NETWORK_SELECTION_AUTOMATIC:
        case SET_NETWORK_SELECTION_MANUAL:
        case SCREEN_STATE:
        case SET_SUPP_SVC_NOTIFICATION:
        case SET_BAND_MODE:
        case SET_PREFERRED_NETWORK_TYPE:
        case SET_LOCATION_UPDATES:
        case SET_TTY_MODE:
        case SET_CLIR:
        case SET_MUTE:
        case SMS_ACKNOWLEDGE:
        case GSM_SET_BROADCAST_CONFIG:
        case GSM_BROADCAST_ACTIVATION:
        case SET_SMSC_ADDRESS:
        case REPORT_SMS_MEMORY_STATUS:
        case REPORT_STK_SERVICE_IS_RUNNING:
            break;
        case DIAL:
        case HANGUP:
        case DTMF:
        case DTMF_START:
        case DTMF_STOP:
        case SEND_SMS:
        case SEND_SMS_EXPECT_MORE:
        case SEND_USSD:
            error = GENERIC_FAILURE;  // 沒有語音與簡訊
            break;
        default:
            error = REQUEST_NOT_SUPPORTED;
            break;
    }
    debugf("RIL %d #%d → %d", request, serial, error);
    reply(serial, error, out);
}

}  // namespace rb
