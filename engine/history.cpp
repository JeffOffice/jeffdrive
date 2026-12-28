#include "history.h"
#include "asidename.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <queue>
#include <set>
#include "freedindex.h"
#include "pack.h"
#include "platform.h"

namespace jd {
namespace fs = std::filesystem;

namespace {

bool sameContent(const Recipe &a, const Recipe &b) {
    if (a.size != b.size || a.pieces.size() != b.pieces.size()) return false;
    for (size_t i = 0; i < a.pieces.size(); ++i)
        if (a.pieces[i].fp != b.pieces[i].fp || a.pieces[i].length != b.pieces[i].length) return false;
    return true;
}

// Same bytes and, where this system keeps the flag, the same executable flag.
bool sameFile(const FileEntry &a, const FileEntry &b) {
    return sameContent(a.recipe(), b.recipe()) && (!hasExecutableFlag() || a.executable == b.executable);
}

bool inFolder(const std::string &path, const std::string &folder) {
    if (folder.empty()) return true;
    return path.size() > folder.size() && path[folder.size()] == '/' && path.compare(0, folder.size(), folder) == 0;
}

std::string faultText(PathFault f) {
    switch (f) {
    case PathFault::Shape: return "the name is empty, or has an empty part, or a part that is only dots";
    case PathFault::Text: return "the name has a control character or is not valid text";
    case PathFault::TooLong: return "the name is too long (255 bytes in a part, 64 parts, 4,096 in all)";
    case PathFault::SystemName: return "the name has a character, an ending, or a device name that some systems refuse";
    case PathFault::None: break;
    }
    return std::string();
}

// The names a pull gives its temporary files (device.cpp pullTempName): ".jd-", the first 8 hex digits of the id, "-", a number.
std::string stageName(const std::string &idPrefix, uint64_t n) { return ".jd-" + idPrefix + "-" + std::to_string(n); }

// Moves a file with no replace; a system without the call gets a rename when the name is free.
MoveResult moveNoReplace(const fs::path &from, const fs::path &to) {
    MoveResult m = renameNoReplace(from, to);
    if (m == MoveResult::NotSupported) {
        if (fileFacts(to).kind != FileFacts::Missing) return MoveResult::Exists;
        std::error_code ec;
        fs::rename(from, to, ec);
        return ec ? MoveResult::Failed : MoveResult::Moved;
    }
    return m;
}

bool copyFileDurably(const fs::path &from, const fs::path &to) {
    std::error_code ec;
    fs::copy_file(from, to, fs::copy_options::none, ec);
    if (ec) return false;
    return syncFile(to);
}

// The folders above `target` under `root`, looked at now: Ok (each is a folder, or the rest is missing and will be
// made), OutsideFolder (a link), or InTheWay (a file). Never follows a link.
RestoreResult parentFault(const fs::path &root, const std::string &target, std::string &why) {
    fs::path at = root;
    std::string rest = target;
    for (size_t slash = rest.find('/'); slash != std::string::npos; slash = rest.find('/')) {
        at /= fs::u8path(rest.substr(0, slash));
        rest.erase(0, slash + 1);
        const FileFacts f = fileFacts(at);
        if (f.kind == FileFacts::Missing) return RestoreResult::Restored;
        if (f.kind == FileFacts::Link) { why = "a folder on the way is a link"; return RestoreResult::OutsideFolder; }
        if (f.kind != FileFacts::Folder) { why = "a file stands where a folder must go"; return RestoreResult::InTheWay; }
    }
    return RestoreResult::Restored;
}

bool sameBytes(const fs::path &a, const fs::path &b) {
    IFile x(a, std::ios::binary), y(b, std::ios::binary);
    if (!x || !y) return false;
    char bx[65536], by[65536];
    for (;;) {
        x.read(bx, sizeof bx);
        y.read(by, sizeof by);
        if (x.gcount() != y.gcount() || std::memcmp(bx, by, size_t(x.gcount())) != 0) return false;
        if (x.gcount() == 0) return true;
    }
}

}  // namespace

struct History::Want {
    std::string target;
    VersionRef ref;
};

struct History::Check {
    PackAsk packThere;  // 1 there, 0 gone, 2 held by a cleaner (R7), -1 could not tell
    PackAsk *shared = nullptr;  // a caller's own (a publish walk's): its answers and guard are used, and expire, in place of the above
    // A plan's answer without packsExist still must not say Yes for a pack a cleaner holds (R7): once a policy is seen, that one question is asked.
    bool askHeld = false;
    PackAsk &asked() { return shared ? *shared : packThere; }
    // A restore is about to fetch: a piece that is on the bad list is tried again by the fetch (a pack that was gone may
    // be back; one that verifies comes off the list), so it is not counted as missing here.
    bool tryBad = false;
    // The bucket's list of packs is read at most once for all the files that share this (a lost pack would otherwise be
    // looked for with a full listing per file); `listOk` is whether that one reading worked.
    bool listed = false, listOk = true;
};

struct History::AsOfKept {
    int64_t timeMs = 0;
    DriveStamp stamp;
    State view;
    DriveState::AsOfCost cost;
};

History::History(Device &device, HistoryOptions options) : d_(device), options_(options) {}

// The drive as of `timeMs`, built once: the plan (diffAsOf) and the apply that follows it use the same one, for as long as
// the drive has not changed (the stamp). Not shared with anything that runs later.
const State &History::asOfView(int64_t timeMs, DriveState::AsOfCost &cost) {
    const DriveStamp now = stamp();
    if (!asOf_ || asOf_->timeMs != timeMs || !(asOf_->stamp == now)) {
        asOf_.reset();
        ++asOfBuilds_;
        auto k = std::make_shared<AsOfKept>();
        k->timeMs = timeMs;
        k->stamp = now;
        k->view = d_.drive_->stateAsOf(timeMs, &k->cost);
        asOf_ = std::move(k);
    }
    cost = asOf_->cost;
    return asOf_->view;
}

void History::dropAsOfView() { asOf_.reset(); }

Status History::ensureOpen() {
    if (d_.opened_ && d_.drive_) return Status::good();
    return d_.open();
}

DriveStamp History::stamp() const {
    DriveStamp s;
    if (d_.drive_) {
        s.batches = d_.drive_->batchCount();
        s.maxLamport = d_.drive_->maxLamport();
    }
    return s;
}

void History::refreshRetention() {
    auto r = d_.retention();
    const uint64_t days = r.ok() ? r.value.effectiveDays : kForeverDays;
    options_.retentionMs = days == kForeverDays || days > kMaxPolicyDays ? 0 : daysToSeconds(days) * 1000;
    haveServiceNow_ = r.ok();
    if (r.ok()) serviceNowOffsetMs_ = r.value.nowSeconds * 1000 - d_.clockMs();
}

int64_t History::journalModifiedMs(const Batch &b) {
    const auto key = std::make_pair(b.device, b.sequence);
    auto it = journalTimes_.find(key);
    if (it != journalTimes_.end()) return it->second;
    // One list gives the times of this batch and the 499 after it.
    auto l = d_.countedStore().listTimed(journalPrefix(b.device), journalKey(b.device, b.sequence > 0 ? b.sequence - 1 : 0), 500);
    if (!l.ok()) return kNoTime;   // (not kept: asked again next time)
    if (journalTimes_.size() > 200000) journalTimes_.clear();
    for (const ListedObject &o : l.value) {
        DeviceId d;
        uint64_t n = 0;
        if (parseJournalKey(o.key, d, n)) journalTimes_[{d, n}] = o.modified == kNoTime ? kNoTime : o.modified * 1000;
    }
    it = journalTimes_.find(key);
    if (it != journalTimes_.end()) return it->second;
    journalTimes_[key] = kNoTime;
    return kNoTime;
}

bool History::keptWindow(const Batch *replacer, int64_t clockMs, int64_t &keptUntil, bool &may) {
    keptUntil = 0;
    may = false;
    if (!replacer || replacer->timeMs == 0 || options_.retentionMs <= 0) return false;
    int64_t at = journalModifiedMs(*replacer);
    if (at == kNoTime) at = replacer->timeMs;   // a store that gives no time: the writer's clock, the best there is
    keptUntil = at + options_.retentionMs;
    may = (haveServiceNow_ ? clockMs + serviceNowOffsetMs_ : clockMs) > keptUntil;
    return true;
}

// Whether the pieces of a put can all be had. Reads the indexes of announced packs it has not read (two requests
// each); with packsExist asks once per distinct pack that it is still in the bucket.
void History::checkPieces(const VersionRef &v, Check &c, Availability &a, uint64_t &missing) {
    a = Availability::Yes;
    missing = 0;
    const Recipe &r = v.change().recipe;
    if (r.pieces.empty()) return;
    FileEntry fe;
    fe.path = v.change().path;
    fe.batch = v.batch;
    fe.changeIndex = v.changeIndex;
    const Status found = d_.findPieces(fe);
    std::set<Fingerprint> distinct;
    for (const RecipePiece &p : r.pieces) distinct.insert(p.fp);
    bool undecided = !found.ok();
    bool searched = false;
    for (int round = 0; round < 2; ++round) {
        uint64_t bad = 0, unknown = 0, gone = 0;
        for (const Fingerprint &fp : distinct) {
            if (!d_.index_.contains(fp)) {
                if (d_.index_.knows(fp)) { if (!c.tryBad) ++bad; }
                else ++unknown;
                continue;
            }
            if (!options_.packsExist && !(c.askHeld && d_.gcSeen_)) continue;
            bool there = false, couldNotTell = false;
            for (const PieceLocation &loc : d_.index_.locations(fp)) {
                if (d_.index_.isBad(fp, loc.packKey)) continue;
                const int here = d_.packThere(loc.packKey, c.asked());
                if (here == 1) { there = true; break; }
                if (here < 0) couldNotTell = true;
            }
            if (!there) {
                if (couldNotTell) undecided = true;
                else ++gone;
            }
        }
        if (unknown > 0 && options_.searchPacks && !searched) {
            searched = true;
            if (!c.listed) {
                c.listed = true;
                c.listOk = d_.index_.addNewPacks(d_.countedStore(), nullptr, d_.crypto()).ok();
                if (c.listOk) continue;
            }
            if (!c.listOk) undecided = true;
        }
        missing = bad + unknown + gone;
        if (missing == 0) a = undecided ? Availability::Unknown : Availability::Yes;
        else a = (bad + gone > 0 || (unknown > 0 && searched && !undecided)) ? Availability::No : Availability::Unknown;
        return;
    }
}

// The one place that decides "these bytes are in history, so replacing or removing them loses nothing". They count only if
// some put version of the path has the same content and every piece of it is still in the bucket (checkPieces says Yes for
// it). That holds for the version this computer last synced as well, which is one of the path's versions: a restore asks the
// same question about a file unchanged since the sync (with the snapshot's recipe, so the file is not read again). A version
// whose pieces are gone is no safe copy: the bytes are kept like unpublished ones. When no version is a safe copy but the bucket
// could not be asked about some (no connection, say), nothing is known: the caller must change nothing and try again later,
// since a copy made now might be one the drive already holds. `c` keeps the answers for the whole restore: each pack is asked about once, and the bucket's pack list read once.
History::Safety History::bytesAreSafeInHistory(const Recipe &bytes, const std::vector<VersionRef> &versions, Check &c) {
    struct Forced {
        HistoryOptions &o;
        bool search, exists;
        explicit Forced(HistoryOptions &options) : o(options), search(options.searchPacks), exists(options.packsExist) {
            o.searchPacks = true;
            o.packsExist = true;
        }
        ~Forced() { o.searchPacks = search; o.packsExist = exists; }
    } forced(options_);
    bool couldNotAsk = false;
    for (const VersionRef &v : versions) {
        if (v.kind != Change::Put || !sameContent(bytes, v.change().recipe)) continue;
        Availability av;
        uint64_t missing = 0;
        checkPieces(v, c, av, missing);
        if (av == Availability::Yes) return Safety::Safe;
        if (av == Availability::Unknown) couldNotAsk = true;
    }
    return couldNotAsk ? Safety::CannotTell : Safety::NotSafe;
}

std::vector<VersionRef> History::versionsForEntry(const std::string &path, const Device::Entry &e) {
    std::vector<VersionRef> out = d_.drive_->versionRefs(path);
    VersionRef own;
    if (!e.version.none() && d_.drive_->findVersion(e.version, own) && own.kind == Change::Put) {
        bool listed = false;
        for (const VersionRef &v : out) listed = listed || v.version == own.version;
        if (!listed) out.push_back(own);
    }
    std::string origin;
    if (e.conflictCopy) {
        const State &now = d_.currentState();
        auto cur = now.files.find(path);
        if (cur != now.files.end() && cur->second.conflictCopy) origin = cur->second.conflictOf;
    }
    if (!origin.empty() && origin != path)
        for (const VersionRef &v : d_.drive_->versionRefs(origin)) {
            bool listed = false;
            for (const VersionRef &w : out) listed = listed || w.version == v.version;
            if (!listed) out.push_back(v);
        }
    return out;
}

Result<VersionPage> History::versions(const std::string &path, uint64_t offset, size_t limit, PackAsk *ask) {
    Result<VersionPage> r;
    if (r.status = ensureOpen(); !r.status.ok()) return r;
    const uint64_t req0 = d_.storeRequestCount(), got0 = d_.storeBytesDownloaded();
    std::vector<VersionRef> refs = d_.drive_->versionRefs(path);
    const State &now = d_.currentState();
    auto cur = now.files.find(path);
    if (refs.empty() && cur != now.files.end() && cur->second.conflictCopy) {
        // A conflict copy is a name of this computer's state, not of any version yet: its one version is the one it
        // holds, which the original path also lists.
        for (const VersionRef &v : d_.drive_->versionRefs(cur->second.conflictOf))
            if (v.version == cur->second.version) refs.push_back(v);
    }
    const int64_t clock = d_.clockMs();
    r.value.total = refs.size();
    Check check;
    check.shared = ask;
    for (uint64_t k = offset; k < refs.size() && r.value.items.size() < limit; ++k) {
        const size_t i = refs.size() - 1 - size_t(k);  // newest first
        const VersionRef &v = refs[i];
        if (v.kind == Change::Folder) continue;
        VersionInfo vi;
        vi.id = v.version;
        vi.isDelete = v.kind == Change::Delete;
        vi.isCurrent = cur != now.files.end() && cur->second.version == v.version;
        vi.timeMs = v.timeMs;
        vi.computer = v.batch->deviceName;
        if (!vi.isDelete) {
            const Change &c = v.change();
            vi.size = c.recipe.size;
            vi.mtimeMs = c.mtimeMs;
            vi.executable = c.executable;
            checkPieces(v, check, vi.available, vi.piecesMissing);
        }
        const Batch *replacer = nullptr;
        for (size_t j = i + 1; j < refs.size(); ++j)
            if (refs[j].kind != Change::Folder) { vi.replacedAtMs = refs[j].timeMs; replacer = refs[j].batch.get(); break; }
        if (!vi.isCurrent && !vi.isDelete) keptWindow(replacer, clock, vi.keptUntilMs, vi.mayNotBeAvailable);
        r.value.items.push_back(std::move(vi));
    }
    r.value.cost = {d_.storeRequestCount() - req0, d_.storeBytesDownloaded() - got0};
    return r;
}

Result<DeletedPage> History::deleted(const std::string &folder, const DeletedCursor &after, size_t limit) {
    Result<DeletedPage> r;
    if (r.status = ensureOpen(); !r.status.ok()) return r;
    const uint64_t req0 = d_.storeRequestCount(), got0 = d_.storeBytesDownloaded();
    const State &now = d_.currentState();
    struct Cand {
        int64_t timeMs;
        std::string path;
        VersionRef lastPut, last;
    };
    // Newest deletion first; the same time goes by path. "Worse" ones are dropped from a heap of limit + 1.
    auto before = [](const Cand &a, const Cand &b) { return a.timeMs != b.timeMs ? a.timeMs > b.timeMs : a.path < b.path; };
    std::priority_queue<Cand, std::vector<Cand>, decltype(before)> heap(before);  // top is the worst kept
    uint64_t total = 0;
    ++pathScans_;
    d_.drive_->forEachPathTail([&](const PathTail &t) {
        if (!t.hasPut || !inFolder(*t.path, folder)) return;
        if (now.files.count(*t.path) || now.folders.count(*t.path)) return;
        ++total;
        Cand c{t.last.timeMs, *t.path, t.lastPut, t.last};
        if (!after.start && !(c.timeMs < after.timeMs || (c.timeMs == after.timeMs && c.path > after.path))) return;
        if (heap.size() <= limit) heap.push(std::move(c));
        else if (before(c, heap.top())) {
            heap.pop();
            heap.push(std::move(c));
        }
    });
    std::vector<Cand> kept;
    while (!heap.empty()) {
        kept.push_back(heap.top());
        heap.pop();
    }
    std::reverse(kept.begin(), kept.end());  // best first
    r.value.total = total;
    r.value.more = kept.size() > limit;
    if (r.value.more) kept.resize(limit);
    const int64_t clock = d_.clockMs();
    Check check;
    for (const Cand &c : kept) {
        DeletedFile f;
        f.path = c.path;
        f.deletedAtMs = c.timeMs;
        f.computer = c.last.batch->deviceName;
        f.lastSize = c.lastPut.change().recipe.size;
        f.lastMtimeMs = c.lastPut.change().mtimeMs;
        f.lastVersion = c.lastPut.version;
        checkPieces(c.lastPut, check, f.available, f.piecesMissing);
        keptWindow(c.last.batch.get(), clock, f.keptUntilMs, f.mayNotBeAvailable);
        r.value.items.push_back(std::move(f));
    }
    if (!kept.empty()) {
        r.value.next.start = false;
        r.value.next.timeMs = kept.back().timeMs;
        r.value.next.path = kept.back().path;
    }
    r.value.cost = {d_.storeRequestCount() - req0, d_.storeBytesDownloaded() - got0};
    return r;
}

Result<DiffTotals> History::diffAsOf(int64_t timeMs, const std::string &folder, bool packsExist,
                                     const std::function<bool(const DiffItem &)> &sink) {
    Result<DiffTotals> r;
    if (r.status = ensureOpen(); !r.status.ok()) return r;
    const uint64_t req0 = d_.storeRequestCount(), got0 = d_.storeBytesDownloaded();
    DiffTotals &t = r.value;
    t.stamp = stamp();
    t.stamp.asOfMs = timeMs;
    for (const auto &b : d_.drive_->batches()) t.batchesAsOf += b->timeMs <= timeMs;
    DriveState::AsOfCost ac;
    const std::shared_ptr<AsOfKept> keep = (asOfView(timeMs, ac), asOf_);   // held, so a sink that drops the view cannot free it
    const State &then = keep->view;
    const State &now = d_.currentState();
    t.peakEntries = ac.versions + ac.paths;
    t.peakIndexBytes = ac.bookkeepingBytes + ac.resultFiles * (sizeof(FileEntry) + 160);
    const bool saved = options_.packsExist;
    options_.packsExist = packsExist;
    Check check;
    check.askHeld = true;
    const std::set<std::string> contested = contestedPaths(now);
    const std::string from = folder.empty() ? std::string() : folder + "/";
    auto a = from.empty() ? then.files.begin() : then.files.lower_bound(from);
    auto b = from.empty() ? now.files.begin() : now.files.lower_bound(from);
    auto live = [&](std::map<std::string, FileEntry>::const_iterator it, const std::map<std::string, FileEntry> &m) {
        return it != m.end() && (from.empty() || it->first.compare(0, from.size(), from) == 0);
    };
    bool go = true;
    const std::shared_ptr<const LeaveOutList> left = d_.leaveOut();
    // A name on this computer's list is not part of a plan: an apply skips it, and counts it.
    auto skipped = [&](const std::string &path) {
        if (left->empty() || !left->matchesPath(path)) return false;
        ++t.leftOutFiles;
        return true;
    };
    auto emit = [&](DiffItem::Kind kind, const FileEntry &e, const FileEntry *nowE) {
        DiffItem it;
        it.kind = kind;
        it.path = e.path;
        it.size = e.size;
        it.nowSize = nowE ? nowE->size : 0;
        it.version = e.version;
        it.versionTimeMs = e.batch ? e.batch->timeMs : 0;
        if (kind != DiffItem::Newer) {
            VersionRef v;
            v.version = e.version;
            v.batch = e.batch;
            v.changeIndex = e.changeIndex;
            uint64_t missing = 0;
            checkPieces(v, check, it.available, missing);
            if (it.available != Availability::Yes) {
                ++t.unavailableFiles;
                t.unavailableBytes += e.size;
            }
        }
        if (kind == DiffItem::BringBack) { ++t.bringBackFiles; t.bringBackBytes += e.size; }
        else if (kind == DiffItem::GoBack) { ++t.goBackFiles; t.goBackBytes += e.size; }
        else {
            ++t.newerFiles;
            t.newerBytes += e.size;
            std::string why;
            FileFacts seen;
            it.unsaved = newerFate(e.path, false, contested, why, seen, check) == NewerFate::Keep;
            if (it.unsaved) ++t.newerUnsavedFiles;
            else if (seen.kind == FileFacts::Missing && d_.isOnlineOnly(e.path)) { it.onlineOnly = true; ++t.newerOnlineFiles; }
        }
        if (sink && !sink(it)) go = false;
    };
    while (go && (live(a, then.files) || live(b, now.files))) {
        const bool haveA = live(a, then.files), haveB = live(b, now.files);
        const int c = !haveA ? 1 : !haveB ? -1 : a->first.compare(b->first);
        if (c < 0) {
            if (!skipped(a->first)) emit(DiffItem::BringBack, a->second, nullptr);
            ++a;
        } else if (c > 0) {
            if (!skipped(b->first)) emit(DiffItem::Newer, b->second, nullptr);
            ++b;
        } else {
            if (sameFile(a->second, b->second)) ++t.sameFiles;
            else if (!skipped(a->first)) emit(DiffItem::GoBack, a->second, &b->second);
            ++a;
            ++b;
        }
    }
    t.stopped = !go;
    options_.packsExist = saved;
    t.cost = {d_.storeRequestCount() - req0, d_.storeBytesDownloaded() - got0};
    return r;
}

// ---------------------------------------------------------------------------------------------------------------
// Bringing back

void History::tally(FolderRestore &f, const RestoreOutcome &o) const {
    switch (o.result) {
    case RestoreResult::Restored: ++f.restored; f.bytes += o.bytes; break;
    case RestoreResult::AlreadyThere: ++f.alreadyThere; break;
    case RestoreResult::MissingPiece: ++f.missingPiece; break;
    case RestoreResult::NoSpace: ++f.noSpace; break;
    case RestoreResult::NameNotAllowed: ++f.badName; break;
    case RestoreResult::LeftOut: ++f.leftOut; break;
    case RestoreResult::Cancelled: case RestoreResult::Killed: break;
    default: ++f.otherFailures; break;
    }
    if (!o.keptAs.empty()) ++f.keptLocal;
    if (o.result != RestoreResult::Restored && o.result != RestoreResult::AlreadyThere && f.failures.size() < 1000) f.failures.push_back(o);
}

// The drive's known state has a live file under the folder `path` (at any depth).
// `removed`: files this restore itself took out of the folder meanwhile (they are not under it any more).
static bool driveFolderHoldsFile(const State &s, const std::string &path, const std::set<std::string> *removed) {
    const std::string from = path + "/";
    for (auto it = s.files.lower_bound(from); it != s.files.end() && it->first.compare(0, from.size(), from) == 0; ++it)
        if (!removed || !removed->count(it->first)) return true;
    return false;
}

struct History::HoldScope {
    History &h;
    ~HoldScope() { h.holdEnd(); }
};

Status History::holdBegin(std::vector<VersionId> versions) {
    holdLost_ = false;
    hold_ = d_.makeHold();
    if (!hold_) return Status::good();
    Status s = hold_->begin(std::move(versions));
    if (!s.ok()) hold_.reset();
    return s;
}

void History::holdEnd() {
    hold_.reset();   // removes the hold
    holdLost_ = false;
}

// Before a batch of wants: the hold is still there (a lost one ends the restore), and renewed when an hour is up.
bool History::holdOk() {
    if (!hold_) return true;
    if (!hold_->confirm()) {
        holdLost_ = true;
        return false;
    }
    return true;
}

void History::place(std::vector<Want> &wants, std::vector<RestoreOutcome> &out, const RestoreControl &control,
                    const std::set<std::string> *removed) {
    out.assign(wants.size(), RestoreOutcome());
    for (size_t i = 0; i < wants.size(); ++i) {
        out[i].result = RestoreResult::Cancelled;
        out[i].path = wants[i].target;
    }
    // Nothing may be written into a folder that is empty where files are recorded: the disk is probably away, and what is put there
    // would be put on the wrong disk, and would end the hold on the other files (docs/design.md, "An empty folder is not a deletion").
    uint64_t wouldDelete = 0;
    if (d_.held_ || d_.emptyNow(wouldDelete)) {
        for (RestoreOutcome &o : out) {
            o.result = RestoreResult::FolderEmpty;
        }
        return;
    }
    const fs::path tmpDir = d_.state_ / "restore";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);  // what a stopped restore left (one restore runs at a time on the device's thread)
    fs::create_directories(tmpDir, ec);
    auto stop = [&]() { return d_.pause_.load() || (control.cancelled && control.cancelled()); };
    FileStore fstore(d_.countedStore(), d_.index_, d_.options_.packTarget, d_.crypto(), d_.transferPool());
    fstore.setPause(&d_.pause_, &d_.pauseWake_);
    const FreeSpace space = d_.hooks.freeSpace ? d_.hooks.freeSpace(d_.folder_) : freeSpace(d_.folder_);
    const FreeSpace stateSpace = d_.hooks.freeSpace ? d_.hooks.freeSpace(d_.state_) : freeSpace(d_.state_);
    const bool sameDisk = !stateSpace.known || !space.known || (stateSpace.total == space.total);
    uint64_t room = space.available;
    const uint64_t reserve = d_.options_.reserveBytes ? d_.options_.reserveBytes : std::max<uint64_t>(uint64_t(1) << 30, space.total / 20);
    uint64_t stateRoom = stateSpace.available;
    const std::shared_ptr<const LeaveOutList> left = d_.leaveOut();
    constexpr uint64_t kChunkBytes = uint64_t(256) << 20;
    constexpr size_t kChunkFiles = 32;
    bool killed = false;
    Check safeCheck;   // which packs are in the bucket, asked once each for all the files of this restore
    std::vector<char> reported(wants.size(), 0);
    for (size_t from = 0; from < wants.size() && !killed;) {
        if (stop()) break;   // a stop is kept as a stop, whatever became of the hold
        // Before any piece of these files is read: the hold is there and young. A lost one ends the restore; each file left says so.
        if (!holdOk()) {
            for (size_t j = from; j < wants.size(); ++j) {
                if (out[j].result != RestoreResult::Cancelled) continue;
                out[j].result = RestoreResult::MissingPiece;
                out[j].detail = "the restore's hold on these versions is gone, so the drive may clean them up; the restore stopped";
            }
            break;
        }
        std::vector<size_t> ready;
        std::vector<FileStore::RestoreJob> jobs;
        std::vector<fs::path> tmps;
        uint64_t bytes = 0;
        size_t i = from;
        for (; i < wants.size() && ready.size() < kChunkFiles && bytes < kChunkBytes; ++i) {
            const Want &w = wants[i];
            RestoreOutcome &o = out[i];
            const Change &c = w.ref.change();
            if (w.ref.kind != Change::Put) { o.result = RestoreResult::NoSuchVersion; o.detail = "that version is a deletion"; continue; }
            o.bytes = c.recipe.size;
            // A name on this computer's list never goes onto this disk, whichever path it is the version of or is put at.
            if (!left->empty() && (left->matchesPath(w.target) || left->matchesPath(c.path))) {
                o.result = RestoreResult::LeftOut;
                o.detail = "the name is on this computer's Leave Out list";
                continue;
            }
            o.fault = pathFault(w.target);
            if (o.fault != PathFault::None) { o.result = RestoreResult::NameNotAllowed; o.detail = faultText(o.fault); continue; }
            // Every folder above the name must be a folder here (not a link, which could lead out of the drive).
            const fs::path dest = d_.folder_ / fs::u8path(w.target);
            {
                std::string why;
                const RestoreResult pf = parentFault(d_.folder_, w.target, why);
                if (pf != RestoreResult::Restored) { o.result = pf; o.detail = why; continue; }
            }
            const FileFacts here = fileFacts(dest);
            if (here.kind == FileFacts::Folder || here.kind == FileFacts::Link || here.kind == FileFacts::Other || here.kind == FileFacts::Unknown) {
                o.result = RestoreResult::InTheWay;
                o.detail = "something other than a file is at that name";
                continue;
            }
            // A folder of the drive with a live file under it is in the way as much as one on this disk: this computer may
            // not see it (it leaves those files out), and a file put at the name would lose to it and come back under another name.
            if (driveFolderHoldsFile(d_.currentState(), w.target, removed)) {
                o.result = RestoreResult::InTheWay;
                o.driveFolder = true;
                o.detail = "a folder of the drive is at that name, with files this computer does not have";
                continue;
            }
            if (here.kind == FileFacts::File && here.size == c.recipe.size && (!hasExecutableFlag() || here.executable == c.executable)) {
                Result<Recipe> cut = cutRecipe(dest, d_.crypto());
                if (cut.ok() && sameContent(cut.value, c.recipe)) { o.result = RestoreResult::AlreadyThere; continue; }
            }
            const uint64_t need = c.recipe.size;
            if (space.known && (room < reserve || need > room - reserve)) { o.result = RestoreResult::NoSpace; o.detail = "not enough room on the disk"; continue; }
            if (!sameDisk && stateSpace.known && need + (uint64_t(64) << 20) > stateRoom) { o.result = RestoreResult::NoSpace; o.detail = "not enough room for the temporary copy"; continue; }
            Check chk;
            chk.tryBad = true;
            Availability av;
            uint64_t missing = 0;
            const bool savedSearch = options_.searchPacks, savedExists = options_.packsExist;
            options_.searchPacks = true;
            options_.packsExist = false;
            checkPieces(w.ref, chk, av, missing);
            options_.searchPacks = savedSearch;
            options_.packsExist = savedExists;
            if (av == Availability::No) {
                o.result = RestoreResult::MissingPiece;
                o.detail = std::to_string(missing) + " piece(s) are not in the bucket";
                continue;
            }
            if (av == Availability::Unknown) {  // the search itself failed (no connection, say): nothing is known yet
                o.result = RestoreResult::Failed;
                o.detail = "the bucket could not be searched for the pieces";
                continue;
            }
            room -= std::min(room, need);
            if (!sameDisk) stateRoom -= std::min(stateRoom, need);
            bytes += need;
            ready.push_back(i);
            tmps.push_back(tmpDir / ("r" + std::to_string(++d_.tmpCounter_)));
        }
        from = i;
        if (ready.empty()) continue;
        jobs.resize(ready.size());
        for (size_t k = 0; k < ready.size(); ++k) {
            jobs[k].recipe = &wants[ready[k]].ref.change().recipe;
            jobs[k].tmp = tmps[k];
        }
        d_.progress_.setCurrentFile(wants[ready[0]].target);
        if (control.onStart) control.onStart(wants[ready[0]].target, wants[ready[0]].ref.change().recipe.size);
        const std::vector<Status> got = fstore.restoreMany(jobs);
        for (size_t k = 0; k < ready.size(); ++k) {
            RestoreOutcome &o = out[ready[k]];
            const Want &w = wants[ready[k]];
            if (!got[k].ok()) {
                std::error_code e2;
                fs::remove(tmps[k], e2);
                if (got[k].code == Status::Paused) { o.result = RestoreResult::Cancelled; continue; }
                const bool piece = got[k].code == Status::NotFound || got[k].code == Status::Corrupt;
                o.result = piece ? RestoreResult::MissingPiece : got[k].code == Status::LocalIo ? RestoreResult::NoSpace : RestoreResult::Failed;
                o.detail = got[k].message;
                continue;
            }
            if (killed) { std::error_code e2; fs::remove(tmps[k], e2); o.result = RestoreResult::Killed; continue; }
            if (killAt && killAt("fetched", w.target)) { killed = true; o.result = RestoreResult::Killed; continue; }
            if (stop()) { std::error_code e2; fs::remove(tmps[k], e2); o.result = RestoreResult::Cancelled; continue; }
            d_.progress_.setCurrentFile(w.target);
            if (k > 0 && control.onStart) control.onStart(w.target, w.ref.change().recipe.size);
            o = placeOne(w, tmps[k], safeCheck);
            if (o.result == RestoreResult::Killed) killed = true;
            else if (control.onFile) { control.onFile(o); reported[ready[k]] = true; }
        }
    }
    for (size_t k = 0; k < wants.size(); ++k) {
        const RestoreResult rr = out[k].result;
        if (!reported[k] && rr != RestoreResult::Cancelled && rr != RestoreResult::Killed) {
            if (control.onStart) control.onStart(out[k].path, out[k].bytes);
            if (control.onFile) control.onFile(out[k]);
        }
    }
    fs::remove_all(tmpDir, ec);
    d_.progress_.setCurrentFile(std::string());
    d_.pause_ = false;
}

// The fetched, checked file `tmp` goes to the name. A file already there gets a second name first (a hard link, or a
// durable copy where the system has none) and is looked at again under it: if it is the version this computer last
// synced, or has bytes of a version whose pieces are all in the bucket, it is not lost, so the second name goes after the new file is
// in place; otherwise it holds changes not published yet, and the second name becomes a kept copy beside the name, named
// as a conflict copy is. The name itself is never empty: the new file replaces it in one step, after the kept copy exists.
RestoreOutcome History::placeOne(const Want &w, const fs::path &tmp, Check &safeCheck) {
    RestoreOutcome o;
    o.path = w.target;
    o.bytes = w.ref.change().recipe.size;
    const Change &c = w.ref.change();
    std::error_code ec;
    const fs::path dest = d_.folder_ / fs::u8path(w.target);
    const std::string id8 = toHex(d_.id_).substr(0, 8);
    // The folders were checked when the restore was planned; they are looked at again now, so that one replaced by a
    // link or a file since then is refused, not written through.
    auto parents = [&]() {
        std::string why;
        const RestoreResult pf = parentFault(d_.folder_, w.target, why);
        if (pf == RestoreResult::Restored) return true;
        o.result = pf;
        o.detail = why;
        fs::remove(tmp, ec);
        return false;
    };
    if (!parents()) return o;
    fs::create_directories(dest.parent_path(), ec);
    if (ec) { o.result = RestoreResult::Failed; o.detail = "the folder could not be made: " + ec.message(); fs::remove(tmp, ec); return o; }
    if (!parents()) return o;
    // Next to its name, under a name the engine owns, so that the last step is a rename inside one folder.
    const fs::path stage = dest.parent_path() / fs::u8path(stageName(id8, ++d_.tmpCounter_));
    fs::rename(tmp, stage, ec);
    if (ec) {
        if (!copyFileDurably(tmp, stage)) {
            fs::remove(stage, ec);
            fs::remove(tmp, ec);
            o.result = RestoreResult::Failed;
            o.detail = "the file could not be moved into the folder";
            return o;
        }
        fs::remove(tmp, ec);
    }
    setModifiedTime(stage, d_.clockMs());
    setExecutable(stage, c.executable);
    if (!syncFile(stage)) { fs::remove(stage, ec); o.result = RestoreResult::Failed; o.detail = "the disk would not save the file"; return o; }
    if (killAt && killAt("staged", w.target)) { o.result = RestoreResult::Killed; return o; }
    // A restore is the person's act, and it begins before the file takes its name: the path is settled, and that is on the disk,
    // so that a stop at any later point can never let the next publish follow the drive and undo the restore (see Device::doubtful).
    if (!d_.personActed(w.target)) {
        fs::remove(stage, ec);
        o.result = RestoreResult::Failed;
        o.detail = "the disk would not save that this file was restored";
        return o;
    }
    if (killAt && killAt("settled", w.target)) { o.result = RestoreResult::Killed; return o; }
    // Online-only (design 4.8, C12, C14): the name is online-only here (Device::isOnlineOnly, the one predicate: a parked or waiting name in a kept
    // folder is not). The restored file becomes an edit based on the drive's head, so the H line goes down first, flushed, as a pull's
    // does: a stop between the rename and the record leaves the file with its facts and the start-up reconcile makes the entry, never a no-base put.
    bool adopt = false;
    if (d_.isOnlineOnly(w.target)) {
        const State &drive = d_.currentState();
        const auto head = drive.files.find(w.target);
        if (head != drive.files.end() && !head->second.conflictCopy) {
            const FileFacts sf = fileFacts(stage);
            SpareLine l;
            l.kind = 'H';
            l.atMs = d_.clockMs();
            l.path = w.target;
            l.version = head->second.version;
            l.size = sf.size;
            l.mtimeMs = sf.mtimeMs;
            if (Status hs = appendFreedIndex(d_.folder_, d_.id_, {l}); !hs.ok()) {
                fs::remove(stage, ec);
                o.result = RestoreResult::Failed;
                o.detail = "the disk would not save the note that this file is being restored";
                return o;
            }
            adopt = true;
            if (killAt && killAt("hline", w.target)) { o.result = RestoreResult::Killed; return o; }
        }
    }
    bool placed = false;
    for (int attempt = 0; attempt < 3 && !placed; ++attempt) {
        const FileFacts before = fileFacts(dest);
        if (before.kind == FileFacts::Missing) {
            const MoveResult m = moveNoReplace(stage, dest);
            if (m == MoveResult::Moved) {
                placed = true;
                if (adopt && killAt && killAt("placed", w.target)) { o.result = RestoreResult::Killed; return o; }
                break;
            }
            if (m == MoveResult::Exists) continue;  // a file appeared in the instant since the look
            fs::remove(stage, ec);
            o.result = RestoreResult::Failed;
            o.detail = "the file could not be put in place";
            return o;
        }
        if (before.kind != FileFacts::File) { fs::remove(stage, ec); o.result = RestoreResult::InTheWay; o.detail = "something other than a file is at that name"; return o; }
        // The second name: the file stays where it is.
        const fs::path q = asidePath(dest, id8, ++d_.tmpCounter_, testPathLimit ? testPathLimit : kMaxPathBytes);
        if (q.empty()) { fs::remove(stage, ec); o.result = RestoreResult::Failed; o.detail = "the path is too long to give the old file a second name"; return o; }
        if (!asideMakeRoom(q)) { fs::remove(stage, ec); o.result = RestoreResult::Failed; o.detail = "the file there could not be set aside"; return o; }
        if (fileFacts(q).kind != FileFacts::Missing) { asideDropRoom(q); continue; }
        bool linked = true;
        {
            std::error_code lec;
            makeHardLink(dest, q, lec);
            if (lec) {
                linked = false;
                if (!copyFileDurably(dest, q)) {
                    removeAside(q, ec);
                    fs::remove(stage, ec);
                    o.result = RestoreResult::Failed;
                    o.detail = "the file there could not be copied aside";
                    return o;
                }
                setModifiedTime(q, before.mtimeMs);
            }
        }
        // It is still the file that was looked at (not replaced between the look and the second name)?
        const FileFacts at = fileFacts(dest);
        if (at.kind != FileFacts::File || at.size != before.size || at.mtimeMs != before.mtimeMs || at.inode != before.inode) { removeAside(q, ec); continue; }
        if (killAt && killAt("aside", w.target)) { o.result = RestoreResult::Killed; return o; }
        // Is what is there safe in the bucket? The snapshot's version unchanged since the look, or bytes that
        // a version of this path already has.
        const FileFacts now = fileFacts(q);
        Safety safety = Safety::NotSafe;
        if (now.kind == FileFacts::File && now.size == before.size && now.mtimeMs == before.mtimeMs && (!linked || sameIdentity(now, before))) {
            auto e = d_.snap_.files.find(w.target);
            const bool unchanged = e != d_.snap_.files.end() && now.size == e->second.recipe.size && now.mtimeMs == e->second.mtimeMs && Device::trusted(e->second, before);
            // Unchanged since the sync is no proof that the bucket still holds that version: its pieces are asked about too.
            if (unchanged) safety = bytesAreSafeInHistory(e->second.recipe, versionsForEntry(w.target, e->second), safeCheck);
            else {
                Result<Recipe> cut = cutRecipe(q, d_.crypto());
                if (cut.ok()) safety = bytesAreSafeInHistory(cut.value, e != d_.snap_.files.end() ? versionsForEntry(w.target, e->second) : d_.drive_->versionRefs(w.target), safeCheck);
            }
        }
        if (safety == Safety::CannotTell) {  // the bucket could not be asked: the file stays as it is, with no copy, and the restore can be run again
            removeAside(q, ec);
            fs::remove(stage, ec);
            o.result = RestoreResult::Failed;
            o.detail = "the bucket could not be searched for the pieces";
            return o;
        }
        const bool safe = safety == Safety::Safe;
        if (!safe) {
            // Unpublished bytes: they stay, beside the name, and the next publish records them as a file of their own.
            // A stopped attempt may have made the copy already: then that one is the kept copy, and no second is made.
            std::string kept = findKeptCopy(dest, w.target, q);
            if (!kept.empty()) {
                removeAside(q, ec);
            } else {
                bool done = false;
                for (int n = 1; n < 1000 && !done; ++n) {
                    if (!conflictNameFor(w.target, d_.name_, d_.clockMs(), n, kept)) break;
                    const MoveResult m = moveNoReplace(q, d_.folder_ / fs::u8path(kept));
                    if (m == MoveResult::Moved) done = true;
                    else if (m != MoveResult::Exists) break;
                }
                if (!done) {  // no name fits: the file stays, and nothing is restored
                    removeAside(q, ec);
                    fs::remove(stage, ec);
                    o.result = RestoreResult::Failed;
                    o.detail = "the file there has changes that are not saved yet, and no name was free to keep them under";
                    return o;
                }
            }
            o.keptAs = kept;
            asideDropRoom(q);
            if (killAt && killAt("kept", w.target)) { o.result = RestoreResult::Killed; return o; }
        }
        // Still the same file at the name? Then the new one replaces it in one step.
        const FileFacts last = fileFacts(dest);
        if (last.kind != FileFacts::File || last.size != before.size || last.mtimeMs != before.mtimeMs || last.inode != before.inode) {
            fs::remove(stage, ec);
            if (safe) removeAside(q, ec);
            o.result = RestoreResult::Failed;
            o.detail = "another program changed the file there; nothing was changed";
            return o;
        }
        if (!replaceFile(stage, dest, ec)) {
            fs::remove(stage, ec);
            if (safe) removeAside(q, ec);
            o.result = RestoreResult::Failed;
            o.detail = "the file could not be put in place";
            return o;
        }
        placed = true;
        if (killAt && killAt("placed", w.target)) { o.result = RestoreResult::Killed; return o; }
        if (safe) removeAside(q, ec);
    }
    if (!placed) {  // the name was taken again and again: nothing was changed
        fs::remove(stage, ec);
        o.result = RestoreResult::Failed;
        o.detail = "the file is not in place";
        return o;
    }
    const FileFacts in = fileFacts(dest);
    if (in.kind != FileFacts::File || in.size != c.recipe.size) {
        o.result = RestoreResult::Failed;
        o.detail = "the file is not in place";
        return o;
    }
    // The record of it: the drive's head with a stamp of 0, so that the next publish reads the file and journals an edit based on the head.
    if (adopt) {
        if (killAt && killAt("inplace", w.target)) { o.result = RestoreResult::Killed; return o; }
        if (!d_.adoptAsEdit(w.target)) {
            // (the file is in place and the H line names it, so the next start makes the record; the person is told it did not finish)
            o.result = RestoreResult::Failed;
            o.detail = "the file was put back, but it changed just after, so it was not marked as your edit; check the file";
            return o;
        }
        if (killAt && killAt("adopted", w.target)) { o.result = RestoreResult::Killed; return o; }
    }
    syncFolder(dest.parent_path());
    o.result = RestoreResult::Restored;
    return o;
}

// A file beside `dest` named as a conflict copy of it, with the same bytes as `like`: what an attempt that was
// stopped after it made the kept copy left. Empty if there is none. Only files of the same size are read.
std::string History::findKeptCopy(const fs::path &dest, const std::string &target, const fs::path &like) {
    std::error_code ec;
    const uint64_t size = fileFacts(like).size;
    const std::string leaf = dest.filename().u8string();
    const size_t dot = leaf.rfind('.');
    const size_t stem = dot == std::string::npos || dot == 0 || dot + 1 == leaf.size() ? leaf.size() : dot;  // as the conflict name splits it
    const size_t slash = target.rfind('/');
    const std::string dir = slash == std::string::npos ? std::string() : target.substr(0, slash + 1);
    int seen = 0;
    for (fs::directory_iterator it(dest.parent_path(), ec), end; !ec && it != end && seen < 5000; it.increment(ec), ++seen) {
        const std::string name = it->path().filename().u8string();
        if (name == leaf || name.compare(0, 4, ".jd-") == 0) continue;
        // Only a copy of this very file: what comes before the last mark is the start of its name (a long name is cut).
        const size_t m1 = name.rfind(" (changed on "), m2 = name.rfind(" (kept copy ");
        const size_t mark = m1 == std::string::npos ? m2 : m2 == std::string::npos ? m1 : std::max(m1, m2);
        if (mark == std::string::npos || mark > stem || leaf.compare(0, mark, name, 0, mark) != 0 || mark < std::min<size_t>(stem, 20)) continue;
        const FileFacts f = fileFacts(it->path());
        if (f.kind != FileFacts::File || f.size != size || !sameBytes(it->path(), like)) continue;
        return dir + name;
    }
    return std::string();
}

RestoreOutcome History::restoreRef(const VersionRef &ref, const std::string &target, const RestoreControl &control) {
    std::vector<Want> wants(1);
    wants[0].target = target;
    wants[0].ref = ref;
    std::vector<RestoreOutcome> out;
    place(wants, out, control);
    return out[0];
}

RestoreOutcome History::restoreVersion(const std::string &path, const VersionId &version, const std::string &saveAs,
                                       const RestoreControl &control) {
    RestoreOutcome o;
    o.path = saveAs.empty() ? path : saveAs;
    if (Status st = ensureOpen(); !st.ok()) { o.detail = st.message; return o; }
    for (const VersionRef &v : d_.drive_->versionRefs(path))
        if (v.version == version && v.kind == Change::Put) return restoreRef(v, o.path, control);
    o.result = RestoreResult::NoSuchVersion;
    o.detail = "this path has no such version";
    return o;
}

RestoreOutcome History::restoreDeleted(const std::string &path, const std::string &saveAs, const RestoreControl &control) {
    RestoreOutcome o;
    o.path = saveAs.empty() ? path : saveAs;
    if (Status st = ensureOpen(); !st.ok()) { o.detail = st.message; return o; }
    const std::vector<VersionRef> refs = d_.drive_->versionRefs(path);
    for (size_t i = refs.size(); i-- > 0;)
        if (refs[i].kind == Change::Put) return restoreRef(refs[i], o.path, control);
    o.result = RestoreResult::NoSuchVersion;
    o.detail = "this path never held a file";
    return o;
}

FolderRestore History::restoreDeletedFolder(const std::string &folder, const RestoreControl &control) {
    FolderRestore f;
    if (f.status = ensureOpen(); !f.status.ok()) return f;
    const uint64_t req0 = d_.storeRequestCount(), got0 = d_.storeBytesDownloaded();
    // One scan of the drive's paths finds every deleted file under the folder (a path and one version reference each, not
    // the pieces); the files are then restored in groups. Newest deletion first, as deleted() lists them.
    struct Cand {
        int64_t timeMs;
        std::string path;
        VersionRef lastPut;
    };
    std::vector<Cand> found;
    {
        const State &now = d_.currentState();
        ++pathScans_;
        d_.drive_->forEachPathTail([&](const PathTail &t) {
            if (!t.hasPut || !inFolder(*t.path, folder)) return;
            if (now.files.count(*t.path) || now.folders.count(*t.path)) return;
            found.push_back({t.last.timeMs, *t.path, t.lastPut});
        });
    }
    std::sort(found.begin(), found.end(), [](const Cand &a, const Cand &b) { return a.timeMs != b.timeMs ? a.timeMs > b.timeMs : a.path < b.path; });
    for (const Cand &c : found) {
        ++f.filesTotal;
        f.bytesTotal += c.lastPut.change().recipe.size;
    }
    if (control.onTotal) control.onTotal(f.filesTotal, f.bytesTotal);
    HoldScope holdScope{*this};
    {
        std::vector<VersionId> held;
        held.reserve(found.size());
        for (const Cand &c : found) held.push_back(c.lastPut.version);
        if (f.status = holdBegin(std::move(held)); !f.status.ok()) return f;
    }
    for (size_t at = 0; at < found.size() && !holdLost_;) {
        std::vector<Want> wants;
        for (size_t end = std::min(found.size(), at + 64); at < end; ++at) {
            Want w;
            w.target = found[at].path;
            w.ref = found[at].lastPut;
            wants.push_back(std::move(w));
        }
        std::vector<RestoreOutcome> out;
        place(wants, out, control);
        bool stalled = false;   // a hold lost in this batch: from the first file refused for it on, nothing was finished
        for (const RestoreOutcome &o : out) {
            if (o.result == RestoreResult::Cancelled || o.result == RestoreResult::Killed) { f.cancelled = true; continue; }
            tally(f, o);
            if (holdLost_ && o.result == RestoreResult::MissingPiece) stalled = true;
            if (!stalled) f.resumeAfter = o.path;
        }
        if (f.cancelled) break;
    }
    if (holdLost_) f.status = Status::error(Status::NotFound, "the restore's hold was removed from the drive, so the restore stopped");
    f.cost = {d_.storeRequestCount() - req0, d_.storeBytesDownloaded() - got0};
    return f;
}

std::set<std::string> History::contestedPaths(const State &now) {
    std::set<std::string> out;
    for (const auto &kv : now.files)
        if (kv.second.conflictCopy) { out.insert(kv.first); out.insert(kv.second.conflictOf); }
    return out;
}

History::NewerFate History::newerFate(const std::string &path, bool full, const std::set<std::string> &contested, std::string &why, FileFacts &seen, Check &safeCheck) {
    const RestoreResult pf = parentFault(d_.folder_, path, why);
    if (pf != RestoreResult::Restored) return NewerFate::Keep;
    const fs::path dest = d_.folder_ / fs::u8path(path);
    seen = fileFacts(dest);
    if (seen.kind == FileFacts::Missing) return NewerFate::Gone;
    if (seen.kind == FileFacts::Folder) return NewerFate::Gone;   // no file is here now (a stopped run took it out, or the person made a folder): nothing to keep or move, and the folder is never touched
    if (seen.kind != FileFacts::File) { why = "it is not an ordinary file"; return NewerFate::Keep; }
    // Taking out one of several live versions of a path retires only that one: another would take the name back.
    if (contested.count(path) || d_.drive_->liveHeads(path) > 1) { why = "the name has a conflict, with more than one version of it live"; return NewerFate::Keep; }
    auto e = d_.snap_.files.find(path);
    // The version this computer last synced, unchanged on disk (the same test a restore uses before it replaces a file).
    if (e != d_.snap_.files.end() && d_.unchangedOnDisk(dest, seen, e->second)) {
        const Safety s = bytesAreSafeInHistory(e->second.recipe, versionsForEntry(path, e->second), safeCheck);
        if (s == Safety::Safe) return NewerFate::Safe;
        why = s == Safety::CannotTell ? "the drive could not be asked whether it holds all the pieces of this version, try again"
                                      : "the drive no longer holds all the pieces of this version";
        return NewerFate::Keep;
    }
    // Without a record of it here, taking it out would journal nothing: the next pull would bring it back. It stays.
    if (e == d_.snap_.files.end()) { why = "this computer has not recorded it as synced yet"; return NewerFate::Keep; }
    why = "it has changes that are not saved to the drive yet";
    if (!full) return NewerFate::Keep;
    Result<Recipe> cut = cutRecipe(dest, d_.crypto());
    if (!cut.ok()) return NewerFate::Keep;
    const Safety s = bytesAreSafeInHistory(cut.value, versionsForEntry(path, e->second), safeCheck);
    if (s == Safety::Safe) return NewerFate::Safe;
    if (s == Safety::CannotTell) why = "the drive could not be asked whether it holds these bytes, try again";
    return NewerFate::Keep;
}

// The files in the folder now that did not exist then, in path order: each whose bytes are safe in the drive is taken out of the
// folder (the next publish records a delete). Then the folders that did not exist then and that this left empty.
void History::removeNewerFiles(const State &then, const State &now, const std::string &folder, const ApplyOptions &options,
                               const RestoreControl &control, FolderRestore &f, std::set<std::string> *removed) {
    f.resumeInRemovals = true;
    f.resumeAfter.clear();
    auto stop = [&]() { return d_.pause_.load() || (control.cancelled && control.cancelled()); };
    const std::string from = folder.empty() ? std::string() : folder + "/";
    const std::set<std::string> contested = contestedPaths(now);
    Check safeCheck;
    const std::shared_ptr<const LeaveOutList> left = d_.leaveOut();
    std::set<std::string> parents;
    // Online-only newer files (design 4.8, C14: only Device::isOnlineOnly) have no file here: they go with deleteOnline, a chunk at a time, one batch each.
    // The resume point does not pass a name whose Delete is not durable yet: while a chunk waits, later names only move `afterChunk`.
    std::vector<OnlineDelete> chunk;
    std::vector<uint64_t> chunkBytes;
    std::string afterChunk;
    auto advance = [&](const std::string &p) { (chunk.empty() ? f.resumeAfter : afterChunk) = p; };
    // False: stop here (cancelled, or the batch failed: `f.status` says). The chunk is gone either way; what was not made durable is redone by a resume.
    auto flushChunk = [&]() -> bool {
        if (chunk.empty()) return true;
        std::vector<OnlineDelete> asked;
        asked.swap(chunk);
        const std::string last = afterChunk;
        Result<DeleteOnlineSummary> r = d_.deleteOnline(asked, stop);
        if (!r.ok()) { f.status = r.status; f.cancelled = true; return false; }
        const DeleteOnlineSummary &sum = r.value;
        if (!sum.refused.empty()) { f.status = Status::error(Status::BadArgument, sum.refused); f.cancelled = true; return false; }
        if (sum.stopped) { f.cancelled = true; return false; }
        f.resumeAfter = last;
        for (size_t i = 0; i < asked.size(); ++i) {
            RestoreOutcome o;
            o.path = asked[i].path;
            o.bytes = chunkBytes[i];
            if (sum.results[i] == OnlineDeleteResult::Deleted) {
                o.result = RestoreResult::MovedToDeleted;
                ++f.movedToDeleted;
                if (removed) removed->insert(o.path);
            } else {
                o.result = RestoreResult::NewerKept;
                switch (sum.results[i]) {
                case OnlineDeleteResult::HeadMoved: o.detail = "another computer changed it since the plan was made"; break;
                case OnlineDeleteResult::Conflict: o.detail = "the name has a conflict, with more than one version of it live"; break;
                case OnlineDeleteResult::PiecesMissing: o.detail = "the drive no longer holds all the pieces of this version"; break;
                case OnlineDeleteResult::OnThisComputer: case OnlineDeleteResult::HasEntry: o.detail = "this computer has a file of that name"; break;
                default: o.detail = "it is no longer an online-only file"; break;
                }
                ++f.newerKept;
                if (f.failures.size() < 1000) f.failures.push_back(o);
            }
            if (control.onFile) control.onFile(o);
            if (o.result == RestoreResult::MovedToDeleted && killAt && killAt("removed", o.path)) { f.cancelled = true; return false; }
        }
        chunkBytes.clear();
        return true;
    };
    std::string lastSeen;
    for (auto b = from.empty() ? now.files.begin() : now.files.lower_bound(from);;) {
        if (chunk.size() >= d_.options_.changesPerBatch) {
            if (!flushChunk()) return;
            b = d_.currentState().files.upper_bound(lastSeen);   // (the drive's state was rebuilt: the old position is not safe to use)
        }
        if (b == now.files.end()) break;
        const auto cur = b++;
        lastSeen = cur->first;
        if (!from.empty() && cur->first.compare(0, from.size(), from) != 0) break;
        if (then.files.count(cur->first)) continue;
        if (!left->empty() && left->matchesPath(cur->first)) {   // left out here: never taken out of this folder
            if (!(options.afterInRemovals && !options.after.empty() && cur->first <= options.after)) ++f.leftOut;
            continue;
        }
        for (size_t slash = cur->first.find('/'); slash != std::string::npos; slash = cur->first.find('/', slash + 1)) {
            const std::string dir = cur->first.substr(0, slash);
            if (dir.size() + 1 >= from.size() && (folder.empty() || dir.size() >= folder.size())) parents.insert(dir);
        }
        if (options.afterInRemovals && !options.after.empty() && cur->first <= options.after) continue;
        const std::string &path = cur->first;
        if (stop()) { f.cancelled = true; return; }
        if (control.onStart) control.onStart(path, cur->second.size);
        if (killAt && killAt("removing", path)) { f.cancelled = true; return; }
        RestoreOutcome o;
        o.path = path;
        o.bytes = cur->second.size;
        std::string why;
        FileFacts seen;
        NewerFate fate = newerFate(path, true, contested, why, seen, safeCheck);
        const fs::path dest = d_.folder_ / fs::u8path(path);
        if (fate == NewerFate::Gone && seen.kind == FileFacts::Missing && d_.isOnlineOnly(path)) {
            chunk.push_back({path, cur->second.version});
            chunkBytes.push_back(cur->second.size);
            afterChunk = path;
            continue;
        }
        if (fate == NewerFate::Safe) {
            // Still the file that was judged? Then it goes.
            const FileFacts last = fileFacts(dest);
            std::error_code ec;
            if (last.kind != FileFacts::File || last.size != seen.size || last.mtimeMs != seen.mtimeMs || last.inode != seen.inode || last.changeNs != seen.changeNs) {
                fate = NewerFate::Keep;
                why = "it was changed while it was being looked at";
            } else if (!fs::remove(dest, ec) || ec) {
                fate = NewerFate::Keep;
                why = "it could not be removed";
            }
        }
        if (fate == NewerFate::Gone) { advance(path); continue; }   // already gone (an earlier run took it out)
        if (fate == NewerFate::Keep) {
            o.result = RestoreResult::NewerKept;
            o.detail = why;
            ++f.newerKept;
            if (f.failures.size() < 1000) f.failures.push_back(o);
        } else {
            if (killAt && killAt("removed", path)) { f.cancelled = true; return; }
            syncFolder(dest.parent_path());
            o.result = RestoreResult::MovedToDeleted;
            ++f.movedToDeleted;
            if (removed) removed->insert(path);
        }
        advance(path);
        if (control.onFile) control.onFile(o);
    }
    if (!flushChunk()) return;
    // Deepest first, so a folder that held only another folder goes after it.
    std::vector<std::string> dirs;
    for (const std::string &dir : parents)
        if (!then.folders.count(dir)) dirs.push_back(dir);
    std::sort(dirs.begin(), dirs.end(), [](const std::string &a, const std::string &b) { return a.size() != b.size() ? a.size() > b.size() : a < b; });
    for (const std::string &dir : dirs) {
        std::string why;
        if (parentFault(d_.folder_, dir + "/x", why) != RestoreResult::Restored) continue;
        const fs::path at = d_.folder_ / fs::u8path(dir);
        if (fileFacts(at).kind != FileFacts::Folder) continue;
        std::error_code ec;
        fs::remove(at, ec);   // only an empty folder goes: anything in it, a file the drive does not hold too, keeps it
    }
}

FolderRestore History::applyAsOf(int64_t timeMs, const std::string &folder, const ApplyOptions &options, const RestoreControl &control) {
    FolderRestore f;
    if (f.status = ensureOpen(); !f.status.ok()) return f;
    DriveStamp mine = stamp();
    mine.asOfMs = timeMs;
    if (options.checkStamp && !(options.stamp == mine)) {
        f.status = Status::error(Status::BadArgument, options.stamp.asOfMs != mine.asOfMs ? "the plan was made for another moment"
                                                                                           : "the drive has changed since the plan was made");
        f.driveChanged = true;
        return f;
    }
    const uint64_t req0 = d_.storeRequestCount(), got0 = d_.storeBytesDownloaded();
    std::vector<Want> wants;
    std::vector<RestoreOutcome> out;
    // With removeNewer, a name that failed only because a folder stands there is tried once more after the newer files are
    // taken out (the folder may have held only those): its outcome is counted after that, not now.
    std::vector<Want> retryWants;
    std::vector<RestoreOutcome> retryFirst;
    std::string resumeBeforeRetry;   // resumeAfter as it stood before the first file that waits for its second try
    constexpr size_t kMaxRetries = 1000;
    // A name that may be tried again is reported once, with its last outcome, not twice.
    RestoreControl firstControl = control;
    if (options.removeNewer)
        firstControl.onFile = [&](const RestoreOutcome &o) {
            if (control.onFile && o.result != RestoreResult::InTheWay) control.onFile(o);
        };
    auto flush = [&]() {
        if (wants.empty()) return;
        place(wants, out, firstControl);
        bool stalled = false;   // a hold lost in this batch: the files from the first one refused for it on were not finished
        for (size_t i = 0; i < out.size(); ++i) {
            const RestoreOutcome &o = out[i];
            if (holdLost_ && o.result == RestoreResult::MissingPiece) stalled = true;
            if (o.result == RestoreResult::Cancelled || o.result == RestoreResult::Killed) { f.cancelled = true; continue; }
            if (options.removeNewer && o.result == RestoreResult::InTheWay && retryWants.size() < kMaxRetries) {
                if (retryWants.empty()) resumeBeforeRetry = f.resumeAfter;
                retryWants.push_back(wants[i]);
                retryFirst.push_back(o);
                if (!f.cancelled) f.resumeAfter = o.path;
                continue;
            }
            if (options.removeNewer && o.result == RestoreResult::InTheWay && control.onFile) control.onFile(o);   // past the cap: reported now
            tally(f, o);
            if (!f.cancelled && !stalled) f.resumeAfter = o.path;
        }
        wants.clear();
    };
    // Items are taken in path order, so a cancel leaves a clean line: everything up to resumeAfter is done.
    DriveState::AsOfCost ac;
    asOfView(timeMs, ac);
    const std::shared_ptr<AsOfKept> keep = asOf_;
    const State &then = keep->view;
    const State &now = d_.currentState();
    const std::shared_ptr<const LeaveOutList> left = d_.leaveOut();
    const std::string from = folder.empty() ? std::string() : folder + "/";
    // The hold names every version this restore will read, before it reads any (the same walk as the one below).
    HoldScope holdScope{*this};
    {
        std::vector<VersionId> held;
        if (d_.gcSeen_ && !options.afterInRemovals) {
            for (auto a = from.empty() ? then.files.begin() : then.files.lower_bound(from); a != then.files.end(); ++a) {
                if (!from.empty() && a->first.compare(0, from.size(), from) != 0) break;
                if (!options.after.empty() && a->first <= options.after) continue;
                auto b = now.files.find(a->first);
                if (b != now.files.end() && sameFile(a->second, b->second)) continue;
                if (!left->empty() && left->matchesPath(a->first)) continue;
                held.push_back(a->second.version);
            }
        }
        if (f.status = holdBegin(std::move(held)); !f.status.ok()) {
            if (asOf_ == keep) asOf_.reset();
            return f;
        }
    }
    for (auto a = from.empty() ? then.files.begin() : then.files.lower_bound(from); a != then.files.end() && !options.afterInRemovals; ++a) {
        if (!from.empty() && a->first.compare(0, from.size(), from) != 0) break;
        if (!options.after.empty() && a->first <= options.after) continue;
        auto b = now.files.find(a->first);
        if (b != now.files.end() && sameFile(a->second, b->second)) continue;
        if (!left->empty() && left->matchesPath(a->first)) {   // left out here: neither brought back nor put back
            ++f.leftOut;
            continue;
        }
        Want w;
        w.target = a->first;
        w.ref.version = a->second.version;
        w.ref.kind = Change::Put;
        w.ref.batch = a->second.batch;
        w.ref.changeIndex = a->second.changeIndex;
        w.ref.timeMs = a->second.batch ? a->second.batch->timeMs : 0;
        wants.push_back(std::move(w));
        if (wants.size() >= 64) flush();
        if (f.cancelled || holdLost_) break;
    }
    if (!f.cancelled && !holdLost_) flush();
    std::set<std::string> removed;
    // Taking the newer files out is the one step that cannot be undone, and the second try reads the hold's versions again: the hold is
    // asked about before either. A lost one removes nothing.
    if (!f.cancelled && !holdLost_ && options.removeNewer) holdOk();
    if (!f.cancelled && !holdLost_ && options.removeNewer) {
        // The removals are the person's own act: they are not held (see Device::recordOwnRemoval). A folder that is already held, or
        // found empty where files are recorded, takes none.
        uint64_t wouldDelete = 0;
        if (d_.held_ || d_.emptyNow(wouldDelete)) {
            f.status = Status::error(Status::BadArgument, "the folder is empty, and held files at the last sync");
            f.folderEmpty = true;
        } else {
            std::vector<std::string> candidates;  // the files this restore may remove: written down before the first goes
            for (auto b = from.empty() ? now.files.begin() : now.files.lower_bound(from); b != now.files.end(); ++b) {
                if (!from.empty() && b->first.compare(0, from.size(), from) != 0) break;
                if (then.files.count(b->first) || (!left->empty() && left->matchesPath(b->first))) continue;
                candidates.push_back(b->first);
            }
            if (candidates.empty() || (f.status = d_.recordOwnRemoval(candidates)).ok()) {
                removeNewerFiles(then, now, folder, options, control, f, &removed);
                // A restore that ran to its end says which of them went. One that was stopped leaves the record unfinished, and an
                // unfinished record lets nothing out (the next start drops it).
                if (!f.cancelled && !candidates.empty()) d_.finishOwnRemoval(candidates);
            }
        }
    }
    if (!retryWants.empty()) {
        // A hold lost before this point leaves these files unfinished: each is reported (it was held back above) and counted.
        const bool lostBefore = holdLost_;
        std::vector<RestoreOutcome> again;
        if (!f.cancelled && !lostBefore) {
            // The first look already reported these names: only a name that is now placed is reported again.
            RestoreControl second = control;
            second.onFile = [&](const RestoreOutcome &o) { if (control.onFile && o.result != RestoreResult::InTheWay) control.onFile(o); };
            place(retryWants, again, second, &removed);
        }
        for (size_t i = 0; i < retryFirst.size(); ++i) {
            const bool ran = i < again.size() && again[i].result != RestoreResult::Cancelled && again[i].result != RestoreResult::Killed;
            if (!ran && !again.empty()) f.cancelled = true;
            RestoreOutcome last = ran ? again[i] : retryFirst[i];
            if (lostBefore) {
                last.result = RestoreResult::MissingPiece;
                last.detail = "the restore's hold on these versions is gone, so the drive may clean them up; the restore stopped";
                if (control.onFile) control.onFile(last);
            } else if (last.result == RestoreResult::InTheWay && control.onFile) {
                control.onFile(last);
            }
            tally(f, last);
        }
        // The resume point never passes a file that was not finished: a restore that lost its hold starts again at the first of them
        // (the files after it that were placed are found there, and cost nothing).
        if (holdLost_) {
            f.resumeAfter = resumeBeforeRetry;
            f.resumeInRemovals = false;
        }
    }
    if (holdLost_) f.status = Status::error(Status::NotFound, "the restore's hold was removed from the drive, so the restore stopped");
    if (asOf_ == keep) asOf_.reset();   // a restore is over: the view goes (a resume builds it again)
    f.cost = {d_.storeRequestCount() - req0, d_.storeBytesDownloaded() - got0};
    return f;
}

}  // namespace jd
