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

FileFacts fileFacts(const std::filesystem::path &path) {
    FileFacts f;
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return f;
    if (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) f.kind = FileFacts::Link;
    else if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) f.kind = FileFacts::Folder;
    else f.kind = FileFacts::File;
    f.size = (uint64_t(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
    // FILETIME counts 100 ns steps from 1601; the difference to 1970 is a constant.
    uint64_t ticks = (uint64_t(d.ftLastWriteTime.dwHighDateTime) << 32) | d.ftLastWriteTime.dwLowDateTime;
    f.mtimeMs = int64_t(ticks / 10000) - 11644473600000LL;
    return f;  // Windows has no executable flag
}

}  // namespace jd
