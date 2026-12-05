// Noticing that something in the drive's folder changed, without reading any
// file. A watcher says which paths changed (coalesced) and nothing else; the
// device decides what that means. One watcher is used from one thread (the
// sync runner's); only wake() may be called from any thread.
//
// Two kinds exist. The native one asks the system to tell it (inotify on
// Linux; the Windows and macOS ones are a later step and slot in beside
// watcher_linux.cpp: see makeFolderWatcher). The scanning one looks at the
// tree on a period, and is both the fallback (the system ran out of watches)
// and, for now, the only watcher on Windows and macOS.
//
// Never reported: the engine's own temporary files (names beginning ".jd-")
// and the state folder.
#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "platform.h"

namespace jd {

// How often the scanning watcher walks the tree.
constexpr int64_t kScanPeriodMs = 30 * 1000;
// A file the scan finds changed is held back until it has stopped changing for this long.
constexpr int64_t kScanSettleMs = 1000;
// The scan looks at its interrupt flag once for this many entries.
constexpr int kScanCheckEvery = 256;

struct WatchOptions {
    std::filesystem::path root;
    // Kept out of the events when it is inside `root` (the state folder of a device); may be empty.
    std::filesystem::path stateFolder;
    int64_t scanPeriodMs = kScanPeriodMs;
    // Tests only. The native watcher behaves as if the system refused its Nth watch (0 is the first) with
    // "no room for more watches" (-1: never), and as if the system's event queue overflowed whenever this
    // returns true (it is asked each time the queue is read).
    int failWatchAt = -1;
    // (Also loses what was queued, as a real overflow does.)
    std::function<bool()> forceOverflow;
    // The scanning watcher: how long a changed file must have been still to be reported (by its own modification
    // time, and by two looks that far apart). Tests may give the wall clock (ms since 1970) and a function called
    // each time the walk reaches its check (every scanCheckEvery entries).
    int64_t settleMs = kScanSettleMs;
    std::function<int64_t()> wallClockMs;
    int scanCheckEvery = kScanCheckEvery;
    std::function<void()> onScanStep;
};

struct WatchedPath {
    // Relative to the root, "/" between parts. `folder`: something under this folder changed, and the
    // watcher does not know which names (a scan found the folder different, or a folder appeared with
    // contents); otherwise the entry at `path` itself changed (a file or a folder, made, written, moved, or gone).
    std::string path;
    bool folder = false;
    bool operator<(const WatchedPath &o) const { return path != o.path ? path < o.path : folder < o.folder; }
    bool operator==(const WatchedPath &o) const { return path == o.path && folder == o.folder; }
};

struct WatchChanges {
    // The watcher lost track (its queue overflowed, or it changed from one kind to the other): everything
    // may have changed.
    bool rescanAll = false;
    std::vector<WatchedPath> paths;  // sorted, no repeats
    bool any() const { return rescanAll || !paths.empty(); }
    // True if a change to `path` (a file, say) is covered by these: named itself, or under a named folder.
    bool covers(const std::string &path) const;
};

class FolderWatcher {
public:
    virtual ~FolderWatcher() = default;
    // Begins watching. False if the root cannot be watched at all (it is missing, say). Changes made after
    // start() returns are reported; what was there before is not.
    virtual bool start() = 0;
    virtual void stop() = 0;
    // Reads what the system has queued and does any periodic work that is due at `nowMs` (any steady
    // origin; the same clock every call). Never blocks.
    virtual void service(int64_t nowMs) = 0;
    // The changes found by service() since the last take(), which are then forgotten.
    virtual WatchChanges take() = 0;
    virtual bool pending() const = 0;
    // When service() has work of its own to do (a scan), in the clock service() is given; INT64_MAX when it
    // only needs to be called after wait() says something happened.
    virtual int64_t nextServiceMs() const = 0;
    // Blocks for at most `timeoutMs` real milliseconds, or until the system has something queued or wake() is
    // called. A wake() made before the wait is not lost. Returns nothing: look at pending() after service().
    virtual void wait(int64_t timeoutMs) = 0;
    virtual void wake() = 0;  // any thread; also cuts a scan that is under way short (it starts afresh next time)
    // True when this is the scanning kind (by choice, by system, or after the native one ran out of watches),
    // which notices changes only every scan period. The app may tell the user.
    virtual bool scanning() const = 0;
    // True if the native kind gave up for lack of watches and this is the scan that replaced it.
    virtual bool ranOutOfWatches() const = 0;
    // True while the watched folder itself is gone (deleted, moved away, unmounted). service() looks for it
    // again each time and reports everything changed when it is back; until then nothing can be reported.
    virtual bool rootLost() const { return false; }
    // Files this program has just put in place (a pull wrote them), as paths relative to the root, in the clock service() is
    // given. A scanning watcher only knows what it has looked at, so a file made and removed between two scans would show
    // nowhere: it keeps these in sight until they are at rest. The native kinds see every change already and ignore this.
    virtual void adopt(const std::vector<std::string> &paths, int64_t nowMs) { (void)paths; (void)nowMs; }
    // What a full read of the folder (a publish pass walks all of it) found at `path`, at the moment it looked: kind Missing
    // for a file or folder the drive has and the disk had not. A scanning watcher's picture of the folder is from its own
    // last look; a file made, or changed, between that look and the walk is published by the walk and is in no picture of
    // the watcher's, so a delete (or an undo) of it before the next scan would show nowhere. The watcher keeps what the walk
    // saw and reports, at its next scan, whatever is now different from that. Called from the thread that serves the watcher,
    // for each name the walk reads (not for the names it leaves out). The native kinds see every change already and ignore this.
    virtual void seen(const std::string &path, const FileFacts &facts) { (void)path; (void)facts; }
};

// The scanning kind, on every system.
std::unique_ptr<FolderWatcher> makeScanningWatcher(const WatchOptions &options);
// The best kind this system has: native where it exists, scanning otherwise. One per system, in
// watcher_linux.cpp or watcher_other.cpp.
std::unique_ptr<FolderWatcher> makeFolderWatcher(const WatchOptions &options);

// The engine's own temporary names, shared by the watchers.
inline bool watcherIgnoredName(const std::string &name) { return name.compare(0, 4, ".jd-") == 0; }

}  // namespace jd
