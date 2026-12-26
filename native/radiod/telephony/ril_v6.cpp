// SPDX-License-Identifier: GPL-2.0-or-later
//
// RIL v6 以上（Android 4.0 起）的回覆格式。v7 的格式依 4.1.2 韌體的
// RIL.java 反組譯結果；更新的框架依 UNSOL_RIL_CONNECTED 回報的版本解析。
#include "ril_format.h"

namespace rb {

namespace {

struct RilV6 : RilFormat {
    explicit RilV6(int version) : version_(version) {}

    int connectedVersion() const override { return version_; }
    int radioOnState() const override { return 10; }  // RADIO_ON

    void simStatus(Parcel& out) const override {
        out.i32(1)    // CARDSTATE_PRESENT
            .i32(0)   // universal PIN
            .i32(0)   // GSM/UMTS app index
            .i32(-1)  // CDMA app index
            .i32(-1)  // IMS app index
            .i32(1)   // applications
            .i32(1)   // APPTYPE_SIM
            .i32(5)   // APPSTATE_READY
            .i32(2)   // PERSOSUBSTATE_READY
            .str("")
            .str("RetroBox")
            .i32(0)   // pin1_replaced
            .i32(3)   // PIN 已停用
            .i32(0);
    }

    /** GSM、CDMA／EVDO 七個整數，再加五個 LTE 欄位（無效值）。 */
    void signalStrength(Parcel& out, bool registered) const override {
        for (int v : {registered ? 20 : 0, 99, -1, -1, -1, -1, -1}) out.i32(v);
        for (int v : {99, 0x7fffffff, 0x7fffffff, 0x7fffffff, 0x7fffffff}) out.i32(v);
    }

    void setupDataCall(Parcel& out) const override { dataCalls(out, true); }
    void dataCallList(Parcel& out, bool connected, const std::string&) const override { dataCalls(out, connected); }
    void dataCallChanged(Parcel& out, bool connected) const override { dataCalls(out, connected); }

private:
    /** 版本、筆數，每筆含位址、DNS 與閘道。 */
    void dataCalls(Parcel& out, bool connected) const {
        out.i32(version_).i32(connected ? 1 : 0);
        if (!connected) return;
        out.i32(0)       // status：沒有錯誤
            .i32(-1)     // suggestedRetryTime
            .i32(1)      // cid
            .i32(2)      // active：實體連線中
            .str("IP")
            .str("rmnet0")
            .str((std::string(kRilDataAddress) + "/24").c_str())
            .str(kRilDataDns)
            .str(kRilDataGateway);
    }

    int version_;
};

}  // namespace

std::unique_ptr<RilFormat> makeRilV6(int version) { return std::make_unique<RilV6>(version); }

}  // namespace rb
