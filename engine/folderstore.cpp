#include "folderstore.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <random>
#ifndef _WIN32
#include <sys/stat.h>
#endif
#include "platform.h"

namespace jd {
namespace fs = std::filesystem;

namespace {

Status ioError(const std::string &what, const std::error_code &ec = {}) {
    return Status::error(Status::IoError, ec ? what + ": " + ec.message() : what);
}
Status badKey() { return Status::error(Status::InvalidKey, "invalid key"); }

std::string uniqueName() {
    static const uint64_t start = (uint64_t(std::random_device{}()) << 32) ^ std::random_device{}() ^
                                  uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    static std::atomic<uint64_t> counter{0};
    return std::to_string(start) + "-" + std::to_string(counter++);
}

// The file's modification time in whole seconds since 1970, kNoTime when it cannot be read.
int64_t modifiedSeconds(const fs::path &p) {
#ifdef _WIN32
    std::error_code ec;
    const auto ft = fs::last_write_time(p, ec);
    if (ec) return kNoTime;
    const auto sys = std::chrono::system_clock::now() + (ft - fs::file_time_type::clock::now());
    return int64_t(std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count());
#else
    struct stat st;
    if (::stat(p.c_str(), &st) != 0) return kNoTime;
#ifdef __APPLE__
    return int64_t(st.st_mtimespec.tv_sec);
#else
    return int64_t(st.st_mtim.tv_sec);
#endif
#endif
}

}  // namespace

FolderStore::FolderStore(fs::path root) : root_(std::move(root)) {}

Result<int64_t> FolderStore::serviceTime() {
    if (!clock_) return ObjectStore::serviceTime();
    Result<int64_t> r;
    r.value = clock_();
    return r;
}

bool FolderStore::keyIsValid(const std::string &key) {
    if (key.empty() || key.size() > kMaxKeyLength) return false;
    size_t start = 0;
    bool first = true;
    while (start <= key.size()) {
        size_t end = key.find('/', start);
        if (end == std::string::npos) end = key.size();
        std::string part = key.substr(start, end - start);
        if (part.empty() || part == "." || part == "..") return false;
        // Windows silently drops trailing dots and spaces, which would let
        // two different keys name one file there.
        if (part.back() == '.' || part.back() == ' ') return false;
        if (first && part == kTempDir) return false;
        first = false;
        start = end + 1;
    }
    for (unsigned char c : key)
        if (c < 0x20 || c == 0x7f || c == '\\' || c == ':') return false;
    return true;
}

fs::path FolderStore::pathFor(const std::string &key) const { return root_ / fs::path(key); }

Status FolderStore::put(const std::string &key, const Bytes &data) { return store(key, data, false); }

Status FolderStore::putIfAbsent(const std::string &key, const Bytes &data) { return store(key, data, true); }

Status FolderStore::store(const std::string &key, const Bytes &data, bool noReplace) {
    if (!keyIsValid(key)) return badKey();
    std::error_code ec;
    fs::path tmpDir = root_ / kTempDir;
    fs::create_directories(tmpDir, ec);
    if (ec) return ioError("cannot create temp folder", ec);
    fs::path tmp = tmpDir / uniqueName();
    {
        OFile out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return ioError("cannot create temp file");
        if (!data.empty()) out.write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));
        out.flush();
        if (!out) {
            out.close();
            fs::remove(tmp, ec);
            return ioError("write failed");
        }
    }
    if (!syncFile(tmp)) {
        fs::remove(tmp, ec);
        return ioError("cannot sync temp file");
    }
    fs::path dest = pathFor(key);
    fs::create_directories(dest.parent_path(), ec);
    if (ec) {
        fs::remove(tmp, ec);
        return ioError("cannot create folder for key", ec);
    }
    // Rename replaces an existing object in one step; a reader sees the old
    // object or the new one, and a killed program leaves only the temp file.
    if (noReplace) {
        // The check and the move are one step of the system; where it has no
        // such step (the Windows build, for now) a plain rename would replace
        // silently, so the check comes first and only the gap is wider.
        MoveResult m = renameNoReplace(tmp, dest);
        if (m == MoveResult::NotSupported) {
            std::error_code ec3;
            if (fs::is_regular_file(dest, ec3)) m = MoveResult::Exists;
            else {
                m = replaceFile(tmp, dest, ec) ? MoveResult::Moved : MoveResult::Failed;
            }
        }
        if (m == MoveResult::Exists) {
            fs::remove(tmp, ec);
            return Status::error(Status::Exists, "object exists");
        }
        if (m == MoveResult::Failed) {
            fs::remove(tmp, ec);
            return ioError("rename failed");
        }
        syncFolder(dest.parent_path());
        return Status::good();
    }
    if (!replaceFile(tmp, dest, ec)) {
        std::error_code ec2;
        fs::remove(tmp, ec2);
        return ioError("rename failed", ec);
    }
    syncFolder(dest.parent_path());
    return Status::good();
}

Result<Bytes> FolderStore::get(const std::string &key) {
    return getRange(key, 0, UINT64_MAX);
}

Result<Bytes> FolderStore::getRange(const std::string &key, uint64_t offset, uint64_t length) {
    Result<Bytes> r;
    if (!keyIsValid(key)) { r.status = badKey(); return r; }
    fs::path p = pathFor(key);
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) {
        r.status = Status::error(Status::NotFound, "no such object");
        return r;
    }
    uint64_t size = fs::file_size(p, ec);
    if (ec) { r.status = ioError("cannot get size", ec); return r; }
    if (offset >= size || length == 0) return r;
    uint64_t n = std::min(length, size - offset);
    IFile in(p, std::ios::binary);
    if (!in) { r.status = ioError("cannot open object"); return r; }
    in.seekg(std::streamoff(offset));
    r.value.resize(size_t(n));
    in.read(reinterpret_cast<char *>(r.value.data()), std::streamsize(n));
    if (uint64_t(in.gcount()) != n) {
        r.value.clear();
        r.status = ioError("short read");
    }
    return r;
}

Result<Tail> FolderStore::getTail(const std::string &key, uint64_t length) {
    Result<Tail> r;
    if (!keyIsValid(key)) { r.status = badKey(); return r; }
    fs::path p = pathFor(key);
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) {
        r.status = Status::error(Status::NotFound, "no such object");
        return r;
    }
    uint64_t size = fs::file_size(p, ec);
    if (ec) { r.status = ioError("cannot get size", ec); return r; }
    r.value.objectSize = size;
    uint64_t n = std::min(length, size);
    if (n == 0) return r;
    IFile in(p, std::ios::binary);
    if (!in) { r.status = ioError("cannot open object"); return r; }
    in.seekg(std::streamoff(size - n));
    r.value.bytes.resize(size_t(n));
    in.read(reinterpret_cast<char *>(r.value.bytes.data()), std::streamsize(n));
    if (uint64_t(in.gcount()) != n) {
        r.value = Tail();
        r.status = ioError("short read");
    }
    return r;
}

Result<bool> FolderStore::exists(const std::string &key) {
    Result<bool> r;
    if (!keyIsValid(key)) { r.status = badKey(); return r; }
    std::error_code ec;
    r.value = fs::is_regular_file(pathFor(key), ec);
    return r;
}

Result<std::vector<std::string>> FolderStore::list(const std::string &prefix, const std::string &startAfter,
                                                   size_t limit) {
    Result<std::vector<std::string>> r;
    auto t = listTimed(prefix, startAfter, limit);
    r.status = t.status;
    for (ListedObject &o : t.value) r.value.push_back(std::move(o.key));
    return r;
}

Result<std::vector<ListedObject>> FolderStore::listTimed(const std::string &prefix, const std::string &startAfter,
                                                         size_t limit) {
    Result<std::vector<ListedObject>> r;
    std::error_code ec;
    if (limit == 0 || !fs::is_directory(root_, ec)) return r;
    fs::recursive_directory_iterator it(root_, ec), end;
    if (ec) { r.status = ioError("cannot list", ec); return r; }
    for (; it != end; it.increment(ec)) {
        if (ec) { r.status = ioError("cannot list", ec); r.value.clear(); return r; }
        if (it.depth() == 0 && it->path().filename() == kTempDir) {
            it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        std::string key = fs::relative(it->path(), root_).generic_string();
        if (key.compare(0, prefix.size(), prefix) != 0) continue;
        if (!startAfter.empty() && key <= startAfter) continue;
        r.value.push_back({std::move(key), modifiedSeconds(it->path())});
    }
    std::sort(r.value.begin(), r.value.end(), [](const ListedObject &a, const ListedObject &b) { return a.key < b.key; });
    if (r.value.size() > limit) r.value.resize(limit);
    return r;
}

Result<std::vector<std::string>> FolderStore::listFolders(const std::string &prefix, size_t limit) {
    Result<std::vector<std::string>> r;
    auto keys = list(prefix, "", SIZE_MAX);
    r.status = keys.status;
    if (keys.ok()) r.value = foldersIn(prefix, keys.value, limit);
    return r;
}

Status FolderStore::remove(const std::string &key) {
    if (!keyIsValid(key)) return badKey();
    std::error_code ec;
    fs::remove(pathFor(key), ec);
    if (ec) return ioError("cannot remove", ec);
    return Status::good();
}

}  // namespace jd
