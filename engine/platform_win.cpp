#include "platform.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <mutex>

namespace jd {

static std::atomic<bool> g_durable{true};
void setDurableCalls(bool on) { g_durable = on; }
bool durableCalls() { return g_durable; }

bool syncFile(const std::filesystem::path &file) {
    if (!g_durable) return true;
    HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = FlushFileBuffers(h) != 0;
    CloseHandle(h);
    return ok;
}

bool syncFiles(const std::vector<std::filesystem::path> &files) {
    bool ok = true;
    for (const auto &f : files) ok = syncFile(f) && ok;
    return ok;
}

// Windows has no way to flush a folder; the rename itself is journaled.
bool syncFolder(const std::filesystem::path &) { return true; }

static std::mutex g_faultLock;
static std::function<bool(const std::filesystem::path &)> g_fault;
void setNoExecutableFlag(bool) {}
bool hasExecutableFlag() { return false; }
void setFactsFault(std::function<bool(const std::filesystem::path &)> fault) {
    std::lock_guard<std::mutex> g(g_faultLock);
    g_fault = std::move(fault);
}

static std::function<ReadFault(const std::filesystem::path &)> g_readFault;
void setReadFault(std::function<ReadFault(const std::filesystem::path &)> fault) {
    std::lock_guard<std::mutex> g(g_faultLock);
    g_readFault = std::move(fault);
}

// (Not compiled on the machine this was written on: it mirrors the POSIX one, with the system's own error code.)
ReadFault whyUnreadable(const std::filesystem::path &path) {
    {
        std::lock_guard<std::mutex> g(g_faultLock);
        if (g_readFault) {
            const ReadFault f = g_readFault(path);
            if (f != ReadFault::None) return f;
        }
    }
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return readFaultFromWinError(GetLastError());
    CloseHandle(h);
    return ReadFault::None;
}

FileFacts fileFacts(const std::filesystem::path &path) {
    FileFacts f;
    {
        std::lock_guard<std::mutex> g(g_faultLock);
        if (g_fault && g_fault(path)) {
            f.kind = FileFacts::Unknown;
            return f;
        }
    }
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) {
        const DWORD e = GetLastError();
        if (e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND) f.kind = FileFacts::Unknown;
        return f;
    }
    if (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) f.kind = FileFacts::Link;
    else if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) f.kind = FileFacts::Folder;
    else f.kind = FileFacts::File;
    f.size = (uint64_t(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
    // FILETIME counts 100 ns steps from 1601; the difference to 1970 is a constant.
    uint64_t ticks = (uint64_t(d.ftLastWriteTime.dwHighDateTime) << 32) | d.ftLastWriteTime.dwLowDateTime;
    f.mtimeMs = int64_t(ticks / 10000) - 11644473600000LL;
    return f;  // Windows has no executable flag
}

bool setModifiedTime(const std::filesystem::path &file, int64_t mtimeMs) {
    HANDLE h = CreateFileW(file.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    uint64_t ticks = uint64_t(mtimeMs + 11644473600000LL) * 10000;
    FILETIME ft;
    ft.dwLowDateTime = DWORD(ticks & 0xFFFFFFFFu);
    ft.dwHighDateTime = DWORD(ticks >> 32);
    bool ok = SetFileTime(h, nullptr, nullptr, &ft) != 0;
    CloseHandle(h);
    return ok;
}

// Windows has no executable flag.
bool setExecutable(const std::filesystem::path &, bool) { return true; }

// NOT DONE FOR THIS SYSTEM YET: a move that refuses to replace is MoveFileExW without
// MOVEFILE_REPLACE_EXISTING, to be written and tried at the Windows port. Until then the
// engine keeps its older behavior here (one last look, then a plain rename).
MoveResult renameNoReplace(const std::filesystem::path &, const std::filesystem::path &) { return MoveResult::NotSupported; }

FreeSpace freeSpace(const std::filesystem::path &path) {
    FreeSpace out;
    std::error_code ec;
    const std::filesystem::space_info info = std::filesystem::space(path, ec);
    if (ec) return out;
    out.known = true;
    out.available = uint64_t(info.available);
    out.total = uint64_t(info.capacity);
    return out;
}

}  // namespace jd
