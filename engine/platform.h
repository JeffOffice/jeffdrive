// The few things std::filesystem cannot do. Each has one implementation per
// operating system (platform_posix.cpp, platform_win.cpp); no other engine
// file may call an operating-system function directly.
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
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
    // Unknown: the system refused to say (no permission, an I/O error, a
    // sharing violation). That is not "missing", and no caller may treat it so.
    enum Kind { Missing, File, Folder, Link, Other, Unknown };
    Kind kind = Missing;
    uint64_t size = 0;
    int64_t mtimeMs = 0;  // modification time, ms since 1970 UTC
    bool executable = false;
    // Where the system has them: when the file's metadata last changed (ns
    // since 1970 UTC) and which file it is. 0 where there is no such thing.
    // A copy that keeps size and modification time still changes both.
    int64_t changeNs = 0;
    uint64_t inode = 0;
};
FileFacts fileFacts(const std::filesystem::path &path);
// Why a file cannot be opened for reading. Locked: another program holds it (a sharing or lock violation; busy;
// a mandatory lock). NoPermission: this user may not read it. Other: anything else (gone, a bad disk, ...).
enum class ReadFault { None, Locked, NoPermission, Other };
// The two mappings are pure, so they are the same on every system and tested on one: the system's own code in,
// the reason out. (Windows: 32 is a sharing violation, 33 a lock violation, 5 access denied.)
inline ReadFault readFaultFromErrno(int e) {
    switch (e) {
    case 0: return ReadFault::None;
    case 16 /*EBUSY*/: case 26 /*ETXTBSY*/: case 11 /*EAGAIN, EWOULDBLOCK*/: return ReadFault::Locked;
    case 13 /*EACCES*/: case 1 /*EPERM*/: return ReadFault::NoPermission;
    default: return ReadFault::Other;
    }
}
inline ReadFault readFaultFromWinError(unsigned long e) {
    if (e == 32 || e == 33) return ReadFault::Locked;
    if (e == 5) return ReadFault::NoPermission;
    return e == 0 ? ReadFault::None : ReadFault::Other;
}
// Opens the file for reading and closes it again: None if that works, otherwise why not. A test switch
// (setReadFault) can answer for chosen paths first (a function returning None: no answer, ask the system).
ReadFault whyUnreadable(const std::filesystem::path &path);
void setReadFault(std::function<ReadFault(const std::filesystem::path &)> fault);
// True if the system keeps an executable flag on files. Where it does not
// (Windows), fileFacts reports false for every file.
bool hasExecutableFlag();
// Test switches. A fault makes fileFacts answer Unknown for the paths it
// returns true for (an empty function: none). noExecutableFlag(true) makes
// this system behave as one with no executable flag.
void setFactsFault(std::function<bool(const std::filesystem::path &)> fault);
void setNoExecutableFlag(bool on);
// How much room the file system holding `path` has. `available` is what a
// program running as this user may still write; `total` is the file system's
// size. `known` is false if the system would not say.
struct FreeSpace {
    bool known = false;
    uint64_t available = 0;
    uint64_t total = 0;
};
FreeSpace freeSpace(const std::filesystem::path &path);
// Moves `from` to `to` only if nothing is at `to`: the check and the move are
// one step of the system, so a file made at `to` a moment ago is never replaced.
//   Moved:        done.
//   Exists:       something is at `to`; nothing was changed.
//   Failed:       any other failure; nothing was changed.
//   NotSupported: this system cannot do it (the Windows build, until its port
//                 has the call): the caller keeps its old, wider-gap behavior.
enum class MoveResult { Moved, Exists, Failed, NotSupported };
MoveResult renameNoReplace(const std::filesystem::path &from, const std::filesystem::path &to);
// Sets a file's modification time (ms since 1970 UTC) and, where the system
// has such a flag, its executable flag. Both return false if they could not.
bool setModifiedTime(const std::filesystem::path &file, int64_t mtimeMs);
bool setExecutable(const std::filesystem::path &file, bool executable);

}  // namespace jd
