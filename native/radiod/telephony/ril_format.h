// SPDX-License-Identifier: GPL-2.0-or-later
//
// RIL 協定中隨版本不同的部分。一種格式一個檔案：
//   ril_v3.cpp  Android 1.6–2.3（及 Donut 以前的舊格式）
//   ril_v5.cpp  Android 3.x
//   ril_v6.cpp  Android 4.0 起（回報版本 6 或 7）
// 版本號由啟動設定的 [telephony] ril 決定。
#pragma once

#include <memory>
#include <string>

#include "parcel.h"

namespace rb {

/** 虛擬行動網路給客體的固定值。 */
constexpr const char* kRilDataAddress = "10.0.2.16";
constexpr const char* kRilDataDns = "10.0.2.3 10.0.2.4";
constexpr const char* kRilDataGateway = "10.0.2.2";

struct RilFormat {
    virtual ~RilFormat() = default;

    /** UNSOL_RIL_CONNECTED 回報的版本；0 = 這個版本沒有這個事件。 */
    virtual int connectedVersion() const = 0;
    /** 無線電開啟時的 RadioState 值。 */
    virtual int radioOnState() const = 0;
    virtual void simStatus(Parcel& out) const = 0;
    /** UNSOL_SIM_STATUS_CHANGED (1019) 是否存在；Donut 以前沒有。 */
    virtual bool unsolSimStatus() const { return true; }
    virtual void signalStrength(Parcel& out, bool registered) const = 0;
    /** SETUP_DATA_CALL 成功的回覆。 */
    virtual void setupDataCall(Parcel& out) const = 0;
    /** DATA_CALL_LIST 的回覆。 */
    virtual void dataCallList(Parcel& out, bool connected, const std::string& apn) const = 0;
    /** UNSOL_DATA_CALL_LIST_CHANGED 的內容（網路狀態改變時）。 */
    virtual void dataCallChanged(Parcel& out, bool connected) const = 0;
};

std::unique_ptr<RilFormat> makeRilV2();
std::unique_ptr<RilFormat> makeRilV3();
std::unique_ptr<RilFormat> makeRilV5();
std::unique_ptr<RilFormat> makeRilV6(int version);

/** [version]：5 用 v5 格式，6 以上用 v6 格式，其餘用 v3 格式。 */
inline std::unique_ptr<RilFormat> makeRilFormat(int version) {
    if (version >= 6) return makeRilV6(version);
    if (version == 5) return makeRilV5();
    return version <= 2 ? makeRilV2() : makeRilV3();
}

}  // namespace rb
