#include "platform.h"
#include <fcntl.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#ifdef __APPLE__
#include <stdio.h>
#endif
#include <sys/stat.h>
#include <unistd.h>
#include <atomic>
#include <cerrno>
#include <mutex>
#include <set>

namespace jd {

static std::atomic<bool> g_durable{true};
void setDurableCalls(bool on) { g_durable = on; }
bool durableCalls() { return g_durable; }

static bool syncPath(const std::filesystem::path &p, int flags) {
    int fd = ::open(p.c_str(), flags);
    if (fd < 0) return false;
    bool ok = ::fsync(fd) == 0;
    ::close(fd);
    return ok;
}

bool syncFile(const std::filesystem::path &file) { return !g_durable || syncPath(file, O_RDONLY); }
bool syncFiles(const std::vector<std::filesystem::path> &files) {
    if (files.empty() || !g_durable) return true;
#ifdef __linux__
    // One syncfs per file system; a file that is somewhere odd falls back to its own fsync.
    std::set<dev_t> done;
    bool all = true;
    for (const auto &f : files) {
        struct stat st;
        if (::stat(f.c_str(), &st) != 0) { all = false; break; }
        if (done.count(st.st_dev)) continue;
        int fd = ::open(f.c_str(), O_RDONLY);
        if (fd < 0) { all = false; break; }
        bool ok = ::syncfs(fd) == 0;
        ::close(fd);
        if (!ok) { all = false; break; }
        done.insert(st.st_dev);
    }
    if (all) return true;
#endif
    bool ok = true;
    for (const auto &f : files) ok = syncFile(f) && ok;
    return ok;
}
bool syncFolder(const std::filesystem::path &dir) { return !g_durable || syncPath(dir, O_RDONLY); }

static std::atomic<bool> g_noExec{false};
static std::mutex g_faultLock;
static std::function<bool(const std::filesystem::path &)> g_fault;
void setNoExecutableFlag(bool on) { g_noExec = on; }
bool hasExecutableFlag() { return !g_noExec; }
void setFactsFault(std::function<bool(const std::filesystem::path &)> fault) {
    std::lock_guard<std::mutex> g(g_faultLock);
    g_fault = std::move(fault);
}

static std::function<ReadFault(const std::filesystem::path &)> g_readFault;
void setReadFault(std::function<ReadFault(const std::filesystem::path &)> fault) {
    std::lock_guard<std::mutex> g(g_faultLock);
    g_readFault = std::move(fault);
}

ReadFault whyUnreadable(const std::filesystem::path &path) {
    {
        std::lock_guard<std::mutex> g(g_faultLock);
        if (g_readFault) {
            const ReadFault f = g_readFault(path);
            if (f != ReadFault::None) return f;
        }
    }
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
    if (fd < 0) return readFaultFromErrno(errno);
    ::close(fd);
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
    struct stat st;
    if (::lstat(path.c_str(), &st) != 0) {
        // Only "there is no such name" is Missing; any other refusal is not an answer.
        if (errno != ENOENT && errno != ENOTDIR) f.kind = FileFacts::Unknown;
        return f;
    }
    if (S_ISREG(st.st_mode)) f.kind = FileFacts::File;
    else if (S_ISDIR(st.st_mode)) f.kind = FileFacts::Folder;
    else if (S_ISLNK(st.st_mode)) f.kind = FileFacts::Link;
    else f.kind = FileFacts::Other;
    f.size = uint64_t(st.st_size);
    f.mtimeMs = int64_t(st.st_mtim.tv_sec) * 1000 + int64_t(st.st_mtim.tv_nsec / 1000000);
    f.executable = !g_noExec && (st.st_mode & S_IXUSR) != 0;
    f.changeNs = int64_t(st.st_ctim.tv_sec) * 1000000000LL + int64_t(st.st_ctim.tv_nsec);
    f.inode = uint64_t(st.st_ino);
    return f;
}

MoveResult renameNoReplace(const std::filesystem::path &from, const std::filesystem::path &to) {
#if defined(__linux__)
    // The kernel call that refuses to replace. A file system that lacks it (or an old
    // kernel) answers ENOSYS or EINVAL, and the link below does the same job in two steps.
    if (::syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), 1u /* RENAME_NOREPLACE */) == 0)
        return MoveResult::Moved;
    if (errno == EEXIST) return MoveResult::Exists;
    if (errno != ENOSYS && errno != EINVAL) return MoveResult::Failed;
#elif defined(__APPLE__)
    // Written for the macOS port; not built or run on the machines that build this.
    if (::renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0) return MoveResult::Moved;
    if (errno == EEXIST) return MoveResult::Exists;
    if (errno != ENOTSUP && errno != EINVAL) return MoveResult::Failed;
#endif
    // link() fails if the name is taken; only then is the old name removed. A stop between
    // the two leaves the file under both names, never under neither.
    if (::link(from.c_str(), to.c_str()) != 0) return errno == EEXIST ? MoveResult::Exists : MoveResult::Failed;
    if (::unlink(from.c_str()) != 0) {
        ::unlink(to.c_str());
        return MoveResult::Failed;
    }
    return MoveResult::Moved;
}

bool setModifiedTime(const std::filesystem::path &file, int64_t mtimeMs) {
    struct timespec t[2];
    t[0].tv_sec = 0;
    t[0].tv_nsec = UTIME_OMIT;  // leave the access time alone
    int64_t sec = mtimeMs / 1000, rest = mtimeMs % 1000;
    if (rest < 0) { rest += 1000; --sec; }
    t[1].tv_sec = time_t(sec);
    t[1].tv_nsec = long(rest) * 1000000L;
    return ::utimensat(AT_FDCWD, file.c_str(), t, AT_SYMLINK_NOFOLLOW) == 0;
}

// The execute bit goes where the read bit already is, as a shell's chmod +x does.
bool setExecutable(const std::filesystem::path &file, bool executable) {
    if (g_noExec) return true;
    struct stat st;
    if (::lstat(file.c_str(), &st) != 0) return false;
    mode_t mode = st.st_mode & 07777, x = 0;
    if (mode & S_IRUSR) x |= S_IXUSR;
    if (mode & S_IRGRP) x |= S_IXGRP;
    if (mode & S_IROTH) x |= S_IXOTH;
    mode_t want = executable ? (mode | x) : (mode & ~mode_t(S_IXUSR | S_IXGRP | S_IXOTH));
    return want == mode || ::chmod(file.c_str(), want) == 0;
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

}  // namespace jd
