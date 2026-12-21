// The few things std::filesystem cannot do. Each has one implementation per
// operating system (platform_posix.cpp, platform_win.cpp); no other engine
// file may call an operating-system function directly.
#pragma once
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>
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
    // since 1970 UTC) and which file it is. 0 where there is no such thing,
    // or where the system would not say (Windows, when the file's own
    // information could not be had): 0 always means "unknown", never "the
    // same as another unknown", so no caller may decide that two files are
    // one on a 0 identity (sameIdentity). A race check, that a name still
    // holds what a look a moment before saw, may compare the numbers as
    // they are, since size and time are compared with them. A copy that
    // keeps size and modification time still changes both.
    int64_t changeNs = 0;
    uint64_t inode = 0;
    bool identityKnown() const { return inode != 0; }
};
// Two looks found the very same file: the identity is known and equal. An unknown identity (0) is never the same as anything,
// itself included.
inline bool sameIdentity(const FileFacts &a, const FileFacts &b) { return a.inode != 0 && a.inode == b.inode; }
FileFacts fileFacts(const std::filesystem::path &path);
// Milliseconds on a clock that keeps running while the computer is suspended or hibernated (Linux CLOCK_BOOTTIME, macOS
// mach_continuous_time, Windows GetTickCount64). std::chrono::steady_clock stops in sleep on Linux, so it cannot time the
// cleanup guard's "read the policy again" and "a long wait since the last look" rules. Only differences mean anything.
int64_t awakeAndAsleepMs();
// Tests only: a clock to use in place of the system's, so a test can make the machine "sleep" (null: the system's again).
void setAwakeClockForTest(int64_t (*clock)());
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
// Windows keeps times as 100 ns steps since 1601 (FILETIME) and names a file by a volume serial number and a file index
// (64 bits on NTFS, 128 on ReFS). These are pure so that the arithmetic is the same on every system and tested on one.
inline int64_t unixMsFromFileTime(uint64_t ticks) { return int64_t(ticks / 10000) - 11644473600000LL; }
inline int64_t unixNsFromFileTime(uint64_t ticks) { return (int64_t(ticks) - 116444736000000000LL) * 100; }
inline uint64_t fileTimeFromUnixMs(int64_t ms) { return uint64_t(ms + 11644473600000LL) * 10000; }
// One 64-bit identity from the volume and the file's index: the same file (any of its names) always gives the same number,
// two files of a volume give two numbers (for a 64-bit index, always; for a 128-bit one, but for a hash collision), and
// the result is never 0 (which means unknown).
inline uint64_t fileIdentity(uint64_t volumeSerial, uint64_t indexLow, uint64_t indexHigh) {
    uint64_t id = indexLow ^ (indexHigh * 0xC2B2AE3D27D4EB4FULL) ^ (volumeSerial * 0x9E3779B97F4A7C15ULL);
    return id == 0 ? 1 : id;
}
// What a move that must not replace answers to the system's own error code (Windows: 80 file exists, 183 already exists).
enum class MoveResult { Moved, Exists, Failed, NotSupported };
inline MoveResult moveResultFromWinError(unsigned long e) {
    if (e == 0) return MoveResult::Moved;
    return e == 80 || e == 183 ? MoveResult::Exists : MoveResult::Failed;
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
// Makes fileFacts give no change time and no identity (both 0, "unknown"), as a system that has neither would.
void setNoIdentityForTest(bool on);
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
MoveResult renameNoReplace(const std::filesystem::path &from, const std::filesystem::path &to);
// A program that holds a file open can make a move or a replace refuse for a moment. Such a move is tried again this many
// times, this far apart, so a hold of a few milliseconds is waited out.
constexpr int kBusyTries = 50;
constexpr int kBusyPauseMs = 5;
// All the waiting one pull may do for files other programs hold (a program that holds hundreds must not stall it): once this
// is spent, each held file gets one try and no wait.
constexpr int kBusyBudgetMs = 1000;
// What a refusal says about another program: nothing (None); it holds the file open (Open: a sharing or lock violation, the
// only answer a later try is worth waiting for); or it was refused access (Refused: Windows says so for a file whose delete is
// still being finished, which a short wait clears, and also for a file this account may not change, which no wait does).
enum class Hold { None, Open, Refused };
// renameNoReplace() with one try, no wait; `hold` says what a failure was.
MoveResult renameNoReplaceOnce(const std::filesystem::path &from, const std::filesystem::path &to, Hold &hold);
// What `ec` (from the standard library's file calls) says about another program.
Hold holdOf(const std::error_code &ec);
// Whether the file could be replaced or removed this instant, found by the open that replaceFile() makes (delete access, full
// sharing, closed at once): the file is not changed, and no other program is kept from it. None on systems that never refuse.
Hold holdOnFile(const std::filesystem::path &file);
// Moves `from` to `to`, replacing what is there, even a file another program has open (Windows: the replace is made with
// POSIX semantics where the system has them, else MoveFileEx, and is tried again for a moment if the file is busy; a
// reader that opened its file with sharing keeps reading the old one). False, with `ec` (the system's own code), if it
// could not be done; nothing is changed then.
bool replaceFile(const std::filesystem::path &from, const std::filesystem::path &to, std::error_code &ec);
// A second name for an existing file (no copy). False, with `ec`, if the system or the file system cannot.
bool makeHardLink(const std::filesystem::path &existing, const std::filesystem::path &link, std::error_code &ec);

// A file stream that opens the way this engine's files must be opened. On Windows the standard streams open a file without
// FILE_SHARE_DELETE, so while the engine reads a user's file (or a stored object) no program can rename, replace, or
// delete it, and the engine's own replace of a state file fails while a reader has it open. These open with every kind of
// sharing. Same use as std::fstream: the constructors and open() take the open mode; a failed open sets failbit (the
// system's reason is then asked for with whyUnreadable). The engine opens no file with a std::fstream.
std::unique_ptr<std::filebuf> openFileBuf(const std::filesystem::path &path, std::ios::openmode mode);
class FileStream : public std::iostream {
public:
    // (Like std::fstream, it always has a buffer, closed until a file is opened; so a closed stream keeps its state. The
    // closed one is a bare stream buffer: a file buffer made here would, in some libraries, take 4 KB the moment it exists,
    // and a restore holds one stream for each file it will write.)
    FileStream() : std::iostream(nullptr) { rdbuf(&none_); }
    FileStream(const std::filesystem::path &path, std::ios::openmode mode) : FileStream() { open(path, mode); }
    FileStream(const FileStream &) = delete;
    FileStream &operator=(const FileStream &) = delete;
    ~FileStream() override { if (buf_) buf_->close(); }
    bool is_open() const { return buf_ && buf_->is_open(); }
    void open(const std::filesystem::path &path, std::ios::openmode mode) {
        if (is_open()) { setstate(std::ios::failbit); return; }
        std::unique_ptr<std::filebuf> b = openFileBuf(path, mode);
        if (!b) { setstate(std::ios::failbit); return; }
        buf_ = std::move(b);
        rdbuf(buf_.get());  // clears the state, as a successful fstream::open does
    }
    void close() {
        if (!is_open() || !buf_->close()) setstate(std::ios::failbit);
    }

private:
    struct NoFile : std::streambuf {};
    NoFile none_;
    std::unique_ptr<std::filebuf> buf_;
};
// The three forms the engine uses, as std::ifstream, std::ofstream, and std::fstream are.
class IFile : public FileStream {
public:
    IFile() {}
    explicit IFile(const std::filesystem::path &path, std::ios::openmode mode = std::ios::in) : FileStream(path, mode | std::ios::in) {}
};
class OFile : public FileStream {
public:
    OFile() {}
    explicit OFile(const std::filesystem::path &path, std::ios::openmode mode = std::ios::out) : FileStream(path, mode | std::ios::out) {}
};
using IOFile = FileStream;

// Sets a file's modification time (ms since 1970 UTC) and, where the system
// has such a flag, its executable flag. Both return false if they could not.
bool setModifiedTime(const std::filesystem::path &file, int64_t mtimeMs);
bool setExecutable(const std::filesystem::path &file, bool executable);

// A folder that is only mine to make: mkdir with mode 0700 (nothing where it is made); false if it exists or cannot be made.
// Where the system has no such modes this is create_directory.
bool makePrivateFolder(const std::filesystem::path &dir);
// Makes everything under `dir` private to this user (files 0600, folders 0700), never following a link. Where the system
// has no such modes this does nothing.
void tightenPrivate(const std::filesystem::path &dir);
// The names in `dir` that start with `prefix`, then exactly `hexDigits` lower-case hex digits and nothing else, that are
// folders or links (as the entry itself, never what a link leads to), belong to this user, and were last changed
// before `olderThanMs` (ms since 1970 UTC). For finding what an earlier run left behind.
std::vector<std::filesystem::path> oldPrivateFolders(const std::filesystem::path &dir, const std::string &prefix, size_t hexDigits,
                                                     int64_t olderThanMs);

// A destination folder written without ever following a link. On Linux and macOS every step goes through an open
// descriptor of the folder (openat with O_NOFOLLOW, mkdirat, renameat), so a folder on the way that is swapped for a link
// after it was looked at is refused when it is used, and nothing is written outside the folder. Names are given as `rel`:
// parts joined by '/', no part empty, "." or "..". Where the system has no such calls (Windows, for now) the same
// interface does the same steps by path, with the older, wider gap between looking and writing.
class SafeFolder {
public:
    virtual ~SafeFolder() {}
    // `root` must be a folder (not a link). Null, and `why` says it, if not.
    static std::unique_ptr<SafeFolder> open(const std::filesystem::path &root, std::string &why);

    // Where `rel` is, by path, for a reader that only reads it (as the disk spells it: a disk that folds names has one).
    virtual std::filesystem::path pathOf(const std::string &rel) = 0;
    // What is at `rel`. Missing also when a folder on the way is missing. If a folder on the way is a link or not a folder,
    // the kind is Unknown and `why` says so.
    virtual FileFacts facts(const std::string &rel, std::string &why) = 0;
    // Makes the folder `rel` and each folder above it that is missing; `made` counts the new ones. False, with `why`, if a
    // link or a file is in the way. An empty `rel` is the root: nothing to do.
    virtual bool makeFolders(const std::string &rel, uint64_t &made, std::string &why) = 0;
    // Makes the private temporary folder `name` in the root, new and empty: whatever of that name is there (a stopped
    // run's folder, or a link) is removed first without following a link. Mode 0700, checked to be a folder of this user.
    virtual bool makeTemp(const std::string &name, std::string &why) = 0;
    // Removes the temporary folder and what it holds (never following a link). True if it is gone.
    virtual bool removeTemp() = 0;
    // A new empty private file (mode 0600, made exclusively) with an unpredictable name in the temporary folder. `path` is
    // where a writer may open it (by path; the folder is private to this user).
    virtual bool newTempFile(std::string &name, std::filesystem::path &path, std::string &why) = 0;
    virtual void dropTempFile(const std::string &name) = 0;
    // Gives the temporary file its modification time and executable flag and makes it durable, all on the open file.
    virtual bool finishTempFile(const std::string &name, int64_t mtimeMs, bool executable, std::string &why) = 0;
    // Moves the temporary file to `rel` (its folders must exist) and makes the move durable. `replaces` is the inode of
    // the file that is to be replaced, or 0 when no file may be there: a name that is taken by anything else is left
    // alone and Taken is answered. Placed: done. Failed: `why`.
    enum class Place { Placed, Taken, Failed };
    virtual Place place(const std::string &name, const std::string &rel, uint64_t replaces, std::string &why) = 0;
    // Sets the time and executable flag of a file already there, on the open file.
    virtual bool setFacts(const std::string &rel, int64_t mtimeMs, bool executable, std::string &why) = 0;
};

// Test switch (tests only): SafeFolder looks names up as a file system that folds letter case does (A.txt and a.txt are
// one name; the folder keeps the lower-case form).
void setFoldNamesForTest(bool on);

}  // namespace jd
