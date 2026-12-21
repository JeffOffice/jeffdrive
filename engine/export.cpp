#include "export.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <chrono>
#include <fstream>
#include <random>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_set>
#include "filestore.h"
#include "pack.h"
#include "platform.h"

namespace jd {
namespace fs = std::filesystem;

namespace {

constexpr size_t kMaxFailuresKept = 1000;
constexpr size_t kMaxMarkerBytes = 4096;
constexpr const char *kScratchPrefix = "jeffdrive-export-";
constexpr int64_t kStaleScratchMs = int64_t(24) * 3600 * 1000;

// Asks the caller whether to stop. It may be asked from any thread (the store's, the fetch workers'), one at a time; once it
// has said yes it stays yes, and a fetch that is waiting is woken.
struct CancelPoll {
    explicit CancelPoll(const std::function<bool()> &f) : fn(f) {}
    bool poll() {
        if (flag.load()) return true;
        if (!fn) return false;
        std::lock_guard<std::mutex> lock(m);
        if (!flag.load() && fn()) {
            flag = true;
            wake.notify();
        }
        return flag.load();
    }
    const std::function<bool()> &fn;
    std::mutex m;
    std::atomic<bool> flag{false};
    FileStore::Wake wake;
};

// The bucket as an export sees it: every read goes through (unless the caller has asked to stop: then it is answered with
// Paused, which ends the opening of the drive early), every write is refused and counted.
class ReadOnlyStore : public ObjectStore {
public:
    explicit ReadOnlyStore(ObjectStore &inner, CancelPoll *cancel = nullptr) : inner_(inner), cancel_(cancel) {}
    Status put(const std::string &, const Bytes &) override { return refuse(); }
    Status putIfAbsent(const std::string &, const Bytes &) override { return refuse(); }
    Result<Bytes> get(const std::string &k) override {
        if (stopped()) return stoppedResult<Bytes>();
        return inner_.get(k);
    }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override {
        if (stopped()) return stoppedResult<Bytes>();
        return inner_.getRange(k, o, l);
    }
    Result<Tail> getTail(const std::string &k, uint64_t l) override {
        if (stopped()) return stoppedResult<Tail>();
        return inner_.getTail(k, l);
    }
    Result<bool> exists(const std::string &k) override {
        if (stopped()) return stoppedResult<bool>();
        return inner_.exists(k);
    }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override {
        if (stopped()) return stoppedResult<std::vector<std::string>>();
        return inner_.list(p, a, n);
    }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override {
        if (stopped()) return stoppedResult<std::vector<std::string>>();
        return inner_.listFolders(p, n);
    }
    Status remove(const std::string &) override { return refuse(); }
    Result<int64_t> serviceTime() override { return inner_.serviceTime(); }
    bool isNetwork() const override { return inner_.isNetwork(); }
    bool downloadLimited() const override { return inner_.downloadLimited(); }
    uint64_t rescues() const override { return inner_.rescues(); }
    std::atomic<uint64_t> refused{0};

private:
    bool stopped() { return cancel_ && cancel_->poll(); }
    template <class T>
    static Result<T> stoppedResult() {
        Result<T> r;
        r.status = Status::error(Status::Paused, "the export was stopped");
        return r;
    }
    Status refuse() {
        ++refused;
        return Status::error(Status::AccessRefused, "an export never writes to the bucket");
    }
    ObjectStore &inner_;
    CancelPoll *cancel_;
};

bool sameContent(const Recipe &a, const Recipe &b) {
    if (a.size != b.size || a.pieces.size() != b.pieces.size()) return false;
    for (size_t i = 0; i < a.pieces.size(); ++i)
        if (a.pieces[i].fp != b.pieces[i].fp || a.pieces[i].length != b.pieces[i].length) return false;
    return true;
}

// True if `inner` is `outer` or is inside it (whole name parts, not text).
bool within(const fs::path &outer, const fs::path &inner) {
    auto o = outer.begin(), i = inner.begin();
    for (; o != outer.end(); ++o, ++i) {
        if (i == inner.end()) return false;
        if (*o == "") continue;  // a trailing separator
        if (*o != *i) return false;
    }
    return true;
}

fs::path canonicalPath(const fs::path &p) {
    std::error_code ec;
    fs::path r = fs::weakly_canonical(fs::absolute(p, ec), ec);
    return ec ? p.lexically_normal() : r;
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

std::string randomHex() {
    std::random_device rd;
    char buf[17];
    std::snprintf(buf, sizeof buf, "%08x%08x", unsigned(rd()), unsigned(rd()));
    return buf;
}

}  // namespace

class ExportRun {
public:
    // `privateDir`: a folder of the run's own that holds what it learned (exportFromBucket's scratch); kept private.
    ExportRun(Device &d, const fs::path &dest, const ExportOptions &o, const ExportControl &c, CancelPoll &cancel, const fs::path &privateDir = {})
        : d_(d), dest_(dest), o_(o), c_(c), cancel_(cancel), private_(privateDir) {}
    ExportResult run();

private:
    ExportResult go();
    void countSkipped();
    ExportResult refuse(Status::Code code, const std::string &why) {
        r_.status = Status::error(code, why);
        r_.refused = why;
        return r_;
    }
    bool markerLines(std::vector<std::string> &lines) const;
    std::string expectedMarker() const;
    void addFailure(const std::string &path, const std::string &why) {
        ++r_.failed;
        if (r_.failures.size() < kMaxFailuresKept) r_.failures.push_back({path, why});
    }
    bool stop() { return cancel_.poll(); }
    bool kill(const char *point, const std::string &path) {
        if (c_.killAt && c_.killAt(point, path)) { r_.killed = true; return true; }
        return false;
    }
    Device &d_;
    fs::path dest_;
    const ExportOptions &o_;
    const ExportControl &c_;
    CancelPoll &cancel_;
    fs::path private_;
    ExportResult r_;
    fs::path root_;       // the destination, made absolute
    std::string driveId_;
    uint64_t damaged_ = 0;                 // record objects of the drive that could not be read
    uint64_t skipped_ = 0;                 // record objects the bucket lists that the device did not apply (a damaged one, and all after a hole)
    std::string unchecked_;                // why the listing of the record objects could not be read, if it could not
    std::unique_ptr<SafeFolder> sf_;
    // Copies in trash/ whose index cannot be read: named in what is said about a piece that is nowhere else.
    std::vector<std::string> trashDamaged_;
    // Looks in trash/ (read only) for the copies a cleaner made. True when a copy was added that was not known before.
    bool adoptTrash() {
        size_t added = 0;
        const Status s = d_.index_.adoptTrash(d_.countedStore(), d_.crypto(), &trashDamaged_, &added);
        return s.ok() && added > 0;
    }
    std::string trashNote() const {
        std::string out;
        for (const std::string &k : trashDamaged_) out += (out.empty() ? "; the copy " : ", ") + k;
        return out.empty() ? out : out + " has a damaged index";
    }
    std::unordered_set<uint64_t> claimed_;  // inodes of the destination's files that a drive path has taken in this run
};

std::string ExportRun::expectedMarker() const {
    return "JDEXPORT 1\ndrive " + driveId_ + "\nmoment " + (o_.asOf ? std::to_string(o_.asOfMs) : std::string("now")) + "\nfolder " +
           o_.folder + "\n";
}

// The marker's lines, if it is there as a plain file. False: not there.
bool ExportRun::markerLines(std::vector<std::string> &lines) const {
    const fs::path m = root_ / kExportMarker;
    const FileFacts f = fileFacts(m);
    if (f.kind != FileFacts::File) return false;
    IFile in(m, std::ios::binary);
    std::string text(kMaxMarkerBytes + 1, '\0');
    in.read(&text[0], std::streamsize(text.size()));
    text.resize(size_t(in.gcount()));
    lines.clear();
    if (text.size() > kMaxMarkerBytes) { lines.push_back(""); return true; }
    for (size_t at = 0; at < text.size();) {
        const size_t end = text.find('\n', at);
        if (end == std::string::npos) { lines.assign(1, ""); return true; }
        lines.push_back(text.substr(at, end - at));
        at = end + 1;
    }
    return true;
}

// The first part of the name is one the export keeps for itself (the drive's own rules never allow it; checked again here).
bool ownName(const std::string &path) {
    const std::string first = path.substr(0, path.find('/'));
    return first == kExportMarker || first == kExportTempFolder;
}

// Bytes the files under `dir` already take (an earlier run's work), not counting the export's own names.
uint64_t bytesThere(const fs::path &dir) {
    uint64_t total = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const FileFacts f = fileFacts(it->path());
        if (f.kind == FileFacts::File && it->path().filename() != kExportMarker) total += f.size;
    }
    return total;
}

// What the bucket lists of each other computer's journal beyond what the device applied. The device reads a journal one object
// at a time by name and stops at the first one it cannot use, so an object that is missing in the middle, or one it could not
// read, hides every later object of that computer; the listing shows them. Reads only. This computer's own journal is not
// checked (a running device writes it itself, so what it has applied is not what the bucket held when it was opened).
void ExportRun::countSkipped() {
    JournalReader reader(d_.countedStore(), d_.crypto());
    auto devices = reader.devices();
    if (!devices.ok()) {
        if (!cancel_.flag.load()) unchecked_ = devices.status.message;
        return;
    }
    constexpr size_t kPage = 1000;
    constexpr uint64_t kMostCounted = 1000000;
    for (const DeviceId &dev : devices.value) {
        if (dev == d_.id_) continue;
        auto known = d_.readSeq_.find(dev);
        const uint64_t applied = known == d_.readSeq_.end() ? 0 : known->second;
        std::string after = applied == 0 ? std::string() : journalKey(dev, applied);
        for (;;) {
            auto page = d_.countedStore().list(journalPrefix(dev), after, kPage);
            if (!page.ok()) {
                if (!cancel_.flag.load()) unchecked_ = page.status.message;
                return;
            }
            for (const std::string &k : page.value) {
                DeviceId who;
                uint64_t seq = 0;
                if (parseJournalKey(k, who, seq) && who == dev && seq > applied) ++skipped_;
            }
            if (page.value.size() < kPage || skipped_ >= kMostCounted) break;
            after = page.value.back();
        }
    }
}

ExportResult ExportRun::run() {
    ExportResult r = go();
    if (r.status.ok() && !r.killed && (damaged_ > 0 || skipped_ > 0 || !unchecked_.empty())) {
        r.incomplete = true;
        if (!unchecked_.empty() && damaged_ == 0 && skipped_ == 0) {
            r.incompleteReason = "the list of the drive's record objects could not be read (" + unchecked_ +
                                 "), so it is not known whether this export has every file";
        } else {
            const uint64_t n = std::max(damaged_, skipped_);
            const std::string what = std::to_string(n) + (n == 1 ? " record object" : " record objects");
            if (damaged_ > 0)
                r.incompleteReason = what + " of the drive could not be read, so files recorded after " + (n == 1 ? "it are" : "them are") +
                                     " missing from this export";
            else
                r.incompleteReason = what + " of the drive " + (n == 1 ? "was" : "were") + " not used because an earlier one is missing, so " +
                                     (n == 1 ? "the files it records are" : "the files they record are") + " missing from this export";
        }
        r.status = Status::error(Status::Corrupt, r.incompleteReason);
    }
    return r;
}

ExportResult ExportRun::go() {
    if (Status st = (d_.opened_ && d_.drive_) ? Status::good() : d_.open(); !st.ok()) {
        if (st.code == Status::Paused || cancel_.flag.load()) {
            r_.cancelled = true;
            return r_;
        }
        r_.status = st;
        r_.refused = "the drive could not be read: " + st.message;
        return r_;
    }
    if (!private_.empty()) tightenPrivate(private_);
    damaged_ = d_.damagedKeys().size();
    countSkipped();
    // What the folder name may be, and what the marker will say.
    if (!o_.folder.empty()) {
        const PathFault pf = pathFault(o_.folder);
        if (pf != PathFault::None) return refuse(Status::BadArgument, "the folder name is not a name this drive can have: " + faultText(pf));
    }
    if (dest_.empty()) return refuse(Status::BadArgument, "no destination folder was given");
    driveId_ = o_.driveId;
    if (driveId_.empty()) {
        // The same value whichever way the export was started: the drive's own id from its key object.
        if (const OwnedCrypto *c = d_.options_.crypto.get()) {
            driveId_ = toHex(DeviceId(c->driveId()));
        } else {
            ReadOnlyStore ro(d_.countedStore());
            const KeyResult k = openUnencryptedDrive(ro);
            driveId_ = k.ok() ? toHex(DeviceId(k.drive.driveId)) : std::string("plain");
        }
    }
    // The destination: not in the drive's folder or this computer's state, nor around them, and not a link.
    root_ = canonicalPath(dest_);
    {
        std::error_code ec;
        if (fs::symlink_status(dest_, ec).type() == fs::file_type::symlink)
            return refuse(Status::BadArgument, "the destination is a link; give the folder itself");
        const fs::path sync = canonicalPath(d_.folder_);
        const fs::path state = canonicalPath(d_.state_);
        if (within(sync, root_) || within(root_, sync))
            return refuse(Status::BadArgument, "the destination and the drive's folder on this computer must be apart, neither inside the other");
        if (within(state, root_) || within(root_, state))
            return refuse(Status::BadArgument, "the destination must not be inside this computer's JeffDrive records, or around them");
    }
    bool resuming = false;
    {
        std::error_code ec;
        const fs::file_status st = fs::status(root_, ec);
        if (st.type() != fs::file_type::not_found && ec) return refuse(Status::LocalIo, "the destination cannot be looked at: " + ec.message());
        if (st.type() != fs::file_type::not_found) {
            if (st.type() != fs::file_type::directory) return refuse(Status::BadArgument, "the destination is not a folder");
            std::vector<std::string> lines;
            if (markerLines(lines)) {
                const std::string want = expectedMarker();
                std::string have;
                for (size_t i = 0; i < lines.size() && i < 4; ++i) have += lines[i] + "\n";
                if (lines.size() < 5 || lines[4].compare(0, 8, "started ") != 0 || have != want)
                    return refuse(Status::DriveMismatch, "the folder holds an export of another drive, moment, or folder, or its marker is damaged; use an empty folder");
                resuming = true;
            } else {
                fs::directory_iterator it(root_, ec), end;
                if (ec) return refuse(Status::LocalIo, "the destination cannot be read: " + ec.message());
                // Only the export's own temporary folder may be there (a run stopped before it made the marker).
                for (; it != end; it.increment(ec)) {
                    if (ec) return refuse(Status::LocalIo, "the destination cannot be read: " + ec.message());
                    if (it->path().filename() != kExportTempFolder) return refuse(Status::BadArgument, "the destination folder is not empty; use an empty folder, or one a JeffDrive export started");
                }
            }
        }
    }
    // The drive as it is, or as of the moment.
    State asOfView;
    const State *view = nullptr;
    if (o_.asOf) {
        asOfView = d_.drive_->stateAsOf(o_.asOfMs);
        view = &asOfView;
    } else {
        view = &d_.currentState();
    }
    const std::string prefix = o_.folder.empty() ? std::string() : o_.folder + "/";
    const auto begin = prefix.empty() ? view->files.begin() : view->files.lower_bound(prefix);
    auto inside = [&](std::map<std::string, FileEntry>::const_iterator it) {
        return it != view->files.end() && it->first.compare(0, prefix.size(), prefix) == 0;
    };
    for (auto it = begin; inside(it); ++it) {
        ++r_.filesTotal;
        r_.bytesTotal += it->second.size;
    }
    if (c_.onTotal) c_.onTotal(r_.filesTotal, r_.bytesTotal);

    // Room for it: what is still to be written, against what the disk has left.
    {
        uint64_t need = r_.bytesTotal;
        if (resuming) {
            const uint64_t there = bytesThere(root_);
            need = need > there ? need - there : 0;
        }
        fs::path where = root_;
        std::error_code ec;
        while (!where.empty() && !fs::exists(where, ec) && where.has_parent_path() && where.parent_path() != where) where = where.parent_path();
        const FreeSpace space = d_.hooks.freeSpace ? d_.hooks.freeSpace(where) : freeSpace(where);
        if (space.known && need > space.available)
            return refuse(Status::LocalIo, "the destination disk does not have room: the files still to be written need " + std::to_string(need) +
                                               " bytes and only " + std::to_string(space.available) + " bytes are free");
    }

    // From here on the destination is written.
    std::error_code ec;
    fs::create_directories(root_, ec);
    if (ec) return refuse(Status::LocalIo, "the destination could not be made: " + ec.message());
    std::string why;
    sf_ = SafeFolder::open(root_, why);
    if (!sf_) return refuse(Status::LocalIo, "the destination could not be written: " + why);
    if (!sf_->makeTemp(kExportTempFolder, why)) return refuse(Status::LocalIo, "the destination could not be written: " + why);
    if (!resuming) {
        const std::string text = expectedMarker() + "started " + std::to_string(o_.clock ? o_.clock() : d_.clockMs()) + "\n";
        std::string name;
        fs::path tmp;
        if (!sf_->newTempFile(name, tmp, why)) { sf_->removeTemp(); return refuse(Status::LocalIo, "the destination could not be written: " + why); }
        {
            OFile o(tmp, std::ios::binary | std::ios::trunc);
            o.write(text.data(), std::streamsize(text.size()));
            o.close();
            if (!o) { sf_->removeTemp(); return refuse(Status::LocalIo, "the destination could not be written"); }
        }
        if (!sf_->finishTempFile(name, d_.clockMs(), false, why)) { sf_->removeTemp(); return refuse(Status::LocalIo, "the disk would not save the marker file"); }
        if (sf_->place(name, kExportMarker, 0, why) != SafeFolder::Place::Placed) {
            sf_->removeTemp();
            return refuse(Status::LocalIo, "the marker file could not be put in place" + (why.empty() ? std::string() : ": " + why));
        }
        syncFolder(root_);
    }
    if (kill("marked", std::string())) return r_;

    // Folders the drive records (empty ones too).
    {
        auto from = prefix.empty() ? view->folders.begin() : view->folders.lower_bound(prefix);
        for (; from != view->folders.end() && from->compare(0, prefix.size(), prefix) == 0; ++from) {
            const std::string rel = from->substr(prefix.size());
            if (rel.empty()) continue;
            const PathFault pf = pathFault(rel);
            std::string fwhy = faultText(pf);
            if (pf == PathFault::None && !ownName(rel)) {
                const FileFacts f = sf_->facts(rel, fwhy);
                if (f.kind == FileFacts::Folder) continue;
                if (f.kind == FileFacts::Missing) {
                    uint64_t made = 0;
                    if (sf_->makeFolders(rel, made, fwhy)) { r_.foldersMade += made; continue; }
                } else if (f.kind != FileFacts::Unknown) {
                    fwhy = "something other than a folder is at that name";
                }
            } else if (pf == PathFault::None) {
                fwhy = "the name is one the export keeps for itself";
            }
            addFailure(rel + "/", fwhy);
        }
    }

    // The hold names every version this export will read (design R8), written before any is read, checked and renewed each round, and
    // removed when the run ends. An export from the bucket alone (a scratch folder, a store that refuses every write) holds nothing.
    std::unique_ptr<HoldKeeper> hold;
    if (private_.empty() && (hold = d_.makeHold())) {
        std::vector<VersionId> held;
        for (auto h = begin; inside(h); ++h) held.push_back(h->second.version);
        if (Status hs = hold->begin(std::move(held)); !hs.ok()) {
            sf_->removeTemp();
            return refuse(hs.code, "the export could not tell the drive which versions it reads: " + hs.message);
        }
    }
    FileStore fstore(d_.countedStore(), d_.index_, d_.options_.packTarget, d_.crypto(), d_.transferPool());
    fstore.setPause(&cancel_.flag, &cancel_.wake);
    {
        // The stop is asked for between the pieces of a file too, not only between rounds.
        FileStore::Probe probe;
        probe.opened = probe.written = [this]() { cancel_.poll(); };
        fstore.setProbe(probe);
    }
    const char *kFoldReason = "Another file in the drive has the same name on this disk (names differ only by letter case or accents).";
    bool searched = false;
    const size_t perRound = std::max<size_t>(1, o_.filesPerRound);
    auto it = begin;
    while (inside(it) && !r_.killed) {
        if (stop()) {
            r_.cancelled = true;
            break;
        }
        if (!private_.empty()) tightenPrivate(private_);
        if (hold) {
            if (!hold->confirm()) {
                sf_->removeTemp();
                return refuse(Status::NotFound, "the export's hold on the drive's versions was removed or went stale, so the drive may clean them up; the export stopped");
            }
        }
        // One round: the next files, classified, then their missing bytes fetched together.
        struct Item {
            const FileEntry *e = nullptr;
            std::string target;
            int how = 1;       // 0 fetch, 1 there already, 2 failed
            std::string why;
            size_t job = 0;
            uint64_t replaces = 0;   // the inode of the wrong file that this one replaces (0: none is there)
            std::string tmpName;
        };
        std::vector<Item> round;
        uint64_t bytes = 0;
        for (; inside(it) && round.size() < perRound && (round.empty() || bytes < o_.bytesPerRound); ++it) {
            Item m;
            m.e = &it->second;
            m.target = it->first.substr(prefix.size());
            bytes += it->second.size;
            round.push_back(std::move(m));
        }
        std::vector<FileStore::RestoreJob> jobs;
        for (Item &m : round) {
            const Recipe &rc = m.e->recipe();
            if (const PathFault pf = pathFault(m.target); pf != PathFault::None) { m.how = 2; m.why = faultText(pf); continue; }
            if (ownName(m.target)) { m.how = 2; m.why = "the name is one the export keeps for itself"; continue; }
            std::string fwhy;
            const FileFacts here = sf_->facts(m.target, fwhy);
            if (!fwhy.empty()) { m.how = 2; m.why = fwhy; continue; }
            const fs::path at = sf_->pathOf(m.target);
            if (here.kind == FileFacts::Link) { m.how = 2; m.why = "a link is at that name"; continue; }
            if (here.kind == FileFacts::Folder || here.kind == FileFacts::Other || here.kind == FileFacts::Unknown) {
                m.how = 2;
                m.why = "something other than a file is at that name";
                continue;
            }
            if (here.kind == FileFacts::File) {
                // On a disk that folds names, this may be another drive path's file: one name, one file. That is told by
                // the file's identity; if the system would not give one, nothing can be said, and the file is not touched
                // (an unknown identity is never "the same file as" another unknown one).
                if (!here.identityKnown()) { m.how = 2; m.why = "the disk would not say which file that is"; continue; }
                if (!claimed_.insert(here.inode).second) { m.how = 2; m.why = kFoldReason; continue; }
                m.replaces = here.inode;
            }
            if (here.kind == FileFacts::File && here.size == rc.size) {
                Result<Recipe> cut = cutRecipe(at, d_.crypto());
                if (cut.ok() && sameContent(cut.value, rc)) {
                    std::string twhy;
                    if ((here.mtimeMs != m.e->mtimeMs || (hasExecutableFlag() && here.executable != m.e->executable)))
                        sf_->setFacts(m.target, m.e->mtimeMs, m.e->executable, twhy);
                    m.how = 1;
                    continue;
                }
            }
            // Where its pieces are: the packs the version's batch announced, then the others.
            const Status found = d_.findPieces(*m.e);
            auto unknown = [&]() {
                uint64_t n = 0;
                std::set<Fingerprint> seen;
                for (const RecipePiece &p : rc.pieces)
                    if (!d_.index_.knows(p.fp) && seen.insert(p.fp).second) ++n;
                return n;
            };
            uint64_t missing = unknown();
            if (missing > 0 && !searched) {
                searched = true;
                d_.index_.addNewPacks(d_.countedStore(), nullptr, d_.crypto());
                missing = unknown();
            }
            if (missing > 0 && adoptTrash()) missing = unknown();   // a cleaner may have moved the pack to trash/ (3.6)
            if (missing > 0) {
                m.how = 2;
                m.why = std::to_string(missing) + " piece(s) are not in the bucket" + (found.ok() ? "" : ": " + found.message) + trashNote();
                continue;
            }
            fs::path tmpPath;
            if (!sf_->newTempFile(m.tmpName, tmpPath, m.why)) { m.how = 2; continue; }
            m.how = 0;
            m.job = jobs.size();
            FileStore::RestoreJob j;
            j.recipe = &rc;
            j.tmp = tmpPath;
            jobs.push_back(j);
        }
        std::vector<Status> got;
        if (!jobs.empty()) {
            d_.progress_.setCurrentFile(round.front().target);
            got = fstore.restoreMany(jobs);
        }
        for (Item &m : round) {
            if (r_.killed) {
                break;
            }
            if (c_.onStart) c_.onStart(m.target, m.e->size);
            int how = m.how;
            std::string why = m.why;
            if (how == 0) {
                Status s = got[m.job];
                if ((s.code == Status::NotFound || s.code == Status::Corrupt) && adoptTrash()) {
                    // A pack this export had read the index of was moved to trash/ since: the copies are known now, and the file is read once more.
                    std::vector<FileStore::RestoreJob> again{jobs[m.job]};
                    s = fstore.restoreMany(again)[0];
                }
                if (s.code == Status::Paused) {
                    sf_->dropTempFile(m.tmpName);
                    r_.cancelled = true;
                    continue;
                }
                if (!s.ok()) {
                    sf_->dropTempFile(m.tmpName);
                    how = 2;
                    why = s.code == Status::NotFound || s.code == Status::Corrupt ? "a piece is not in the bucket or does not check out: " + s.message + trashNote() : s.message;
                } else if (kill("fetched", m.target)) {
                    break;
                } else {
                    // Folders on the way, made without ever following a link; the file's time and mode are set on the
                    // open file; and it is put in place through the open folder, never replacing what is not its own.
                    const size_t slash = m.target.rfind('/');
                    uint64_t made = 0;
                    std::string pwhy;
                    if (slash != std::string::npos && !sf_->makeFolders(m.target.substr(0, slash), made, pwhy)) {
                        how = 2;
                        why = pwhy;
                        sf_->dropTempFile(m.tmpName);
                    } else if (!sf_->finishTempFile(m.tmpName, m.e->mtimeMs, m.e->executable, pwhy)) {
                        how = 2;
                        why = pwhy;
                        sf_->dropTempFile(m.tmpName);
                    } else if (kill("staged", m.target)) {
                        break;
                    } else {
                        r_.foldersMade += made;
                        const SafeFolder::Place placed = sf_->place(m.tmpName, m.target, m.replaces, pwhy);
                        if (placed == SafeFolder::Place::Placed) {
                            std::string fwhy;
                            const FileFacts now = sf_->facts(m.target, fwhy);
                            if (m.replaces) claimed_.erase(m.replaces);
                            if (now.kind == FileFacts::File && now.identityKnown()) claimed_.insert(now.inode);
                            if (kill("placed", m.target)) break;
                            ++r_.written;
                            r_.bytesWritten += m.e->size;
                        } else {
                            how = 2;
                            if (placed == SafeFolder::Place::Taken) {
                                std::string fwhy;
                                const FileFacts now = sf_->facts(m.target, fwhy);
                                why = now.kind == FileFacts::File && now.identityKnown() && claimed_.count(now.inode) ? kFoldReason
                                                                                                 : "something else has taken that name since it was looked at";
                            } else {
                                why = pwhy;
                            }
                            sf_->dropTempFile(m.tmpName);
                        }
                    }
                }
            } else if (how == 1) {
                ++r_.alreadyThere;
            }
            if (how == 2) addFailure(m.target, why);
            if (c_.onFile) c_.onFile(m.target, how == 2 ? 2 : (how == 1 ? 1 : 0));
        }
    }
    r_.peakHeldBytes = fstore.stats().peakHeldBytes;
    if (!r_.killed) sf_->removeTemp();
    d_.progress_.setCurrentFile(std::string());
    return r_;
}

ExportResult exportDrive(Device &device, const fs::path &destination, const ExportOptions &options, const ExportControl &control) {
    CancelPoll cancel(control.cancelled);
    return ExportRun(device, destination, options, control, cancel).run();
}

ExportResult exportFromBucket(ObjectStore &store, const std::string &secret, const fs::path &destination, const ExportOptions &options,
                              const ExportControl &control) {
    ExportResult r;
    CancelPoll cancel(control.cancelled);
    ReadOnlyStore ro(store, &cancel);
    // The key object, read only. A secret opens an encrypted drive; no secret opens only a drive made without encryption.
    KeyResult k = secret.empty() ? openUnencryptedDrive(ro) : openWithPassphrase(ro, secret);
    if (!secret.empty() && (k.error == KeyError::WrongSecret || k.error == KeyError::NoSuchLock) && !cancel.flag.load()) {
        KeyResult byKey = openWithRecoveryKey(ro, secret);
        if (byKey.ok()) k = std::move(byKey);
    }
    if (control.opened) control.opened();   // the secret is done with, whether or not it opened the drive
    if (!k.ok()) {
        r.writesRefused = ro.refused;
        if (cancel.flag.load()) {
            r.cancelled = true;
            return r;
        }
        std::string why;
        switch (k.error) {
        case KeyError::WrongSecret:
        case KeyError::NoSuchLock:
        case KeyError::BadRecoveryText:
            why = "that passphrase or recovery key does not open this drive";
            break;
        case KeyError::IsEncrypted: why = "This drive is encrypted. Type its passphrase or recovery key."; break;
        case KeyError::NotEncrypted: why = "this drive is not encrypted; do not give a passphrase"; break;
        case KeyError::NoKeyObject: why = "no JeffDrive drive was found in this bucket"; break;
        case KeyError::Unsupported: why = kNewerDriveText; break;
        default: why = "the drive's key could not be read: " + k.message; break;
        }
        r.status = Status::error(k.error == KeyError::Store ? Status::Unavailable : Status::AccessRefused, why);
        r.refused = why;
        return r;
    }
    std::shared_ptr<const OwnedCrypto> crypto;
    if (k.drive.encrypted) crypto = OwnedCrypto::make(k.drive.key, k.drive.sequence);
    // What the device learns of the drive is kept in a scratch folder, nothing of it anywhere that is the computer's own.
    // The folder it goes in is the caller's (or the system's); only what this run makes there is ever removed.
    std::error_code ec;
    const fs::path base = options.scratch.empty() ? fs::temp_directory_path(ec) : options.scratch;
    if (!destination.empty() && within(canonicalPath(destination), canonicalPath(base))) {
        r.status = Status::error(Status::BadArgument, "the folder for scratch files must not be inside the destination");
        r.refused = r.status.message;
        return r;
    }
    const bool baseMade = !fs::exists(base, ec);
    if (baseMade) fs::create_directories(base, ec);
    // What earlier runs of this user left (a killed program cannot clean up): older than a day, by name, never followed.
    {
        const int64_t now = int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
        for (const fs::path &old : oldPrivateFolders(base, kScratchPrefix, 16, now - kStaleScratchMs)) fs::remove_all(old, ec);
    }
    const fs::path scratch = base / (std::string(kScratchPrefix) + randomHex());
    if (!makePrivateFolder(scratch)) {
        r.status = Status::error(Status::LocalIo, "a scratch folder could not be made");
        r.refused = r.status.message;
        if (baseMade) fs::remove(base, ec);
        return r;
    }
    if (control.scratchMade) control.scratchMade(scratch);
    fs::create_directories(scratch / "folder", ec);
    tightenPrivate(scratch);
    ExportOptions o = options;
    if (o.driveId.empty()) o.driveId = toHex(DeviceId(k.drive.driveId));
    if (!ec) {
        Device::Options dopts;
        dopts.displayName = "Export";
        dopts.crypto = crypto;
        dopts.writeStamp = false;  // a read-only use of the drive leaves no stamp
        Device device(ro, scratch / "folder", scratch / "state", dopts);
        r = ExportRun(device, destination, o, control, cancel, scratch).run();
    } else {
        r.status = Status::error(Status::LocalIo, "a scratch folder could not be made: " + ec.message());
        r.refused = r.status.message;
    }
    r.writesRefused = ro.refused;
    fs::remove_all(scratch, ec);
    if (baseMade) fs::remove(base, ec);  // only the folder this run made, and only if empty
    return r;
}

}  // namespace jd
