// The few things std::filesystem cannot do. Each has one implementation per
// operating system (platform_posix.cpp, platform_win.cpp); no other engine
// file may call an operating-system function directly.
#pragma once
#include <cstdint>
#include <filesystem>
#include <vector>

namespace jd {

// A test switch, for the random simulation only (tests/sim). When off,
// syncFile, syncFiles, and syncFolder do nothing and report success. The
// simulation models a power cut by destroying the Device at chosen points,
// never by losing unflushed disk writes, so the real flushes only cost it
// time. On by default; nothing in the engine or the program turns it off.
void setDurableCalls(bool on);
bool durableCalls();

// Forces a file's contents to stable storage, so a power cut after a put
// returns cannot leave an empty object behind.
bool syncFile(const std::filesystem::path &file);
// Makes every one of these files durable, for the price of one call where the
// system allows (Linux: one syncfs per file system the files are on); anywhere
// else, or if that call fails, each file is synced on its own. False if any
// file could not be made durable. Replaces N fsyncs with one when N files were
// just written: the files are renamed into place only after this returns.
bool syncFiles(const std::vector<std::filesystem::path> &files);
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
// How much room the file system holding `path` has. `available` is what a
// program running as this user may still write; `total` is the file system's
// size. `known` is false if the system would not say.
struct FreeSpace {
    bool known = false;
    uint64_t available = 0;
    uint64_t total = 0;
};
FreeSpace freeSpace(const std::filesystem::path &path);
// Sets a file's modification time (ms since 1970 UTC) and, where the system
// has such a flag, its executable flag. Both return false if they could not.
bool setModifiedTime(const std::filesystem::path &file, int64_t mtimeMs);
bool setExecutable(const std::filesystem::path &file, bool executable);

}  // namespace jd
