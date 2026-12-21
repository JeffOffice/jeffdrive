#include "platform.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ext/stdio_filebuf.h>
#include <mutex>
#include <random>

namespace jd {

namespace {
// Every handle this file opens for a look or a move lets other programs read, write, and delete or rename the file
// meanwhile: the engine must never be the reason a user's file cannot be saved or removed.
constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
std::error_code lastError() { return std::error_code(int(GetLastError()), std::system_category()); }
// GetFileInformationByHandleEx classes (numbers from winbase.h, spelled here so that an older header cannot hide them).
constexpr int kClassBasic = 0, kClassId = 18, kClassRenameEx = 22;
struct IdInfo {  // FILE_ID_INFO
    ULONGLONG volumeSerial;
    BYTE fileId[16];
};
struct RenameInfoEx {  // FILE_RENAME_INFO_EX
    DWORD flags;       // 1 replace if it exists, 2 POSIX semantics
    HANDLE root;
    DWORD nameLength;  // in bytes
    WCHAR name[1];
};
// replaceFile() waits for any of these (Windows says access denied for a file whose delete is being finished); only the first
// two say that another program has the file open.
bool openElsewhere(DWORD e) { return e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION; }
bool busyCode(DWORD e) { return e == ERROR_ACCESS_DENIED || openElsewhere(e); }
Hold holdOfCode(DWORD e) { return openElsewhere(e) ? Hold::Open : e == ERROR_ACCESS_DENIED ? Hold::Refused : Hold::None; }
}  // namespace

static std::atomic<bool> g_durable{true};
void setDurableCalls(bool on) { g_durable = on; }
bool durableCalls() { return g_durable; }

bool syncFile(const std::filesystem::path &file) {
    if (!g_durable) return true;
    HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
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
static std::atomic<bool> g_noIdentity{false};
void setNoIdentityForTest(bool on) { g_noIdentity = on; }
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

// (It mirrors the POSIX one, with the system's own error code.)
ReadFault whyUnreadable(const std::filesystem::path &path) {
    {
        std::lock_guard<std::mutex> g(g_faultLock);
        if (g_readFault) {
            const ReadFault f = g_readFault(path);
            if (f != ReadFault::None) return f;
        }
    }
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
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
    // Ask the open file, not the folder entry: the entry can be behind (size and time are only brought up to date when
    // the last handle of a file that is being written closes), and the open file also gives the identity and change time.
    // A handle for attributes only does not take part in sharing, so a file another program holds is still looked at.
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, kShareAll, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return f;
        // Refused (a name Windows reads as a device, a policy): the entry may still tell kind, size, and time, but not
        // the identity, which stays 0 (unknown).
        WIN32_FILE_ATTRIBUTE_DATA d;
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) { f.kind = FileFacts::Unknown; return f; }
        f.kind = (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ? FileFacts::Link
                 : (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? FileFacts::Folder : FileFacts::File;
        f.size = (uint64_t(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
        f.mtimeMs = unixMsFromFileTime((uint64_t(d.ftLastWriteTime.dwHighDateTime) << 32) | d.ftLastWriteTime.dwLowDateTime);
        return f;
    }
    BY_HANDLE_FILE_INFORMATION bi;
    if (!GetFileInformationByHandle(h, &bi)) { CloseHandle(h); f.kind = FileFacts::Unknown; return f; }
    if (bi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) f.kind = FileFacts::Link;
    else if (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) f.kind = FileFacts::Folder;
    else f.kind = FileFacts::File;
    f.size = (uint64_t(bi.nFileSizeHigh) << 32) | bi.nFileSizeLow;
    f.mtimeMs = unixMsFromFileTime((uint64_t(bi.ftLastWriteTime.dwHighDateTime) << 32) | bi.ftLastWriteTime.dwLowDateTime);
    // The change time (what the system last changed about the file, a SetFileTime included) is FILE_BASIC_INFO's.
    FILE_BASIC_INFO basic;
    if (GetFileInformationByHandleEx(h, FILE_INFO_BY_HANDLE_CLASS(kClassBasic), &basic, sizeof basic) && basic.ChangeTime.QuadPart > 0)
        f.changeNs = unixNsFromFileTime(uint64_t(basic.ChangeTime.QuadPart));
    // The identity: the 128-bit one (NTFS keeps its 64-bit index in the low half, ReFS uses both), else the old 64-bit one.
    IdInfo id;
    if (GetFileInformationByHandleEx(h, FILE_INFO_BY_HANDLE_CLASS(kClassId), &id, sizeof id)) {
        uint64_t lo = 0, hi = 0;
        std::memcpy(&lo, id.fileId, 8);
        std::memcpy(&hi, id.fileId + 8, 8);
        f.inode = fileIdentity(uint64_t(id.volumeSerial), lo, hi);
    } else {
        f.inode = fileIdentity(uint64_t(bi.dwVolumeSerialNumber), (uint64_t(bi.nFileIndexHigh) << 32) | bi.nFileIndexLow, 0);
    }
    CloseHandle(h);
    if (g_noIdentity) { f.changeNs = 0; f.inode = 0; }
    return f;  // Windows has no executable flag
}

bool setModifiedTime(const std::filesystem::path &file, int64_t mtimeMs) {
    HANDLE h = CreateFileW(file.c_str(), FILE_WRITE_ATTRIBUTES, kShareAll, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    uint64_t ticks = fileTimeFromUnixMs(mtimeMs);
    FILETIME ft;
    ft.dwLowDateTime = DWORD(ticks & 0xFFFFFFFFu);
    ft.dwHighDateTime = DWORD(ticks >> 32);
    bool ok = SetFileTime(h, nullptr, nullptr, &ft) != 0;
    CloseHandle(h);
    return ok;
}

// Windows has no executable flag.
bool setExecutable(const std::filesystem::path &, bool) { return true; }

// A move that refuses to replace is MoveFileExW without MOVEFILE_REPLACE_EXISTING: the system's check and move are one step,
// and a name that is taken answers ERROR_FILE_EXISTS or ERROR_ALREADY_EXISTS.
MoveResult renameNoReplace(const std::filesystem::path &from, const std::filesystem::path &to) {
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH)) return MoveResult::Moved;
    return moveResultFromWinError(GetLastError());
}

bool makeHardLink(const std::filesystem::path &existing, const std::filesystem::path &link, std::error_code &ec) {
    ec.clear();
    if (CreateHardLinkW(link.c_str(), existing.c_str(), nullptr)) return true;
    ec = lastError();
    return false;
}

MoveResult renameNoReplaceOnce(const std::filesystem::path &from, const std::filesystem::path &to, Hold &hold) {
    hold = Hold::None;
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH)) return MoveResult::Moved;
    const DWORD e = GetLastError();
    hold = holdOfCode(e);
    return moveResultFromWinError(e);
}

Hold holdOf(const std::error_code &ec) {
    return ec && ec.category() == std::system_category() ? holdOfCode(DWORD(ec.value())) : Hold::None;
}

Hold holdOnFile(const std::filesystem::path &file) {
    HANDLE h = CreateFileW(file.c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return holdOfCode(GetLastError());
    CloseHandle(h);
    return Hold::None;
}

// Windows replaces a name that another program has open only if every opener allowed deleting it, and then only with the
// newer "POSIX semantics" rename (Windows 10 1709 and later, NTFS), which takes the old name away at once. Where that is
// refused (an older system, another file system), MoveFileExW does the replace. A refusal for a busy file is tried again
// for a moment: two writers replacing one name are busy for a few milliseconds, not for good.
bool replaceFile(const std::filesystem::path &from, const std::filesystem::path &to, std::error_code &ec) {
    ec.clear();
    std::error_code aec;
    const std::wstring full = std::filesystem::absolute(to, aec).make_preferred().wstring();
    for (int attempt = 0; attempt < kBusyTries; ++attempt) {
        DWORD err = ERROR_SUCCESS;
        if (!aec) {
            HANDLE h = CreateFileW(from.c_str(), DELETE | SYNCHRONIZE, kShareAll, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                std::vector<char> buf(sizeof(RenameInfoEx) + full.size() * sizeof(WCHAR));
                RenameInfoEx *ri = reinterpret_cast<RenameInfoEx *>(buf.data());
                ri->flags = 0x1 | 0x2;
                ri->root = nullptr;
                ri->nameLength = DWORD(full.size() * sizeof(WCHAR));
                std::memcpy(ri->name, full.data(), full.size() * sizeof(WCHAR));
                const BOOL ok = SetFileInformationByHandle(h, FILE_INFO_BY_HANDLE_CLASS(kClassRenameEx), ri, DWORD(buf.size()));
                err = ok ? ERROR_SUCCESS : GetLastError();
                CloseHandle(h);
                if (ok) return true;
            }
        }
        if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        const DWORD e = GetLastError();
        if (!busyCode(e) && !busyCode(err)) { ec = std::error_code(int(e), std::system_category()); return false; }
        ec = std::error_code(int(e), std::system_category());
        Sleep(kBusyPauseMs);
    }
    return false;
}

// Every file is opened with all kinds of sharing (FILE_SHARE_DELETE is the one the C and C++ libraries leave out). The handle
// becomes a C file descriptor, and libstdc++'s stdio_filebuf, which owns the descriptor, makes the stream buffer.
std::unique_ptr<std::filebuf> openFileBuf(const std::filesystem::path &path, std::ios::openmode mode) {
    const bool in = (mode & std::ios::in) != 0, out = (mode & std::ios::out) != 0, app = (mode & std::ios::app) != 0;
    const bool trunc = (mode & std::ios::trunc) != 0, bin = (mode & std::ios::binary) != 0;
    if (!in && !out && !app) return nullptr;
    DWORD access = 0, disposition = OPEN_EXISTING;
    if (in) access |= GENERIC_READ;
    if (out || app) access |= GENERIC_WRITE;
    if (app) disposition = OPEN_ALWAYS;
    else if (out && (!in || trunc)) disposition = CREATE_ALWAYS;
    HANDLE h = CreateFileW(path.c_str(), access, kShareAll, nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    const int flags = (app ? _O_APPEND : 0) | (bin ? _O_BINARY : _O_TEXT) | (!out && !app ? _O_RDONLY : 0);
    const int fd = _open_osfhandle(intptr_t(h), flags);
    if (fd < 0) { CloseHandle(h); return nullptr; }
    std::unique_ptr<__gnu_cxx::stdio_filebuf<char>> b(new __gnu_cxx::stdio_filebuf<char>(fd, mode));
    if (!b->is_open()) { _close(fd); return nullptr; }
    return std::unique_ptr<std::filebuf>(b.release());
}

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

void setFoldNamesForTest(bool) {}

bool makePrivateFolder(const std::filesystem::path &dir) {
    std::error_code ec;
    return std::filesystem::create_directory(dir, ec) && !ec;
}

void tightenPrivate(const std::filesystem::path &) {}

std::vector<std::filesystem::path> oldPrivateFolders(const std::filesystem::path &dir, const std::string &prefix, size_t hexDigits,
                                                     int64_t olderThanMs) {
    std::vector<std::filesystem::path> out;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.size() != prefix.size() + hexDigits || name.compare(0, prefix.size(), prefix) != 0) continue;
        bool hex = true;
        for (size_t i = prefix.size(); i < name.size(); ++i) hex = hex && ((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'));
        const FileFacts f = fileFacts(it->path());
        if (hex && (f.kind == FileFacts::Folder || f.kind == FileFacts::Link) && f.mtimeMs < olderThanMs) out.push_back(it->path());
    }
    return out;
}

// (Not compiled on the machine this was written on.) The same steps as the POSIX one, by path: a link is looked for at each
// step, but there is a gap between looking and writing that the descriptor-based version does not have.
namespace {
class PathFolder : public SafeFolder {
public:
    explicit PathFolder(std::filesystem::path root) : root_(std::move(root)) {}
    ~PathFolder() override { removeTemp(); }
    std::filesystem::path pathOf(const std::string &rel) override { return root_ / std::filesystem::u8path(rel); }
    FileFacts facts(const std::string &rel, std::string &why) override {
        FileFacts f;
        why.clear();
        if (!parentsFine(rel, why)) { f.kind = FileFacts::Unknown; return f; }
        return fileFacts(root_ / std::filesystem::u8path(rel));
    }
    bool makeFolders(const std::string &rel, uint64_t &made, std::string &why) override {
        std::filesystem::path at = root_;
        std::string rest = rel;
        while (!rest.empty()) {
            const size_t slash = rest.find('/');
            at /= std::filesystem::u8path(rest.substr(0, slash));
            rest = slash == std::string::npos ? std::string() : rest.substr(slash + 1);
            const FileFacts f = fileFacts(at);
            if (f.kind == FileFacts::Folder) continue;
            if (f.kind != FileFacts::Missing) { why = f.kind == FileFacts::Link ? "a folder on the way is a link" : "a file stands where a folder must go"; return false; }
            std::error_code ec;
            if (!std::filesystem::create_directory(at, ec) || ec) { why = "the folder could not be made"; return false; }
            ++made;
        }
        return true;
    }
    bool makeTemp(const std::string &name, std::string &why) override {
        std::error_code ec;
        tmp_ = root_ / name;
        std::filesystem::remove_all(tmp_, ec);
        if (!std::filesystem::create_directory(tmp_, ec) || ec) { why = "the temporary folder could not be made"; return false; }
        return true;
    }
    bool removeTemp() override {
        if (tmp_.empty()) return true;
        std::error_code ec;
        std::filesystem::remove_all(tmp_, ec);
        return !std::filesystem::exists(tmp_, ec);
    }
    bool newTempFile(std::string &name, std::filesystem::path &path, std::string &why) override {
        std::random_device rd;
        char buf[40];
        std::snprintf(buf, sizeof buf, "f%08x%08x%08x", unsigned(rd()), unsigned(rd()), unsigned(rd()));
        name = buf;
        path = tmp_ / name;
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, kShareAll, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) { why = "a temporary file could not be made"; return false; }
        CloseHandle(h);
        return true;
    }
    void dropTempFile(const std::string &name) override {
        std::error_code ec;
        std::filesystem::remove(tmp_ / name, ec);
    }
    bool finishTempFile(const std::string &name, int64_t mtimeMs, bool, std::string &why) override {
        const std::filesystem::path f = tmp_ / name;
        if (!setModifiedTime(f, mtimeMs)) { why = "the file's time could not be set"; return false; }
        if (!syncFile(f)) { why = "the disk would not save the file"; return false; }
        return true;
    }
    Place place(const std::string &name, const std::string &rel, uint64_t replaces, std::string &why) override {
        if (!parentsFine(rel, why)) return Place::Failed;
        const std::filesystem::path to = root_ / std::filesystem::u8path(rel), from = tmp_ / name;
        const FileFacts now = fileFacts(to);
        if (replaces == 0 ? now.kind != FileFacts::Missing : (now.kind != FileFacts::File || now.inode != replaces)) return Place::Taken;
        // Nothing there: the move itself refuses to replace, so a file made at the name a moment ago is never lost. A file
        // there that is still the one that was looked at is replaced, even if a program has it open.
        std::error_code ec;
        if (replaces == 0) {
            const MoveResult m = renameNoReplace(from, to);
            if (m == MoveResult::Exists) return Place::Taken;
            if (m != MoveResult::Moved) { why = "the file could not be put in place"; return Place::Failed; }
        } else if (!replaceFile(from, to, ec)) {
            why = "the file could not be put in place: " + ec.message();
            return Place::Failed;
        }
        syncFolder(to.parent_path());
        return Place::Placed;
    }
    bool setFacts(const std::string &rel, int64_t mtimeMs, bool, std::string &why) override {
        if (!parentsFine(rel, why)) return false;
        if (!setModifiedTime(root_ / std::filesystem::u8path(rel), mtimeMs)) { why = "the file's time could not be set"; return false; }
        return true;
    }

private:
    bool parentsFine(const std::string &rel, std::string &why) {
        std::filesystem::path at = root_;
        std::string rest = rel;
        for (size_t slash = rest.find('/'); slash != std::string::npos; slash = rest.find('/')) {
            at /= std::filesystem::u8path(rest.substr(0, slash));
            rest.erase(0, slash + 1);
            const FileFacts f = fileFacts(at);
            if (f.kind == FileFacts::Missing) return true;
            if (f.kind == FileFacts::Link) { why = "a folder on the way is a link"; return false; }
            if (f.kind != FileFacts::Folder) { why = "a file stands where a folder must go"; return false; }
        }
        return true;
    }
    std::filesystem::path root_, tmp_;
};
}  // namespace

std::unique_ptr<SafeFolder> SafeFolder::open(const std::filesystem::path &root, std::string &why) {
    const FileFacts f = fileFacts(root);
    if (f.kind != FileFacts::Folder) { why = "the destination is not a folder"; return nullptr; }
    return std::unique_ptr<SafeFolder>(new PathFolder(root));
}

// GetTickCount64 counts sleep and hibernation (QueryUnbiasedInterruptTime does not), at about 15 ms steps: enough for hours and minutes.
static std::atomic<int64_t (*)()> g_testClock{nullptr};
void setAwakeClockForTest(int64_t (*clock)()) { g_testClock = clock; }
int64_t awakeAndAsleepMs() {
    if (auto *c = g_testClock.load()) return c();
    return int64_t(GetTickCount64());
}

}  // namespace jd
