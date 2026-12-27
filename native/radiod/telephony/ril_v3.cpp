// SPDX-License-Identifier: GPL-2.0-or-later
//
// RIL v3（Android 1.6–2.3）的回覆格式；Donut 以前舊格式在檔尾。
#include "ril_v3.h"

namespace rb {

void RilV3::simStatus(Parcel& out) const {
    out.i32(1)    // CARDSTATE_PRESENT
        .i32(0)   // universal PIN
        .i32(0)   // GSM/UMTS app index
        .i32(-1)  // CDMA app index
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

/** GSM、CDMA／EVDO 七個整數。 */
void RilV3::signalStrength(Parcel& out, bool registered) const {
    for (int v : {registered ? 20 : 0, 99, -1, -1, -1, -1, -1}) out.i32(v);
}

void RilV3::setupDataCall(Parcel& out) const { out.strings({"1", "rmnet0", kRilDataAddress}); }

void RilV3::dataCallList(Parcel& out, bool connected, const std::string& apn) const {
    if (connected) out.i32(1).i32(1).i32(2).str("IP").str(apn.c_str()).str(kRilDataAddress);
    else out.i32(0);
}

void RilV3::dataCallChanged(Parcel& out, bool) const { out.i32(0); }

void RilV2::simStatus(Parcel& out) const { out.ints({2}); }  // RIL_SIM_READY

void RilV2::signalStrength(Parcel& out, bool registered) const {
    out.ints({registered ? 20 : 0, 99, -1, -1, -1, -1, -1});
}

std::unique_ptr<RilFormat> makeRilV2() { return std::make_unique<RilV2>(); }
std::unique_ptr<RilFormat> makeRilV3() { return std::make_unique<RilV3>(); }

}  // namespace rb
