#include "platform.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <random>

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
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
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
        std::error_code ec;
        std::filesystem::rename(from, to, ec);
        if (ec) { why = "the file could not be put in place: " + ec.message(); return Place::Failed; }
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

}  // namespace jd
