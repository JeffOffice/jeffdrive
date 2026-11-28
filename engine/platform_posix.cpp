#include "platform.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace jd {

static bool syncPath(const std::filesystem::path &p, int flags) {
    int fd = ::open(p.c_str(), flags);
    if (fd < 0) return false;
    bool ok = ::fsync(fd) == 0;
    ::close(fd);
    return ok;
}

bool syncFile(const std::filesystem::path &file) { return syncPath(file, O_RDONLY); }
bool syncFolder(const std::filesystem::path &dir) { return syncPath(dir, O_RDONLY); }

FileFacts fileFacts(const std::filesystem::path &path) {
    FileFacts f;
    struct stat st;
    if (::lstat(path.c_str(), &st) != 0) return f;
    if (S_ISREG(st.st_mode)) f.kind = FileFacts::File;
    else if (S_ISDIR(st.st_mode)) f.kind = FileFacts::Folder;
    else if (S_ISLNK(st.st_mode)) f.kind = FileFacts::Link;
    else f.kind = FileFacts::Other;
    f.size = uint64_t(st.st_size);
    f.mtimeMs = int64_t(st.st_mtim.tv_sec) * 1000 + int64_t(st.st_mtim.tv_nsec / 1000000);
    f.executable = (st.st_mode & S_IXUSR) != 0;
    return f;
}

}  // namespace jd
