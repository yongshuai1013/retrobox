// RetroBox：android::List 的最小替身（只需要 push_back 與順序走訪）。
#pragma once
#include "KeyedVector.h"

namespace android {

template <typename T>
class List {
public:
    class iterator {
    public:
        iterator(const Vector<T>* v, size_t i) : mV(v), mI(i) {}
        const T& operator*() const { return (*mV)[mI]; }
        iterator& operator++() { mI++; return *this; }
        bool operator!=(const iterator& o) const { return mI != o.mI; }
        bool operator==(const iterator& o) const { return mI == o.mI; }
    private:
        const Vector<T>* mV;
        size_t mI;
    };
    void push_back(const T& item) { mItems.push(item); }
    iterator begin() const { return iterator(&mItems, 0); }
    iterator end() const { return iterator(&mItems, mItems.size()); }
    size_t size() const { return mItems.size(); }
private:
    Vector<T> mItems;
};

}  // namespace android
