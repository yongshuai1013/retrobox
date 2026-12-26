// SPDX-License-Identifier: GPL-2.0-or-later
//
// Android Parcel 的最小子集（小端、4 位元組對齊、UTF-16 字串）。
#pragma once

#include <stdint.h>
#include <string.h>

#include <initializer_list>
#include <vector>

namespace rb {

class Parcel {
public:
    std::vector<uint8_t> data;

    Parcel& i32(int32_t v) {
        for (int i = 0; i < 4; i++) data.push_back(static_cast<uint8_t>(static_cast<uint32_t>(v) >> (8 * i)));
        return *this;
    }
    Parcel& str(const char* s) {
        if (!s) return i32(-1);
        size_t n = strlen(s);
        i32(n);
        for (size_t i = 0; i <= n; i++) {
            data.push_back(i < n ? s[i] : 0);
            data.push_back(0);
        }
        while (data.size() % 4) data.push_back(0);
        return *this;
    }
    Parcel& strings(std::initializer_list<const char*> list) {
        i32(list.size());
        for (auto s : list) str(s);
        return *this;
    }
    Parcel& ints(std::initializer_list<int32_t> list) {
        i32(list.size());
        for (auto v : list) i32(v);
        return *this;
    }
};

}  // namespace rb
