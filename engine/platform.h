// The few things std::filesystem cannot do. Each has one implementation per
// operating system (platform_posix.cpp, platform_win.cpp); no other engine
// file may call an operating-system function directly.
#pragma once
#include <cstdint>
#include <filesystem>

namespace jd {

// Forces a file's contents to stable storage, so a power cut after a put
// returns cannot leave an empty object behind.
bool syncFile(const std::filesystem::path &file);
// Same for a folder's entries (makes a rename durable). Where the system has
// no such step, this does nothing and returns true.
bool syncFolder(const std::filesystem::path &dir);

// What the file system says about one name, without following a link. One
// call per name keeps a scan of a big folder cheap.
struct FileFacts {
    enum Kind { Missing, File, Folder, Link, Other };
    Kind kind = Missing;
    uint64_t size = 0;
    int64_t mtimeMs = 0;  // modification time, ms since 1970 UTC
    bool executable = false;
};
FileFacts fileFacts(const std::filesystem::path &path);
// Sets a file's modification time (ms since 1970 UTC) and, where the system
// has such a flag, its executable flag. Both return false if they could not.
bool setModifiedTime(const std::filesystem::path &file, int64_t mtimeMs);
bool setExecutable(const std::filesystem::path &file, bool executable);

}  // namespace jd
