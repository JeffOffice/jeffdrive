#include "platform.h"
#include <ctime>
#include <fcntl.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#ifdef __APPLE__
#include <mach/mach_time.h>
#include <stdio.h>
#endif
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <set>

// macOS spells the nanosecond file times st_mtimespec and st_ctimespec.
#ifdef __APPLE__
#define JD_ST_MTIM st_mtimespec
#define JD_ST_CTIM st_ctimespec
#else
#define JD_ST_MTIM st_mtim
#define JD_ST_CTIM st_ctim
#endif

namespace jd {

static std::atomic<bool> g_durable{true};
void setDurableCalls(bool on) { g_durable = on; }
bool durableCalls() { return g_durable; }

// macOS's fsync does not push the data out of the drive's own cache; F_FULLFSYNC does. A file system
// that cannot do it (some network and FAT volumes) says so, and then plain fsync is the best there is.
static int syncFd(int fd) {
#ifdef __APPLE__
    if (::fcntl(fd, F_FULLFSYNC) == 0) return 0;
#endif
    return ::fsync(fd);
}

static bool syncPath(const std::filesystem::path &p, int flags) {
    int fd = ::open(p.c_str(), flags);
    if (fd < 0) return false;
    bool ok = syncFd(fd) == 0;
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
static std::atomic<bool> g_noIdentity{false};
void setNoIdentityForTest(bool on) { g_noIdentity = on; }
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
    f.mtimeMs = int64_t(st.JD_ST_MTIM.tv_sec) * 1000 + int64_t(st.JD_ST_MTIM.tv_nsec / 1000000);
    f.executable = !g_noExec && (st.st_mode & S_IXUSR) != 0;
    if (!g_noIdentity) {
        f.changeNs = int64_t(st.JD_ST_CTIM.tv_sec) * 1000000000LL + int64_t(st.JD_ST_CTIM.tv_nsec);
        f.inode = uint64_t(st.st_ino);
    }
    return f;
}

bool replaceFile(const std::filesystem::path &from, const std::filesystem::path &to, std::error_code &ec) {
    std::filesystem::rename(from, to, ec);  // rename(2) replaces in one step, whoever has the old file open
    return !ec;
}

MoveResult renameNoReplaceOnce(const std::filesystem::path &from, const std::filesystem::path &to, Hold &hold) {
    hold = Hold::None;  // a file held open never stops a rename here
    return renameNoReplace(from, to);
}

Hold holdOf(const std::error_code &ec) {
    return ec && ec.category() == std::generic_category() && (ec.value() == EBUSY || ec.value() == ETXTBSY) ? Hold::Open : Hold::None;
}

Hold holdOnFile(const std::filesystem::path &) { return Hold::None; }

bool makeHardLink(const std::filesystem::path &existing, const std::filesystem::path &link, std::error_code &ec) {
    std::filesystem::create_hard_link(existing, link, ec);
    return !ec;
}

std::unique_ptr<std::filebuf> openFileBuf(const std::filesystem::path &path, std::ios::openmode mode) {
    std::unique_ptr<std::filebuf> b(new std::filebuf);
    if (!b->open(path.c_str(), mode)) return nullptr;
    return b;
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

static std::atomic<bool> g_fold{false};
void setFoldNamesForTest(bool on) { g_fold = on; }
static std::string folded(const std::string &name) {
    if (!g_fold) return name;
    std::string r = name;
    for (char &c : r)
        if (c >= 'A' && c <= 'Z') c = char(c + 32);
    return r;
}

bool makePrivateFolder(const std::filesystem::path &dir) { return ::mkdir(dir.c_str(), 0700) == 0; }

void tightenPrivate(const std::filesystem::path &dir) {
    std::error_code ec;
    ::chmod(dir.c_str(), 0700);
    for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::filesystem::file_status st = it->symlink_status(ec);
        if (ec) break;
        if (st.type() == std::filesystem::file_type::directory) ::chmod(it->path().c_str(), 0700);
        else if (st.type() == std::filesystem::file_type::regular) ::chmod(it->path().c_str(), 0600);
    }
}

std::vector<std::filesystem::path> oldPrivateFolders(const std::filesystem::path &dir, const std::string &prefix, size_t hexDigits,
                                                     int64_t olderThanMs) {
    std::vector<std::filesystem::path> out;
    DIR *d = ::opendir(dir.c_str());
    if (!d) return out;
    while (const struct dirent *e = ::readdir(d)) {
        const std::string name = e->d_name;
        if (name.size() != prefix.size() + hexDigits || name.compare(0, prefix.size(), prefix) != 0) continue;
        bool hex = true;
        for (size_t i = prefix.size(); i < name.size(); ++i) hex = hex && ((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'));
        if (!hex) continue;
        struct stat st;
        if (::fstatat(::dirfd(d), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
        if (!S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) continue;
        if (st.st_uid != ::geteuid()) continue;
        if (int64_t(st.JD_ST_MTIM.tv_sec) * 1000 + int64_t(st.JD_ST_MTIM.tv_nsec / 1000000) >= olderThanMs) continue;
        out.push_back(dir / name);
    }
    ::closedir(d);
    return out;
}

namespace {

FileFacts factsOfStat(const struct stat &st) {
    FileFacts f;
    if (S_ISREG(st.st_mode)) f.kind = FileFacts::File;
    else if (S_ISDIR(st.st_mode)) f.kind = FileFacts::Folder;
    else if (S_ISLNK(st.st_mode)) f.kind = FileFacts::Link;
    else f.kind = FileFacts::Other;
    f.size = uint64_t(st.st_size);
    f.mtimeMs = int64_t(st.JD_ST_MTIM.tv_sec) * 1000 + int64_t(st.JD_ST_MTIM.tv_nsec / 1000000);
    f.executable = !g_noExec && (st.st_mode & S_IXUSR) != 0;
    if (!g_noIdentity) {
        f.changeNs = int64_t(st.JD_ST_CTIM.tv_sec) * 1000000000LL + int64_t(st.JD_ST_CTIM.tv_nsec);
        f.inode = uint64_t(st.st_ino);
    }
    return f;
}

std::vector<std::string> splitRel(const std::string &rel) {
    std::vector<std::string> parts;
    size_t at = 0;
    for (size_t slash; (slash = rel.find('/', at)) != std::string::npos; at = slash + 1) parts.push_back(rel.substr(at, slash - at));
    if (at < rel.size()) parts.push_back(rel.substr(at));
    return parts;
}

// Removes `name` under `parent`: a folder with all it holds, a file, or a link (the link itself), never following a link.
void removeAt(int parent, const std::string &name) {
    struct stat st;
    if (::fstatat(parent, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) return;
    if (!S_ISDIR(st.st_mode)) {
        ::unlinkat(parent, name.c_str(), 0);
        return;
    }
    const int fd = ::openat(parent, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return;
    std::vector<std::string> names;
    if (DIR *d = ::fdopendir(fd)) {
        while (const struct dirent *e = ::readdir(d))
            if (std::strcmp(e->d_name, ".") != 0 && std::strcmp(e->d_name, "..") != 0) names.push_back(e->d_name);
        for (const std::string &n : names) removeAt(::dirfd(d), n);
        ::closedir(d);
    } else {
        ::close(fd);
    }
    ::unlinkat(parent, name.c_str(), AT_REMOVEDIR);
}

mode_t currentUmask() {
    static const mode_t m = []() {
        const mode_t old = ::umask(0);
        ::umask(old);
        return old;
    }();
    return m;
}

class PosixFolder : public SafeFolder {
public:
    PosixFolder(int fd, std::filesystem::path root) : root_(fd), rootPath_(std::move(root)) { currentUmask(); }
    ~PosixFolder() override {
        closeTemp();
        ::close(root_);
    }

    std::filesystem::path pathOf(const std::string &rel) override {
        std::filesystem::path p = rootPath_;
        for (const std::string &part : splitRel(rel)) p /= folded(part);
        return p;
    }

    FileFacts facts(const std::string &rel, std::string &why) override {
        FileFacts f;
        why.clear();
        const std::vector<std::string> parts = splitRel(rel);
        if (parts.empty()) { f.kind = FileFacts::Unknown; why = "no name"; return f; }
        Walk w = walk(parts, parts.size() - 1, false, nullptr);
        if (w.state == Walk::Missing) return f;
        if (w.state == Walk::Fault) { f.kind = FileFacts::Unknown; why = w.why; return f; }
        struct stat st;
        if (::fstatat(w.fd, folded(parts.back()).c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno != ENOENT && errno != ENOTDIR) f.kind = FileFacts::Unknown;
            if (f.kind == FileFacts::Unknown) why = std::strerror(errno);
        } else {
            f = factsOfStat(st);
        }
        ::close(w.fd);
        return f;
    }

    bool makeFolders(const std::string &rel, uint64_t &made, std::string &why) override {
        const std::vector<std::string> parts = splitRel(rel);
        if (parts.empty()) return true;
        Walk w = walk(parts, parts.size(), true, &made);
        if (w.state != Walk::Ok) { why = w.state == Walk::Missing ? "the folder could not be made" : w.why; return false; }
        ::close(w.fd);
        return true;
    }

    bool makeTemp(const std::string &name, std::string &why) override {
        closeTemp();
        removeAt(root_, name);
        if (::mkdirat(root_, name.c_str(), 0700) != 0) { why = std::string("the temporary folder could not be made: ") + std::strerror(errno); return false; }
        const int fd = ::openat(root_, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) { why = std::string("the temporary folder could not be opened: ") + std::strerror(errno); return false; }
        struct stat st;
        if (::fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) {
            ::close(fd);
            why = "the temporary folder is not a folder of this user";
            return false;
        }
        ::fchmod(fd, 0700);
        tmp_ = fd;
        tmpName_ = name;
        return true;
    }

    bool removeTemp() override {
        if (tmp_ < 0) return true;
        closeTemp();
        removeAt(root_, tmpName_);
        struct stat st;
        return ::fstatat(root_, tmpName_.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 && errno == ENOENT;
    }

    bool newTempFile(std::string &name, std::filesystem::path &path, std::string &why) override {
        if (tmp_ < 0) { why = "no temporary folder"; return false; }
        std::random_device rd;
        for (int attempt = 0; attempt < 8; ++attempt) {
            char buf[40];
            std::snprintf(buf, sizeof buf, "f%08x%08x%08x", unsigned(rd()), unsigned(rd()), unsigned(rd()));
            const int fd = ::openat(tmp_, buf, O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY | O_CLOEXEC, 0600);
            if (fd < 0) {
                if (errno == EEXIST) continue;
                why = std::string("a temporary file could not be made: ") + std::strerror(errno);
                return false;
            }
            ::close(fd);
            name = buf;
#ifdef __linux__
            // Through the descriptor, so that a writer that opens it by path cannot be sent elsewhere.
            const std::filesystem::path viaFd = std::filesystem::path("/proc/self/fd") / std::to_string(tmp_) / name;
            if (::access(viaFd.c_str(), F_OK) == 0) { path = viaFd; return true; }
#endif
            path = rootPath_ / tmpName_ / name;
            return true;
        }
        why = "a temporary file could not be made";
        return false;
    }

    void dropTempFile(const std::string &name) override {
        if (tmp_ >= 0) ::unlinkat(tmp_, name.c_str(), 0);
    }

    bool finishTempFile(const std::string &name, int64_t mtimeMs, bool executable, std::string &why) override {
        if (tmp_ < 0) { why = "no temporary folder"; return false; }
        const int fd = ::openat(tmp_, name.c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) { why = std::string("the file could not be reopened: ") + std::strerror(errno); return false; }
        struct stat st;
        bool ok = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1 && st.st_uid == ::geteuid();
        if (!ok) why = "the temporary file is not what was made";
        if (ok) ok = ::fchmod(fd, (executable && !g_noExec ? 0777 : 0666) & ~currentUmask()) == 0;
        if (ok) ok = stampTime(fd, mtimeMs);
        if (ok && g_durable && syncFd(fd) != 0) { ok = false; why = "the disk would not save the file"; }
        if (!ok && why.empty()) why = "the file's time or mode could not be set";
        ::close(fd);
        return ok;
    }

    Place place(const std::string &name, const std::string &rel, uint64_t replaces, std::string &why) override {
        const std::vector<std::string> parts = splitRel(rel);
        if (parts.empty() || tmp_ < 0) { why = "no name"; return Place::Failed; }
        Walk w = walk(parts, parts.size() - 1, false, nullptr);
        if (w.state != Walk::Ok) { why = w.state == Walk::Missing ? "the folder is not there" : w.why; return Place::Failed; }
        const std::string leaf = folded(parts.back());
        Place result = Place::Failed;
        bool plain = replaces != 0;
        if (plain) {
            struct stat st;
            if (::fstatat(w.fd, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
                plain = false;  // it went away: only a free name will do
            } else if (!S_ISREG(st.st_mode) || uint64_t(st.st_ino) != replaces) {
                ::close(w.fd);
                return Place::Taken;
            }
        }
        if (plain) {
            if (::renameat(tmp_, name.c_str(), w.fd, leaf.c_str()) == 0) result = Place::Placed;
            else why = std::string("the file could not be put in place: ") + std::strerror(errno);
        } else {
            switch (moveNoReplace(w.fd, name, leaf)) {
            case 0: result = Place::Placed; break;
            case 1: result = Place::Taken; break;
            default: why = std::string("the file could not be put in place: ") + std::strerror(errno); break;
            }
        }
        if (result == Place::Placed && g_durable) syncFd(w.fd);
        ::close(w.fd);
        return result;
    }

    bool setFacts(const std::string &rel, int64_t mtimeMs, bool executable, std::string &why) override {
        const std::vector<std::string> parts = splitRel(rel);
        if (parts.empty()) { why = "no name"; return false; }
        Walk w = walk(parts, parts.size() - 1, false, nullptr);
        if (w.state != Walk::Ok) { why = w.state == Walk::Missing ? "the folder is not there" : w.why; return false; }
        const int fd = ::openat(w.fd, folded(parts.back()).c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        ::close(w.fd);
        if (fd < 0) { why = std::string("the file could not be opened: ") + std::strerror(errno); return false; }
        struct stat st;
        bool ok = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
        if (ok && !g_noExec) {
            mode_t mode = st.st_mode & 07777, x = 0;
            if (mode & S_IRUSR) x |= S_IXUSR;
            if (mode & S_IRGRP) x |= S_IXGRP;
            if (mode & S_IROTH) x |= S_IXOTH;
            const mode_t want = executable ? (mode | x) : (mode & ~mode_t(S_IXUSR | S_IXGRP | S_IXOTH));
            ok = want == mode || ::fchmod(fd, want) == 0;
        }
        if (ok) ok = stampTime(fd, mtimeMs);
        ::close(fd);
        if (!ok) why = "the file's time or mode could not be set";
        return ok;
    }

private:
    struct Walk {
        enum State { Ok, Missing, Fault } state = Ok;
        int fd = -1;
        std::string why;
    };

    static bool stampTime(int fd, int64_t mtimeMs) {
        struct timespec t[2];
        t[0].tv_sec = 0;
        t[0].tv_nsec = UTIME_OMIT;
        int64_t sec = mtimeMs / 1000, rest = mtimeMs % 1000;
        if (rest < 0) { rest += 1000; --sec; }
        t[1].tv_sec = time_t(sec);
        t[1].tv_nsec = long(rest) * 1000000L;
        return ::futimens(fd, t) == 0;
    }

    // 0 moved, 1 the name is taken, -1 failed (errno says why). The check and the move are one step where the system has one.
    int moveNoReplace(int toFd, const std::string &name, const std::string &leaf) {
#if defined(__linux__)
        if (::syscall(SYS_renameat2, tmp_, name.c_str(), toFd, leaf.c_str(), 1u /* RENAME_NOREPLACE */) == 0) return 0;
        if (errno == EEXIST) return 1;
        if (errno != ENOSYS && errno != EINVAL) return -1;
#elif defined(__APPLE__)
        if (::renameatx_np(tmp_, name.c_str(), toFd, leaf.c_str(), RENAME_EXCL) == 0) return 0;
        if (errno == EEXIST) return 1;
        if (errno != ENOTSUP && errno != EINVAL) return -1;
#endif
        if (::linkat(tmp_, name.c_str(), toFd, leaf.c_str(), 0) != 0) return errno == EEXIST ? 1 : -1;
        ::unlinkat(tmp_, name.c_str(), 0);
        return 0;
    }

    // The folder at parts[0..count) under the root, as an open descriptor; made on the way when `create`. A link or a file on
    // the way is a Fault, never followed.
    Walk walk(const std::vector<std::string> &parts, size_t count, bool create, uint64_t *made) {
        Walk w;
        w.fd = ::fcntl(root_, F_DUPFD_CLOEXEC, 0);
        if (w.fd < 0) { w.state = Walk::Fault; w.why = std::strerror(errno); return w; }
        for (size_t i = 0; i < count; ++i) {
            const std::string name = folded(parts[i]);
            int next = ::openat(w.fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (next < 0 && errno == ENOENT && create) {
                if (::mkdirat(w.fd, name.c_str(), 0777) == 0) { if (made) ++*made; }
                else if (errno != EEXIST) {
                    w.state = Walk::Fault;
                    w.why = std::string("the folder could not be made: ") + std::strerror(errno);
                    ::close(w.fd);
                    w.fd = -1;
                    return w;
                }
                next = ::openat(w.fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            }
            if (next < 0) {
                const int e = errno;
                struct stat st;
                if (e == ENOENT) w.state = Walk::Missing;
                else {
                    w.state = Walk::Fault;
                    if (::fstatat(w.fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0)
                        w.why = S_ISLNK(st.st_mode) ? "a folder on the way is a link" : "a file stands where a folder must go";
                    else
                        w.why = std::strerror(e);
                }
                ::close(w.fd);
                w.fd = -1;
                return w;
            }
            ::close(w.fd);
            w.fd = next;
        }
        return w;
    }

    void closeTemp() {
        if (tmp_ >= 0) ::close(tmp_);
        tmp_ = -1;
    }

    int root_ = -1, tmp_ = -1;
    std::filesystem::path rootPath_;
    std::string tmpName_;
};

}  // namespace

std::unique_ptr<SafeFolder> SafeFolder::open(const std::filesystem::path &root, std::string &why) {
    const int fd = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        why = errno == ELOOP ? "the destination is a link; give the folder itself" : std::string("the destination cannot be opened: ") + std::strerror(errno);
        return nullptr;
    }
    return std::unique_ptr<SafeFolder>(new PosixFolder(fd, root));
}

static std::atomic<int64_t (*)()> g_testClock{nullptr};
void setAwakeClockForTest(int64_t (*clock)()) { g_testClock = clock; }

int64_t awakeAndAsleepMs() {
    if (auto *c = g_testClock.load()) return c();
#ifdef __APPLE__
    static const mach_timebase_info_data_t tb = [] { mach_timebase_info_data_t t; mach_timebase_info(&t); return t; }();
    return int64_t(double(mach_continuous_time()) * double(tb.numer) / double(tb.denom) / 1e6);
#else
    timespec ts;
#ifdef CLOCK_BOOTTIME
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0)
#endif
        clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
#endif
}

}  // namespace jd
