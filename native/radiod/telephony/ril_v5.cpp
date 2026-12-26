// SPDX-License-Identifier: GPL-2.0-or-later
//
// RIL v5（Android 3.x）：和 v3 相同，但 SETUP_DATA_CALL 要附上 DNS 與閘道。
// Honeycomb 的 DataConnection 拿到少於 5 個字串時會改去讀網路介面，
// 客體裡讀不到介面，電話程序就會因 NullPointerException 一直重啟
// （依 3.0 韌體的 framework.jar 反組譯結果）。
#include "ril_v3.h"

namespace rb {

namespace {

struct RilV5 : RilV3 {
    void setupDataCall(Parcel& out) const override {
        out.strings({"1", "rmnet0", kRilDataAddress, kRilDataDns, kRilDataGateway});
    }
};

}  // namespace

std::unique_ptr<RilFormat> makeRilV5() { return std::make_unique<RilV5>(); }

}  // namespace rb
