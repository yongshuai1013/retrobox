// RetroBox：android::String8 的最小替身。
#pragma once
#include <stdlib.h>
#include <string.h>

namespace android {

class String8 {
public:
    String8() : mS(strdup("")) {}
    String8(const char* s) : mS(strdup(s ? s : "")) {}
    String8(const char* s, size_t n) : mS(strndup(s, n)) {}
    String8(const String8& o) : mS(strdup(o.mS)) {}
    ~String8() { free(mS); }
    String8& operator=(const String8& o) {
        if (this != &o) {
            free(mS);
            mS = strdup(o.mS);
        }
        return *this;
    }
    const char* string() const { return mS; }
    size_t length() const { return strlen(mS); }
    bool operator==(const char* s) const { return s && strcmp(mS, s) == 0; }
    bool operator==(const String8& o) const { return strcmp(mS, o.mS) == 0; }
private:
    char* mS;
};

}  // namespace android
