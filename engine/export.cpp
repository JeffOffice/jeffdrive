#include "export.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <chrono>
#include <fstream>
#include <random>
#include <set>
#include "filestore.h"
#include "pack.h"
#include "platform.h"

namespace jd {
namespace fs = std::filesystem;

namespace {

constexpr size_t kMaxFailuresKept = 1000;
constexpr size_t kMaxMarkerBytes = 4096;

// The bucket as an export sees it: every read goes through, every write is refused and counted.
class ReadOnlyStore : public ObjectStore {
public:
    explicit ReadOnlyStore(ObjectStore &inner) : inner_(inner) {}
    Status put(const std::string &, const Bytes &) override { return refuse(); }
    Status putIfAbsent(const std::string &, const Bytes &) override { return refuse(); }
    Result<Bytes> get(const std::string &k) override { return inner_.get(k); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return inner_.getRange(k, o, l); }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { return inner_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return inner_.list(p, a, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_.listFolders(p, n); }
    Status remove(const std::string &) override { return refuse(); }
    bool isNetwork() const override { return inner_.isNetwork(); }
    bool downloadLimited() const override { return inner_.downloadLimited(); }
    uint64_t rescues() const override { return inner_.rescues(); }
    std::atomic<uint64_t> refused{0};

private:
    Status refuse() {
        ++refused;
        return Status::error(Status::AccessRefused, "an export never writes to the bucket");
    }
    ObjectStore &inner_;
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

// Every folder above `target` under `root` is a folder here (not a link), or is not there yet. Looked at now.
bool parentsFine(const fs::path &root, const std::string &target, std::string &why) {
    fs::path at = root;
    std::string rest = target;
    for (size_t slash = rest.find('/'); slash != std::string::npos; slash = rest.find('/')) {
        at /= fs::u8path(rest.substr(0, slash));
        rest.erase(0, slash + 1);
        const FileFacts f = fileFacts(at);
        if (f.kind == FileFacts::Missing) return true;
        if (f.kind == FileFacts::Link) { why = "a folder on the way is a link"; return false; }
        if (f.kind != FileFacts::Folder) { why = "a file stands where a folder must go"; return false; }
    }
    return true;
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
    ExportRun(Device &d, const fs::path &dest, const ExportOptions &o, const ExportControl &c) : d_(d), dest_(dest), o_(o), c_(c) {}
    ExportResult run();

private:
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
    bool stop() const { return d_.pause_.load() || (c_.cancelled && c_.cancelled()); }
    bool kill(const char *point, const std::string &path) {
        if (c_.killAt && c_.killAt(point, path)) { r_.killed = true; return true; }
        return false;
    }
    Device &d_;
    fs::path dest_;
    const ExportOptions &o_;
    const ExportControl &c_;
    ExportResult r_;
    fs::path root_;       // the destination, made absolute
    std::string driveId_;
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
    std::ifstream in(m, std::ios::binary);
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

ExportResult ExportRun::run() {
    if (Status st = (d_.opened_ && d_.drive_) ? Status::good() : d_.open(); !st.ok()) {
        r_.status = st;
        r_.refused = "the drive could not be read: " + st.message;
        return r_;
    }
    // What the folder name may be, and what the marker will say.
    if (!o_.folder.empty()) {
        const PathFault pf = pathFault(o_.folder);
        if (pf != PathFault::None) return refuse(Status::BadArgument, "the folder name is not a name this drive can have: " + faultText(pf));
    }
    if (dest_.empty()) return refuse(Status::BadArgument, "no destination folder was given");
    driveId_ = o_.driveId;
    if (driveId_.empty()) {
        if (const OwnedCrypto *c = d_.options_.crypto.get()) driveId_ = toHex(DeviceId(c->driveId()));
        else driveId_ = "plain";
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
                if (it != end) return refuse(Status::BadArgument, "the destination folder is not empty; use an empty folder, or one a JeffDrive export started");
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

    // From here on the destination is written.
    std::error_code ec;
    fs::create_directories(root_, ec);
    if (ec) return refuse(Status::LocalIo, "the destination could not be made: " + ec.message());
    const fs::path tmpDir = root_ / kExportTempFolder;
    fs::remove_all(tmpDir, ec);  // what a stopped run left
    fs::create_directories(tmpDir, ec);
    if (ec) return refuse(Status::LocalIo, "the destination could not be written: " + ec.message());
    if (!resuming) {
        const std::string text = expectedMarker() + "started " + std::to_string(o_.clock ? o_.clock() : d_.clockMs()) + "\n";
        const fs::path tmp = tmpDir / "marker", marker = root_ / kExportMarker;
        {
            std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
            o.write(text.data(), std::streamsize(text.size()));
            if (!o) return refuse(Status::LocalIo, "the destination could not be written");
        }
        if (!syncFile(tmp)) return refuse(Status::LocalIo, "the disk would not save the marker file");
        fs::rename(tmp, marker, ec);
        if (ec) return refuse(Status::LocalIo, "the marker file could not be put in place: " + ec.message());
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
            std::string why = faultText(pf);
            if (pf == PathFault::None && parentsFine(root_, rel + "/x", why)) {
                const fs::path at = root_ / fs::u8path(rel);
                const FileFacts f = fileFacts(at);
                if (f.kind == FileFacts::Folder) continue;
                if (f.kind == FileFacts::Missing && fs::create_directories(at, ec) && !ec) { ++r_.foldersMade; continue; }
                why = f.kind == FileFacts::Missing ? "the folder could not be made" : "something other than a folder is at that name";
            }
            addFailure(rel + "/", why);
        }
    }

    FileStore fstore(d_.countedStore(), d_.index_, d_.options_.packTarget, d_.crypto(), d_.transferPool());
    fstore.setPause(&d_.pause_, &d_.pauseWake_);
    bool searched = false, stoppedByPause = false;
    uint64_t counter = 0;
    const size_t perRound = std::max<size_t>(1, o_.filesPerRound);
    auto it = begin;
    while (inside(it) && !r_.killed) {
        if (stop()) {
            r_.cancelled = true;
            stoppedByPause = d_.pause_.load();
            break;
        }
        // One round: the next files, classified, then their missing bytes fetched together.
        struct Item {
            const FileEntry *e = nullptr;
            std::string target;
            int how = 1;       // 0 fetch, 1 there already, 2 failed
            std::string why;
            size_t job = 0;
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
            std::string why;
            if (!parentsFine(root_, m.target, why)) { m.how = 2; m.why = why; continue; }
            const fs::path at = root_ / fs::u8path(m.target);
            const FileFacts here = fileFacts(at);
            if (here.kind == FileFacts::Link) { m.how = 2; m.why = "a link is at that name"; continue; }
            if (here.kind == FileFacts::Folder || here.kind == FileFacts::Other || here.kind == FileFacts::Unknown) {
                m.how = 2;
                m.why = "something other than a file is at that name";
                continue;
            }
            if (here.kind == FileFacts::File && here.size == rc.size) {
                Result<Recipe> cut = cutRecipe(at, d_.crypto());
                if (cut.ok() && sameContent(cut.value, rc)) {
                    if (here.mtimeMs != m.e->mtimeMs) setModifiedTime(at, m.e->mtimeMs);
                    if (hasExecutableFlag() && here.executable != m.e->executable) setExecutable(at, m.e->executable);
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
            if (missing > 0) {
                m.how = 2;
                m.why = std::to_string(missing) + " piece(s) are not in the bucket" + (found.ok() ? "" : ": " + found.message);
                continue;
            }
            m.how = 0;
            m.job = jobs.size();
            FileStore::RestoreJob j;
            j.recipe = &rc;
            j.tmp = tmpDir / ("f" + std::to_string(++counter));
            jobs.push_back(j);
        }
        std::vector<Status> got;
        if (!jobs.empty()) {
            d_.progress_.setCurrentFile(round.front().target);
            got = fstore.restoreMany(jobs);
        }
        for (Item &m : round) {
            if (r_.killed) break;
            if (c_.onStart) c_.onStart(m.target, m.e->size);
            int how = m.how;
            std::string why = m.why;
            if (how == 0) {
                const Status &s = got[m.job];
                const fs::path tmp = jobs[m.job].tmp;
                if (s.code == Status::Paused) {
                    fs::remove(tmp, ec);
                    r_.cancelled = true;
                    stoppedByPause = true;
                    continue;
                }
                if (!s.ok()) {
                    fs::remove(tmp, ec);
                    how = 2;
                    why = s.code == Status::NotFound || s.code == Status::Corrupt ? "a piece is not in the bucket or does not check out: " + s.message : s.message;
                } else if (kill("fetched", m.target)) {
                    break;
                } else {
                    const fs::path at = root_ / fs::u8path(m.target);
                    std::string pwhy;
                    if (!parentsFine(root_, m.target, pwhy)) { how = 2; why = pwhy; fs::remove(tmp, ec); }
                    else {
                        fs::create_directories(at.parent_path(), ec);
                        if (ec || !parentsFine(root_, m.target, pwhy)) {
                            how = 2;
                            why = ec ? "the folder could not be made: " + ec.message() : pwhy;
                            fs::remove(tmp, ec);
                        }
                    }
                    if (how == 0) {
                        setModifiedTime(tmp, m.e->mtimeMs);
                        setExecutable(tmp, m.e->executable);
                        if (!syncFile(tmp)) { how = 2; why = "the disk would not save the file"; fs::remove(tmp, ec); }
                        else if (kill("staged", m.target)) break;
                        else {
                            // Never into a link: a name that became one since the look is left alone.
                            const FileFacts now = fileFacts(at);
                            if (now.kind == FileFacts::Link || now.kind == FileFacts::Folder || now.kind == FileFacts::Other) {
                                how = 2;
                                why = "something other than a file is at that name";
                                fs::remove(tmp, ec);
                            } else {
                                fs::rename(tmp, at, ec);
                                if (ec) { how = 2; why = "the file could not be put in place: " + ec.message(); fs::remove(tmp, ec); }
                                else if (kill("placed", m.target)) break;
                                else {
                                    syncFolder(at.parent_path());
                                    ++r_.written;
                                    r_.bytesWritten += m.e->size;
                                }
                            }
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
    if (!r_.killed) fs::remove_all(tmpDir, ec);
    d_.progress_.setCurrentFile(std::string());
    if (stoppedByPause) d_.pause_ = false;
    return r_;
}

ExportResult exportDrive(Device &device, const fs::path &destination, const ExportOptions &options, const ExportControl &control) {
    return ExportRun(device, destination, options, control).run();
}

ExportResult exportFromBucket(ObjectStore &store, const std::string &secret, const fs::path &destination, const ExportOptions &options,
                              const ExportControl &control) {
    ExportResult r;
    ReadOnlyStore ro(store);
    // The key object, read only. A secret opens an encrypted drive; no secret opens only a drive made without encryption.
    KeyResult k = secret.empty() ? openUnencryptedDrive(ro) : openWithPassphrase(ro, secret);
    if (!secret.empty() && (k.error == KeyError::WrongSecret || k.error == KeyError::NoSuchLock)) {
        KeyResult byKey = openWithRecoveryKey(ro, secret);
        if (byKey.ok()) k = std::move(byKey);
    }
    if (!k.ok()) {
        std::string why;
        switch (k.error) {
        case KeyError::WrongSecret:
        case KeyError::NoSuchLock:
        case KeyError::BadRecoveryText:
            why = "that passphrase or recovery key does not open this drive";
            break;
        case KeyError::IsEncrypted: why = "this drive is encrypted; its passphrase or recovery key is needed"; break;
        case KeyError::NotEncrypted: why = "this drive is not encrypted; do not give a passphrase"; break;
        case KeyError::NoKeyObject: why = "no JeffDrive drive was found in this bucket"; break;
        default: why = "the drive's key could not be read: " + k.message; break;
        }
        r.status = Status::error(k.error == KeyError::Store ? Status::Unavailable : Status::AccessRefused, why);
        r.refused = why;
        r.writesRefused = ro.refused;
        return r;
    }
    std::shared_ptr<const OwnedCrypto> crypto;
    if (k.drive.encrypted) crypto = OwnedCrypto::make(k.drive.key, k.drive.sequence);
    // What the device learns of the drive is kept in a scratch folder, nothing of it anywhere that is the computer's own.
    std::error_code ec;
    const fs::path base = options.scratch.empty() ? fs::temp_directory_path(ec) : options.scratch;
    const fs::path scratch = base / ("jeffdrive-export-" + randomHex());
    fs::create_directories(scratch / "folder", ec);
    if (ec) {
        r.status = Status::error(Status::LocalIo, "a scratch folder could not be made: " + ec.message());
        r.refused = r.status.message;
        return r;
    }
    ExportOptions o = options;
    if (o.driveId.empty()) o.driveId = toHex(DeviceId(k.drive.driveId));
    {
        Device::Options dopts;
        dopts.displayName = "Export";
        dopts.crypto = crypto;
        Device device(ro, scratch / "folder", scratch / "state", dopts);
        r = ExportRun(device, destination, o, control).run();
    }
    r.writesRefused = ro.refused;
    fs::remove_all(scratch, ec);
    if (options.scratch.empty()) return r;
    fs::remove(base, ec);  // only if empty
    return r;
}

}  // namespace jd
