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

}  // namespace rb
