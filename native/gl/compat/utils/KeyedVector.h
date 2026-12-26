// RetroBox：取代 Android 私有的 libutils 容器（各版本 ABI 不同），
// 只實作 emugl 客體函式庫用到的部分，介面行為和 AOSP 相同。
#pragma once
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include "rb_new.h"

namespace android {

template <typename T>
class Vector {
public:
    Vector() : mData(NULL), mSize(0), mCap(0) {}
    Vector(const Vector& o) : mData(NULL), mSize(0), mCap(0) { *this = o; }
    ~Vector() { clear(); free(mData); }
    Vector& operator=(const Vector& o) {
        if (this == &o) return *this;
        clear();
        for (size_t i = 0; i < o.mSize; i++) insertAt(o.mData[i], mSize, 1);
        return *this;
    }
    size_t size() const { return mSize; }
    bool isEmpty() const { return mSize == 0; }
    const T& operator[](size_t i) const { return mData[i]; }
    const T& itemAt(size_t i) const { return mData[i]; }
    T& editItemAt(size_t i) { return mData[i]; }
    ssize_t insertAt(const T& item, size_t index, size_t count = 1) {
        if (index > mSize) return -1;
        T copy(item);
        reserve(mSize + count);
        // T 只有整數、指標與簡單物件：位元搬移即可。
        memmove(static_cast<void*>(mData + index + count), static_cast<void*>(mData + index),
                (mSize - index) * sizeof(T));
        for (size_t i = 0; i < count; i++) new (mData + index + i) T(copy);
        mSize += count;
        return (ssize_t)index;
    }
    ssize_t add(const T& item) { return insertAt(item, mSize, 1); }
    void push(const T& item) { insertAt(item, mSize, 1); }
    ssize_t removeItemsAt(size_t index, size_t count = 1) {
        if (index + count > mSize) return -1;
        for (size_t i = index; i < index + count; i++) mData[i].~T();
        memmove(static_cast<void*>(mData + index), static_cast<void*>(mData + index + count),
                (mSize - index - count) * sizeof(T));
        mSize -= count;
        return (ssize_t)index;
    }
    ssize_t removeAt(size_t index) { return removeItemsAt(index, 1); }
    void clear() {
        for (size_t i = 0; i < mSize; i++) mData[i].~T();
        mSize = 0;
    }
private:
    void reserve(size_t n) {
        if (n <= mCap) return;
        size_t cap = mCap ? mCap * 2 : 8;
        while (cap < n) cap *= 2;
        mData = static_cast<T*>(realloc(static_cast<void*>(mData), cap * sizeof(T)));
        if (!mData) abort();
        mCap = cap;
    }
    T* mData;
    size_t mSize, mCap;
};

/** 依鍵排序的對照表。 */
template <typename K, typename V>
class KeyedVector {
public:
    size_t size() const { return mKeys.size(); }
    void clear() {
        mKeys.clear();
        mValues.clear();
    }
    ssize_t indexOfKey(const K& key) const {
        size_t lo = 0, hi = mKeys.size();
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (mKeys[mid] < key) lo = mid + 1;
            else hi = mid;
        }
        return lo < mKeys.size() && !(key < mKeys[lo]) ? (ssize_t)lo : -2; // NAME_NOT_FOUND
    }
    const V& valueFor(const K& key) const {
        ssize_t i = indexOfKey(key);
        if (i < 0) abort();
        return mValues[i];
    }
    const V& valueAt(size_t i) const { return mValues[i]; }
    const K& keyAt(size_t i) const { return mKeys[i]; }
    ssize_t add(const K& key, const V& value) {
        ssize_t i = indexOfKey(key);
        if (i >= 0) {
            mValues.editItemAt(i) = value;
            return i;
        }
        size_t lo = 0, hi = mKeys.size();
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (mKeys[mid] < key) lo = mid + 1;
            else hi = mid;
        }
        mKeys.insertAt(key, lo, 1);
        mValues.insertAt(value, lo, 1);
        return (ssize_t)lo;
    }
    ssize_t replaceValueFor(const K& key, const V& value) { return add(key, value); }
    ssize_t removeItem(const K& key) {
        ssize_t i = indexOfKey(key);
        if (i >= 0) removeItemsAt(i);
        return i;
    }
    ssize_t removeItemsAt(size_t i, size_t count = 1) {
        mKeys.removeItemsAt(i, count);
        return mValues.removeItemsAt(i, count);
    }
private:
    Vector<K> mKeys;
    Vector<V> mValues;
};

template <typename K, typename V>
class DefaultKeyedVector : public KeyedVector<K, V> {
public:
    DefaultKeyedVector(const V& def = V()) : mDefault(def) {}
    const V& valueFor(const K& key) const {
        ssize_t i = this->indexOfKey(key);
        return i >= 0 ? this->valueAt(i) : mDefault;
    }
private:
    V mDefault;
};

}  // namespace android
