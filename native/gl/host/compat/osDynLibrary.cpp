// RetroBox：解碼器一律用我們提供的 getProc 查函式，這兩個不會被呼叫。
#include "osDynLibrary.h"

namespace osUtils {
dynLibrary* dynLibrary::open(const char*) { return nullptr; }
dynLibrary::dynLibrary() : m_lib(nullptr) {}
dynLibrary::~dynLibrary() {}
dynFuncPtr dynLibrary::findSymbol(const char*) { return nullptr; }
}  // namespace osUtils
