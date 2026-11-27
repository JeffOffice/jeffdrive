#include "platform.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace jd {

bool syncFile(const std::filesystem::path &file) {
    HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = FlushFileBuffers(h) != 0;
    CloseHandle(h);
    return ok;
}

// Windows has no way to flush a folder; the rename itself is journaled.
bool syncFolder(const std::filesystem::path &) { return true; }

}  // namespace jd
