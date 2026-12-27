// SPDX-License-Identifier: GPL-2.0-or-later
//
// RIL v3 的回覆格式；v5 沿用其中大部分。
#pragma once

#include "ril_format.h"

namespace rb {

struct RilV3 : RilFormat {
    int connectedVersion() const override { return 0; }
    int radioOnState() const override { return 4; }  // RADIO_SIM_READY

    void simStatus(Parcel& out) const override;
    void signalStrength(Parcel& out, bool registered) const override;
    void setupDataCall(Parcel& out) const override;
    void dataCallList(Parcel& out, bool connected, const std::string& apn) const override;
    void dataCallChanged(Parcel& out, bool connected) const override;
};

/** Donut（1.6）以前：GET_SIM_STATUS 回單一 RIL_SIM_* 整數
 * （responseInts 形狀），不是 RIL_CardStatus；1019 事件不存在。
 * 1.1 實測把 CardStatus 首欄 1 當陣列長度、次欄 0 讀成
 * SIM_ABSENT，鎖屏卡 No SIM。訊號強度同為長度前綴整數陣列。 */
struct RilV2 : RilV3 {
    bool unsolSimStatus() const override { return false; }
    void simStatus(Parcel& out) const override;
    void signalStrength(Parcel& out, bool registered) const override;
};

}  // namespace rb
