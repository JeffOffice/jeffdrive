#include "platform.h"
#include <fcntl.h>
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

}  // namespace jd
