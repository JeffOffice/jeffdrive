// Asking a drive about its past, and bringing something back. Version History (the earlier versions of one
// file), Deleted Files, and Restore to a Day are drawn on top of this.
//
// Nothing here changes what publish() or pull() write or what the bucket holds. A restore puts old bytes into
// the folder as an ordinary local change; the next publish() records it as a new version, so nothing in history
// is ever removed or rewritten by a restore.
//
// What the queries read: the journals this device has already read (no request), and, only to say whether the
// pieces of a version are still there, the indexes of packs it has not read yet (two requests each, kept in
// the local pack cache afterward) and, if asked, one request per distinct pack to see that it still exists.
// No query downloads any file's contents. See docs/design.md for what is kept and for how long.
//
// A History is made around one Device and used on the thread that runs the device's passes (a SyncRunner
// runs it for you: SyncRunner::runExclusive).
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include "device.h"
#include "hold.h"

namespace jd {

// docs/design.md: history is kept 30 days unless the person chose 7 days, 1 year, or forever. Nothing removes old
// pieces yet (the cleanup of docs/design.md is not built), so today every version is still there; the retention
// only says until when a version is promised (keptUntilMs). The drive's own setting is policy.h's effective retention:
// refreshRetention() takes it; until then a History makes no promise (retentionMs 0). The age of a version is counted from
// the SERVICE's LastModified of the journal object that replaced it (the one clock every computer shares), and only a store
// that gives no times falls back to the writer's clock.

enum class Availability {
    Yes,      // every piece has a place that is not known to be bad (and, if asked, the pack is there)
    No,       // a piece has no good place: its packs are gone or damaged, or the places are on the bad list
    Unknown   // a piece is in no pack this computer has read; it may be in one it has not looked at
};

struct HistoryOptions {
    // 0 is "forever", and also "not known yet": no promise is made. Versions replaced longer ago than this are marked as
    // perhaps not available.
    int64_t retentionMs = 0;
    // Ask the store whether each pack a version uses is still there (one request per distinct pack in a query).
    bool packsExist = true;
    // A piece in no known pack: list packs/ and read the new ones (one list request per 1,000 packs, two per new
    // pack) before saying Unknown. Restores always do this; the queries do only when asked.
    bool searchPacks = false;
};

struct QueryCost {
    uint64_t requests = 0;          // every request to the store
    uint64_t bytesDownloaded = 0;   // bytes that came back (pack indexes and objects; never file contents)
};

struct VersionInfo {
    VersionId id;
    bool isDelete = false;     // the file was deleted here
    bool isCurrent = false;    // the version that holds the path now
    int64_t timeMs = 0;        // when the computer wrote it (that computer's clock)
    std::string computer;
    uint64_t size = 0;
    int64_t mtimeMs = 0;
    bool executable = false;
    Availability available = Availability::Yes;
    uint64_t piecesMissing = 0;
    int64_t replacedAtMs = 0;  // when the next version was written, by the writer's clock (0: none yet); informational
    int64_t keptUntilMs = 0;   // the service's LastModified of the journal object that replaced it + the retention; 0 when it does not end (current, forever, or not known)
    bool mayNotBeAvailable = false;  // past keptUntilMs (no cleanup exists yet: the app does not show this; availability is the bucket's answer)
};

struct VersionPage {
    std::vector<VersionInfo> items;  // newest first
    uint64_t total = 0;              // versions the path has (puts and deletes)
    QueryCost cost;
};

struct DeletedFile {
    std::string path;
    int64_t deletedAtMs = 0;
    std::string computer;
    uint64_t lastSize = 0;
    int64_t lastMtimeMs = 0;
    VersionId lastVersion;     // what a restore brings back
    Availability available = Availability::Yes;
    uint64_t piecesMissing = 0;
    int64_t keptUntilMs = 0;
    bool mayNotBeAvailable = false;
};

// Where the next page of deleted files starts: after this deletion time (newest first) and path.
struct DeletedCursor {
    bool start = true;
    int64_t timeMs = 0;
    std::string path;
};

struct DeletedPage {
    std::vector<DeletedFile> items;  // newest deletion first
    uint64_t total = 0;              // all deleted files under the folder
    bool more = false;
    DeletedCursor next;
    QueryCost cost;
};

// What a drive is at this moment, so a plan can be told from a drive that has changed since.
struct DriveStamp {
    uint64_t batches = 0;
    uint64_t maxLamport = 0;
    int64_t asOfMs = 0;   // the moment of a plan (set by diffAsOf), so a resume cannot be tied to another moment
    bool operator==(const DriveStamp &o) const { return batches == o.batches && maxLamport == o.maxLamport && asOfMs == o.asOfMs; }
};

struct DiffItem {
    enum Kind {
        BringBack,    // not in the drive now, was then
        GoBack,       // in the drive now with other content, and was this then
        Newer         // in the drive now, was not then: left in place, or moved to Deleted Files (ApplyOptions::removeNewer)
    };
    Kind kind = BringBack;
    std::string path;
    uint64_t size = 0;        // of the version that would come back (Newer: of the file now)
    uint64_t nowSize = 0;     // GoBack: of the file now
    VersionId version;        // the version that would come back
    int64_t versionTimeMs = 0;
    Availability available = Availability::Yes;
    // Newer only: the file on this computer is not known to be what this computer last synced (it may have changes the
    // drive does not have), so an apply with removeNewer would leave it in place.
    bool unsaved = false;
    // Newer only: the name is online-only on this computer (no file of it here, its folder is off). An apply with removeNewer takes it out of
    // the drive with a Delete (nothing is read from the disk, so it is never `unsaved`).
    bool onlineOnly = false;
};

struct DiffTotals {
    uint64_t bringBackFiles = 0, bringBackBytes = 0;
    uint64_t goBackFiles = 0, goBackBytes = 0;
    uint64_t newerFiles = 0, newerBytes = 0;     // exist now, did not then
    uint64_t newerOnlineFiles = 0;               // of those: online-only here (removeNewer takes them out of the drive)
    uint64_t newerUnsavedFiles = 0;              // of those: on this computer, not known to be saved to the drive (removeNewer keeps them)
    uint64_t sameFiles = 0;                      // already as they were
    uint64_t leftOutFiles = 0;                   // not counted above: their names are on this computer's Leave Out list (an apply skips them)
    uint64_t unavailableFiles = 0, unavailableBytes = 0;  // of the first two: a piece is missing or not found
    uint64_t batchesAsOf = 0;                    // batches written at or before the moment
    DriveStamp stamp;
    bool stopped = false;                        // the sink said stop
    uint64_t peakIndexBytes = 0;                 // memory the as-of build held at its peak (an estimate): see peakEntries
    uint64_t peakEntries = 0;                    // versions and paths the build held at its peak (grows with the whole history)
    QueryCost cost;
};

enum class RestoreResult {
    Restored,
    AlreadyThere,     // the file at that path already has exactly these bytes
    NoSuchVersion,    // the drive has no such version, or it is a delete, or a different path's
    MissingPiece,     // a piece of that version is not in the bucket: nothing was restored
    NoSpace,
    NameNotAllowed,   // the name breaks the path rules (see docs/format.md, "Paths")
    OutsideFolder,    // the place is outside the drive's folder, or reached through a link
    InTheWay,         // a file is where a folder must go, or a folder or special file where the file goes
    Failed,           // the disk or the store refused (see detail)
    Cancelled,        // stopped before this file was touched
    Killed,           // a test stopped the run here, as if the program had been killed
    MovedToDeleted,   // applyAsOf with removeNewer: a file that did not exist then was taken out of the folder (its bytes are in the drive)
    NewerKept,        // applyAsOf with removeNewer: a file that did not exist then stays, because its bytes are not safe in the drive
    LeftOut,          // the name is on this computer's Leave Out list (leaveout.h): nothing was put on this disk, and nothing was changed
    FolderEmpty       // the folder holds no file where files are recorded (docs/design.md, "An empty folder is not a deletion"): nothing may be written into it
};

struct RestoreOutcome {
    RestoreResult result = RestoreResult::Failed;
    std::string path;      // where the file went (or would have gone)
    std::string keptAs;    // unpublished bytes that were at the path, kept beside it under this name
    std::string detail;    // the engine's own words, for the log
    uint64_t bytes = 0;
    PathFault fault = PathFault::None;
    bool driveFolder = false;   // InTheWay: the folder is in the drive (files this computer cannot see are under it), not on this disk
    bool operator==(const RestoreOutcome &o) const { return result == o.result && path == o.path && keptAs == o.keptAs; }
};

// How a restore is stopped and watched. All of it is optional.
struct RestoreControl {
    std::function<bool()> cancelled;                         // true: stop before the next file
    std::function<void(const RestoreOutcome &)> onFile;      // each file as it is finished
    std::function<void(const std::string &path, uint64_t bytes)> onStart;   // each file as it is begun (fetched, placed, or removed)
    std::function<void(uint64_t files, uint64_t bytes)> onTotal;           // restoreDeletedFolder: what it will restore, before it starts
};

struct FolderRestore {
    std::vector<RestoreOutcome> failures;    // every outcome that is not Restored or AlreadyThere (at most 1,000 kept)
    uint64_t restored = 0, alreadyThere = 0, keptLocal = 0;
    uint64_t missingPiece = 0, noSpace = 0, badName = 0, otherFailures = 0;
    uint64_t bytes = 0;
    uint64_t movedToDeleted = 0;   // removeNewer: files taken out of the folder (the next publish records them as deleted)
    uint64_t newerKept = 0;        // removeNewer: files that did not exist then and stay (see RestoreResult::NewerKept; listed in failures)
    uint64_t leftOut = 0;          // files skipped, in either direction, because their names are on this computer's Leave Out list
    uint64_t filesTotal = 0, bytesTotal = 0;   // restoreDeletedFolder: what it set out to restore
    bool cancelled = false;
    bool folderEmpty = false;  // refused: the folder is empty where files are recorded (status says so; nothing was written or removed)
    bool driveChanged = false; // refused: checkStamp was set and the plan no longer fits the drive (it changed, or the plan is for another moment)
    std::string resumeAfter;   // the last path that was dealt with (apply again with this to go on)
    bool resumeInRemovals = false;   // resumeAfter is in the removals of newer files: pass it back as ApplyOptions::afterInRemovals
    Status status;
    QueryCost cost;
};

struct ApplyOptions {
    std::string after;                 // go on after this path (a cancelled or stopped apply gave it back)
    bool checkStamp = false;           // refuse if the drive has changed since `stamp` was taken
    DriveStamp stamp;
    bool packsExist = false;
    // After the files that go back and come back are in place, take out of the folder each file that did not exist at the
    // moment, if its bytes are safe in the drive (it is what this computer last synced, or bytes history already has). The
    // next publish records a delete, so it shows in Deleted Files on every computer and can be restored. One whose bytes
    // are not safe (changed since the last sync, never published) stays and is counted in newerKept. Empty folders this
    // leaves that did not exist then go too.
    bool removeNewer = false;
    bool afterInRemovals = false;      // `after` was given back by a stopped apply with resumeInRemovals: skip the first part
};

class History {
public:
    explicit History(Device &device, HistoryOptions options = {});
    const HistoryOptions &options() const { return options_; }
    void setOptions(const HistoryOptions &o) { options_ = o; }
    // Sets options.retentionMs to what the drive keeps by now (Device::retention: the effective setting; 0, which is
    // forever, when it is Forever or cannot be read). One read of the policies and of the service's time.
    void refreshRetention();

    // ---- questions (read-only; no file contents are downloaded)
    // The versions of one path, newest first, `limit` at a time from `offset`. Cost: no request for the list;
    // for the page, two requests per pack it uses that this computer has not read, and one per distinct pack
    // when packsExist.
    // `ask`: a caller's own answers about packs (a publish walk asks many paths: one guard, one view, answers that expire).
    Result<VersionPage> versions(const std::string &path, uint64_t offset, size_t limit, PackAsk *ask = nullptr);
    // Files under `folder` ("" is the whole drive) that were deleted and are not there now, newest deletion
    // first. Memory is one page, however many files were deleted; each call looks at every path once.
    Result<DeletedPage> deleted(const std::string &folder, const DeletedCursor &after, size_t limit);
    // The drive as it was at `timeMs` (wall clock of the batches, as docs/format.md "State as of a time"), set
    // against the drive now, in path order. `sink` gets each item that would change and each file that is newer
    // (never the unchanged); return false to stop. Memory: the as-of view of the drive (every file once), the same
    // order as the view this device already keeps of the present. Never downloads file contents.
    Result<DiffTotals> diffAsOf(int64_t timeMs, const std::string &folder, bool packsExist,
                                const std::function<bool(const DiffItem &)> &sink);

    // ---- bringing back (each is safe beside a running sync pass, and while paused: see SyncRunner::runExclusive)
    // One version of one path, to that path (`saveAs` empty) or to another name or place inside the drive's folder.
    RestoreOutcome restoreVersion(const std::string &path, const VersionId &version, const std::string &saveAs = {},
                                  const RestoreControl &control = {});
    // A file that was deleted: its last version before the deletion, to its own path or `saveAs`.
    RestoreOutcome restoreDeleted(const std::string &path, const std::string &saveAs = {}, const RestoreControl &control = {});
    // Every deleted file under `folder`, each as it was just before it was deleted. Skips none silently.
    FolderRestore restoreDeletedFolder(const std::string &folder, const RestoreControl &control = {});
    // Brings back and replaces what diffAsOf() lists, in path order; then, if options.removeNewer, takes out the Newer files whose
    // bytes are safe in the drive (also in path order, and a stop between two of them can be resumed).
    FolderRestore applyAsOf(int64_t timeMs, const std::string &folder, const ApplyOptions &options, const RestoreControl &control = {});

    // How many times this History went over every path of the drive (deleted(), the folder restore), and how many times
    // it built the drive's state as of a moment. For tests and the log.
    uint64_t pathScans() const { return pathScans_; }
    uint64_t asOfBuilds() const { return asOfBuilds_; }
    // The as-of view diffAsOf() built is kept for the applyAsOf() that follows it (same moment, same drive stamp), so
    // a restore builds it once. It is let go when an apply finishes, or here.
    void dropAsOfView();

    // Only for tests: called at each point of a restore with its name ("fetched", "staged", "aside", "kept", "placed")
    // and the path; true stops the restore there, as if the program were killed. A removal of a newer file adds "removing"
    // (about to remove) and "removed".
    std::function<bool(const std::string &point, const std::string &path)> killAt;
    // Only for tests: the longest path (in bytes) a restore may make a second name for; 0 is kMaxPathBytes.
    size_t testPathLimit = 0;

private:
    struct Want;
    struct Check;
    Status ensureOpen();
    DriveStamp stamp() const;
    void checkPieces(const VersionRef &v, Check &c, Availability &a, uint64_t &missing);
    // `replacer`: the batch that replaced the item (null: nothing did). keptUntil is counted from that batch's service
    // LastModified; `may` compares with the service's time as last asked (refreshRetention), else this computer's clock.
    bool keptWindow(const Batch *replacer, int64_t clockMs, int64_t &keptUntil, bool &may);
    // The service's LastModified of a batch's journal object in ms (kNoTime when the store gives none). Listed 500 at a time and kept.
    int64_t journalModifiedMs(const Batch &b);
    void tally(FolderRestore &f, const RestoreOutcome &o) const;
    // Fetches and places `wants` in order; `out` gets one outcome each (Cancelled for those not reached).
    // `removed`: files this restore just took out of the folder (removeNewer); the drive still lists them, but they no longer block a name.
    void place(std::vector<Want> &wants, std::vector<RestoreOutcome> &out, const RestoreControl &control,
               const std::set<std::string> *removed = nullptr);
    // Safe: a version with these bytes has all its pieces in the bucket. NotSafe: none has. CannotTell: none is known to, and the
    // bucket could not be asked about at least one.
    enum class Safety { Safe, NotSafe, CannotTell };
    Safety bytesAreSafeInHistory(const Recipe &bytes, const std::vector<VersionRef> &versions, Check &c);
    // The versions that may hold the bytes of the file this computer has recorded at `path`: the path's own, the version the entry
    // names (a conflict copy's is a version of the path it is a copy of, and it is not in its own path's list), and the versions of
    // that path.
    std::vector<VersionRef> versionsForEntry(const std::string &path, const Device::Entry &e);
    RestoreOutcome placeOne(const Want &w, const std::filesystem::path &tmp, Check &safeCheck);
    std::string findKeptCopy(const std::filesystem::path &dest, const std::string &target, const std::filesystem::path &like);
    // What is at a path that did not exist at the moment, as far as removing it goes: nothing there, safe to take out (its bytes
    // are in the drive), or to leave. `full` reads the file when its size, time, and identity do not settle it.
    enum class NewerFate { Gone, Safe, Keep };
    // `contested`: the paths with more than one live version (a conflict copy and the path it is a head of); such a file stays.
    NewerFate newerFate(const std::string &path, bool full, const std::set<std::string> &contested, std::string &why, FileFacts &seen, Check &safeCheck);
    static std::set<std::string> contestedPaths(const State &now);
    void removeNewerFiles(const State &then, const State &now, const std::string &folder, const ApplyOptions &options,
                          const RestoreControl &control, FolderRestore &f, std::set<std::string> *removed = nullptr);
    RestoreOutcome restoreRef(const VersionRef &ref, const std::string &target, const RestoreControl &control);
    // The drive as of a moment, built once and used by the diff and the apply of that moment.
    const State &asOfView(int64_t timeMs, DriveState::AsOfCost &cost);
    Device &d_;
    HistoryOptions options_;
    uint64_t pathScans_ = 0, asOfBuilds_ = 0;
    std::map<std::pair<DeviceId, uint64_t>, int64_t> journalTimes_;
    bool haveServiceNow_ = false;
    int64_t serviceNowOffsetMs_ = 0;   // the service's time minus this computer's clock when refreshRetention last asked
    struct AsOfKept;
    std::shared_ptr<AsOfKept> asOf_;
    // The hold of a restore in progress (hold.h, design R8): written before anything is read, checked before each batch of 64 wants,
    // renewed hourly, removed when the restore ends. Null while cleanup is not in play on the drive: then nothing is written.
    std::unique_ptr<HoldKeeper> hold_;
    bool holdLost_ = false;   // a batch found the hold gone: the restore stops (the outcomes are MissingPiece)
    Status holdBegin(std::vector<VersionId> versions);
    void holdEnd();
    bool holdOk();
    struct HoldScope;
};

}  // namespace jd
