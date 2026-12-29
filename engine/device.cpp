#include "device.h"
#include "gcguard.h"
#include "freedindex.h"
#include "roster.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <unordered_map>
#include <unordered_set>
#include "checkpoint.h"
#include "drivekey.h"
#include "asidename.h"
#include "history.h"
#include "nameclash.h"
#include "renamepair.h"
#include "cleanread.h"
#include "buckettest.h"
#include "protocol.h"
#include "platform.h"

namespace jd {
namespace fs = std::filesystem;

// The rules of the doubt block for a file the drive deleted (publish(): M1 to M4 and the person's choice). Off only in the build that
// plants the old behavior (-DJD_PLANT_NO_COMEBACK, a test of the simulator's promise no-comeback, never shipped).
#ifdef JD_PLANT_NO_COMEBACK
constexpr bool kComebackRules = false;
#else
constexpr bool kComebackRules = true;
#endif

// Counts what goes to the store, so publish() can report it.
class Device::Counted : public ObjectStore {
public:
    explicit Counted(ObjectStore &inner) : inner_(inner) {}
    // Atomic: the device's workers call it together.
    std::atomic<uint64_t> requests{0}, bytesPut{0}, bytesGot{0};
    Status put(const std::string &k, const Bytes &d) override { ++requests; bytesPut += d.size(); return inner_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override {
        ++requests;
        bytesPut += d.size();
        return inner_.putIfAbsent(k, d);
    }
    Result<Bytes> get(const std::string &k) override { ++requests; return got(inner_.get(k)); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override {
        ++requests;
        return got(inner_.getRange(k, o, l));
    }
    Result<Tail> getTail(const std::string &k, uint64_t l) override {
        ++requests;
        Result<Tail> r = inner_.getTail(k, l);
        bytesGot += r.value.bytes.size();
        return r;
    }
    Result<bool> exists(const std::string &k) override { ++requests; return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override {
        ++requests;
        return inner_.list(p, a, n);
    }
    Result<std::vector<ListedObject>> listTimed(const std::string &p, const std::string &a, size_t n) override {
        ++requests;
        return inner_.listTimed(p, a, n);
    }
    Status copy(const std::string &from, const std::string &to) override { ++requests; return inner_.copy(from, to); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override {
        ++requests;
        return inner_.listFolders(p, n);
    }
    Status remove(const std::string &k) override { ++requests; return inner_.remove(k); }
    Result<int64_t> serviceTime() override { ++requests; return inner_.serviceTime(); }
    bool isNetwork() const override { return inner_.isNetwork(); }
    bool downloadLimited() const override { return inner_.downloadLimited(); }
    uint64_t rescues() const override { return inner_.rescues(); }

private:
    Result<Bytes> got(Result<Bytes> r) {
        bytesGot += r.value.size();
        return r;
    }
    ObjectStore &inner_;
};

namespace {

Status io(const std::string &what) { return Status::error(Status::IoError, what); }

// A file the publish could not open: say why in the summary, from the system's own answer.
void countWhy(PublishSummary &sum, const fs::path &file) {
    const ReadFault why = whyUnreadable(file);
    if (why == ReadFault::Locked) ++sum.skippedLocked;
    else if (why == ReadFault::NoPermission) ++sum.skippedNoPermission;
}

// Left out for now (each is a later slice): ignore patterns. This one hook
// skips only the names JeffDrive keeps for itself.
bool ignoredName(const std::string &name) { return name.compare(0, 4, ".jd-") == 0; }

// The names a pull gives its temporary files: ".jd-", the first 8 hex digits
// of the device's own id, "-", a number, and for the part file under it
// ".jdpart" and a number. Another device's temporary file, a file the user
// named ".jd-something", and any folder are not touched.
bool pullTempName(const std::string &name, const std::string &idPrefix) {
    if (name.size() < 14 || name.compare(0, 4, ".jd-") != 0 || name[12] != '-') return false;
    if (name.compare(4, 8, idPrefix) != 0) return false;
    size_t i = 13;
    const size_t digits = i;
    while (i < name.size() && std::isdigit(static_cast<unsigned char>(name[i]))) ++i;
    if (i == digits) return false;
    return i == name.size() || name.compare(i, 7, ".jdpart") == 0;
}

// Moves a file to a visible name beside `dest` ("name (kept copy 1).ext"); the
// user's next publish takes it as a new file. False if that was not possible.
bool keepBeside(const fs::path &file, const fs::path &dest, fs::path *made = nullptr, const std::function<bool(const fs::path &)> &taken = nullptr) {
    const std::string stem = dest.stem().u8string(), ext = dest.extension().u8string();
    for (int n = 1; n < 1000; ++n) {
        const std::string leaf = keptCopyLeaf(stem, ext, n);  // the stem is cut so that the name fits
        if (leaf.empty()) return false;
        const fs::path target = dest.parent_path() / fs::u8path(leaf);
        if (taken && taken(target)) continue;  // a name the drive or this computer's records already hold
        MoveResult m = renameNoReplace(file, target);
        if (m == MoveResult::NotSupported && fileFacts(target).kind == FileFacts::Missing) {
            std::error_code ec;
            fs::rename(file, target, ec);
            m = ec ? MoveResult::Failed : MoveResult::Moved;
        }
        if (m == MoveResult::Moved) {
            if (made) *made = target;
            return true;
        }
        if (m != MoveResult::Exists && m != MoveResult::NotSupported) return false;
    }
    return false;
}

// True for a name that is already a kept copy ("name (kept copy 3).ext"): a kept copy is never kept again.
bool isKeptCopyName(const std::string &path) {
    const size_t slash = path.rfind('/');
    const std::string leaf = slash == std::string::npos ? path : path.substr(slash + 1);
    const size_t dot = leaf.rfind('.');
    const std::string stem = dot == std::string::npos || dot == 0 ? leaf : leaf.substr(0, dot);
    const std::string mark = " (kept copy ";
    const size_t at = stem.rfind(mark);
    if (at == std::string::npos || stem.back() != ')') return false;
    const std::string digits = stem.substr(at + mark.size(), stem.size() - at - mark.size() - 1);
    if (digits.empty()) return false;
    for (char ch : digits)
        if (ch < '0' || ch > '9') return false;
    return true;
}

// The name a kept copy of `path` is made beside: a name that already looks like "x (kept copy 3).ext" is kept as "x (kept copy N).ext"
// with the next free number, never "x (kept copy 3) (kept copy 1).ext". Empty if the name has nothing before the mark.
std::string keptCopyBase(const std::string &path) {
    if (!isKeptCopyName(path)) return path;
    const size_t slash = path.rfind('/');
    const std::string dir = slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
    const std::string leaf = slash == std::string::npos ? path : path.substr(slash + 1);
    const size_t dot = leaf.rfind('.');
    const std::string stem = dot == std::string::npos || dot == 0 ? leaf : leaf.substr(0, dot);
    const std::string ext = dot == std::string::npos || dot == 0 ? std::string() : leaf.substr(dot);
    const size_t at = stem.rfind(" (kept copy ");
    if (at == 0) return std::string();
    return dir + stem.substr(0, at) + ext;
}

// 1 if the drive shows a file with these bytes under a kept-copy name of `path` ("name (kept copy N).ext") whose pieces are safe in the
// bucket (`safe` says, for that name and version: 1 safe, 0 not, -1 could not be told): another computer already made the copy, so this
// computer need not make one. -1 if none is safe and some could not be told, else 0.
int keptCopyStands(const State &drive, const DriveState &history, const std::string &path, const Recipe &recipe,
                   const std::function<int(const std::string &, const VersionId &)> &safe);

bool sameRecipe(const Recipe &a, const Recipe &b) {
    if (a.size != b.size || a.pieces.size() != b.pieces.size()) return false;
    for (size_t i = 0; i < a.pieces.size(); ++i)
        if (a.pieces[i].length != b.pieces[i].length || a.pieces[i].fp != b.pieces[i].fp) return false;
    return true;
}

// A name as a kept copy of it would be made beside it: the directory, the stem cut, the extension cut (keepBeside).
std::string keptCopyCutBase(const std::string &base) {
    const size_t slash = base.rfind('/');
    const std::string dir = slash == std::string::npos ? std::string() : base.substr(0, slash + 1);
    const std::string leaf = slash == std::string::npos ? base : base.substr(slash + 1);
    const size_t dot = leaf.rfind('.');
    const std::string ext = dot == std::string::npos || dot == 0 ? std::string() : leaf.substr(dot);
    const std::string stem = dot == std::string::npos || dot == 0 ? leaf : leaf.substr(0, dot);
    const std::string cutStem = keptCopyStem(stem, ext);
    if (cutStem.empty()) return std::string();
    return dir + cutStem + keptCopyExt(stem, ext);
}

int keptCopyStands(const State &drive, const DriveState &history, const std::string &path, const Recipe &recipe,
                   const std::function<int(const std::string &, const VersionId &)> &safe) {
    const std::string base = keptCopyBase(path);
    if (base.empty()) return 0;
    // The kept copy of a long name is made with the stem (and a very long extension) cut (keepBeside), so it is matched on the cut name.
    const std::string cutBase = keptCopyCutBase(base);
    if (cutBase.empty()) return 0;
    const std::string cutLeaf = cutBase.substr(cutBase.rfind('/') == std::string::npos ? 0 : cutBase.rfind('/') + 1);
    const size_t dot = cutLeaf.rfind('.');
    const size_t at = cutBase.size() - cutLeaf.size();
    const std::string prefix = cutBase.substr(0, at) + (dot == std::string::npos || dot == 0 ? cutLeaf : cutLeaf.substr(0, dot)) + " (kept copy ";
    bool unknown = false;
    size_t copies = 0;
    std::vector<std::pair<std::string, const FileEntry *>> found;
    for (auto it = drive.files.lower_bound(prefix); it != drive.files.end() && it->first.compare(0, prefix.size(), prefix) == 0; ++it)
        if (isKeptCopyName(it->first) && keptCopyBase(it->first) == cutBase && sameRecipe(it->second.recipe(), recipe)) {
            ++copies;
            found.push_back({it->first, &it->second});
        }
    if (found.empty()) return 0;
    // Nothing on the drive ties a kept copy to the name it was made from. When the name was cut, another deleted file of the same
    // bytes may have been cut to the same name, so the copies must be as many as those files: else one of them has none of its own.
    if (cutBase != base) {
        size_t originals = 0;
        history.forEachPathTail([&](const PathTail &t) {
            if (!t.hasPut || t.last.kind != Change::Delete || !sameRecipe(t.lastPut.change().recipe, recipe)) return;
            const std::string b = keptCopyBase(*t.path);
            if (!b.empty() && keptCopyCutBase(b) == cutBase) ++originals;
        });
        if (originals > copies) return 0;
    }
    for (const auto &f : found) {
        const int got = safe(f.first, f.second->version);
        if (got > 0) return 1;
        if (got < 0) unknown = true;
    }
    return unknown ? -1 : 0;
}

// Every folder above `path`, nearest last: "a/b/c" gives "a", "a/b".
std::vector<std::string> ancestorsOf(const std::string &path) {
    std::vector<std::string> out;
    for (size_t at = path.find('/'); at != std::string::npos; at = path.find('/', at + 1)) out.push_back(path.substr(0, at));
    return out;
}

int64_t nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// ---- the private files: a few little-endian integers and strings ----

void put64(Bytes &o, uint64_t v) {
    for (int i = 0; i < 8; ++i) o.push_back(uint8_t(v >> (8 * i)));
}
void put32(Bytes &o, uint32_t v) {
    for (int i = 0; i < 4; ++i) o.push_back(uint8_t(v >> (8 * i)));
}
void putStr(Bytes &o, const std::string &s) {
    put32(o, uint32_t(s.size()));
    o.insert(o.end(), s.begin(), s.end());
}

struct In {
    const Bytes &b;
    size_t at = 0;
    bool bad = false;
    size_t left() const { return b.size() - at; }
    uint64_t u64() {
        if (left() < 8) { bad = true; return 0; }
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= uint64_t(b[at + size_t(i)]) << (8 * i);
        at += 8;
        return v;
    }
    uint32_t u32() {
        if (left() < 4) { bad = true; return 0; }
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= uint32_t(b[at + size_t(i)]) << (8 * i);
        at += 4;
        return v;
    }
    std::string str() {
        uint32_t n = u32();
        if (bad || n > left()) { bad = true; return {}; }
        std::string s(b.begin() + std::ptrdiff_t(at), b.begin() + std::ptrdiff_t(at + n));
        at += n;
        return s;
    }
};

// 2: copy flag and known folders. 3: and per file its change time, identity,
// and when it was recorded. 4: and per own put the base it was journaled with. 5: and the parked entries (files this
// computer leaves out, kept so that they are still known as synced versions). A 2, 3, or 4 still loads: a 2 file is not
// trusted once, a 3 entry has no base recorded, and a 4 file parks nothing.
const char kSnapMagic[8] = {'J', 'D', 'S', 'N', 'A', 'P', 0x05, '\n'};
const char kSnapMagic4[8] = {'J', 'D', 'S', 'N', 'A', 'P', 0x04, '\n'};
const char kSnapMagic3[8] = {'J', 'D', 'S', 'N', 'A', 'P', 0x03, '\n'};  // before the base of an own put was recorded
const char kSnapMagic2[8] = {'J', 'D', 'S', 'N', 'A', 'P', 0x02, '\n'};
constexpr int64_t kRacyMs = 2000;
// A file system stamps the change time with a coarse clock (several milliseconds, or more).
// An edit that keeps the size and the modification time, made within one tick of the moment the
// entry was recorded, gets the same change time and cannot be told from no edit at all.
constexpr int64_t kRacyChangeMs = 100;

bool readWhole(const fs::path &p, Bytes &out) {
    IFile in(p, std::ios::binary);
    if (!in) return false;
    try {  // reading a folder as a file throws
        out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    } catch (const std::exception &) {
        return false;
    }
    return !in.bad();
}

// Temporary file, flush it to disk, then rename: a reader sees the old file
// or the new one, never half of one.
Status writeAtomic(const fs::path &dest, const Bytes &data) {
    fs::path tmp = dest;
    tmp += ".tmp";
    {
        OFile o(tmp, std::ios::binary | std::ios::trunc);
        if (!o) return io("cannot write " + tmp.string());
        if (!data.empty()) o.write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));
        o.flush();
        if (!o) return io("cannot write " + tmp.string());
    }
    if (!syncFile(tmp)) return io("cannot flush " + tmp.string());
    std::error_code ec;
    if (!replaceFile(tmp, dest, ec)) return io("cannot rename " + tmp.string());
    syncFolder(dest.parent_path());
    return Status::good();
}

// ---- the journal cache: files in state/cache, each ending in the SHA-256 of what comes before it

const char kSegMagic[8] = {'J', 'D', 'J', 'C', 'A', 'C', 0x01, '\n'};
const char kMetaMagic[8] = {'J', 'D', 'M', 'E', 'T', 'A', 0x01, '\n'};
const char kUnannMagic[8] = {'J', 'D', 'U', 'N', 'A', 'N', 0x01, '\n'};
constexpr size_t kOwnRenameMaxPairs = 1000;  // pairs of an own-rename walk looked at (a person's folders renamed in one pass are a few)
constexpr size_t kRenameHeldScan = 200000;  // files looked at under one renamed folder before it counts as held (real folders hold a few thousand)
constexpr int64_t kGapAskMs = 60 * 1000;  // the service's time is asked at most this often by the gap rule (local monotonic time)
constexpr int64_t kPolicyRefreshAwakeMs = int64_t(6) * 3600 * 1000;  // as the runner's: a walk after a longer gap reads policy/ first
constexpr int64_t kCleanupEveryMs = int64_t(6) * 3600 * 1000;   // runCleanup: at most this often (suspend-inclusive clock)
constexpr int64_t kCleanupRetryMs = 60 * 1000;                  // after a failure
constexpr size_t kMaxReasonBytes = 400;   // the refusal sentence kept in state/cleanup-last (the engine's own run about 100 bytes)
// What "nothing changed since a run that found nothing to do" is worth: a plan also changes with time alone (a version ages past the
// retention), so the mark is not trusted past this (this computer's own clock, seconds).
constexpr int64_t kCleanupIdleMaxSeconds = int64_t(24) * 3600;
const char kCleanIdleMagic[8] = {'J', 'D', 'C', 'L', 'I', 'D', 0x01, '\n'};
const char kCleanLastMagic[8] = {'J', 'D', 'C', 'L', 'L', 'S', 0x01, '\n'};
const char kListProvenMagic[8] = {'J', 'D', 'L', 'P', 'R', 'V', 0x01, '\n'};
constexpr int64_t kGapSeconds = 600;  // the gap rule (R6): more than 10 minutes of service time between two requests
const char kGcPendMagic[8] = {'J', 'D', 'G', 'C', 'P', 'N', 0x01, '\n'};
const char kGcNeedMagic[8] = {'J', 'D', 'G', 'C', 'N', 'D', 0x02, '\n'};
constexpr int kMaxSegments = 16;  // more files than this for one computer are joined into one

Bytes withChecksum(Bytes body) {
    const Fingerprint f = fingerprint(body.data(), body.size());
    body.insert(body.end(), f.begin(), f.end());
    return body;
}
bool checksumOk(const Bytes &raw) {
    if (raw.size() < 8 + 32) return false;
    const Fingerprint f = fingerprint(raw.data(), raw.size() - 32);
    return std::memcmp(f.data(), raw.data() + raw.size() - 32, 32) == 0;
}
std::string pad12(uint64_t n) {
    std::string s = std::to_string(n);
    return std::string(12 - std::min<size_t>(12, s.size()), '0') + s;
}
std::string segmentName(const DeviceId &d, uint64_t first, uint64_t last) { return "j-" + toHex(d) + "-" + pad12(first) + "-" + pad12(last); }
bool parseSegmentName(const std::string &name, DeviceId &d, uint64_t &first, uint64_t &last) {
    if (name.size() != 2 + 32 + 1 + 12 + 1 + 12 || name.compare(0, 2, "j-") != 0 || name[34] != '-' || name[47] != '-') return false;
    if (!deviceFromHex(name.substr(2, 32), d)) return false;
    for (size_t i : {35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59})
        if (name[i] < '0' || name[i] > '9') return false;
    first = std::stoull(name.substr(35, 12));
    last = std::stoull(name.substr(48, 12));
    return first >= 1 && last >= first;
}

// The batches a cache file holds, each as the bytes it was encoded to; false if the file is not what its name says.
bool readSegment(const fs::path &path, uint64_t first, uint64_t last, std::vector<Bytes> &out) {
    Bytes raw;
    if (!readWhole(path, raw) || !checksumOk(raw) || std::memcmp(raw.data(), kSegMagic, 8) != 0) return false;
    const size_t body = raw.size() - 32;
    In in{raw, 8};
    const uint32_t count = in.u32();
    if (in.bad || uint64_t(count) != last - first + 1) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t len = in.u32();
        if (in.bad || len > body - in.at) return false;
        out.emplace_back(raw.begin() + std::ptrdiff_t(in.at), raw.begin() + std::ptrdiff_t(in.at + len));
        in.at += len;
    }
    return in.at == body;
}

Bytes segmentBytes(const std::vector<const Bytes *> &batches) {
    Bytes o(kSegMagic, kSegMagic + 8);
    put32(o, uint32_t(batches.size()));
    for (const Bytes *b : batches) {
        put32(o, uint32_t(b->size()));
        o.insert(o.end(), b->begin(), b->end());
    }
    return withChecksum(std::move(o));
}

}  // namespace

int keptCopyStandsForTest(const State &drive, const DriveState &history, const std::string &path, const Recipe &recipe,
                          const std::function<int(const std::string &, const VersionId &)> &safe) {
    return keptCopyStands(drive, history, path, recipe, safe);
}

Device::Device(ObjectStore &store, fs::path folder, fs::path stateFolder)
    : Device(store, std::move(folder), std::move(stateFolder), Options()) {}

Device::Device(ObjectStore &store, fs::path folder, fs::path stateFolder, Options options)
    : store_(new Counted(store)), folder_(std::move(folder)), state_(std::move(stateFolder)),
      options_(std::move(options)) {
    loadHold();
    {   // what the bucket test showed, kept by the app's setup (state/list-proven)
        Bytes raw;
        if (readWhole(state_ / "list-proven", raw) && raw.size() == 8 + 1 + 32 && checksumOk(raw) && std::memcmp(raw.data(), kListProvenMagic, 8) == 0)
        {
            listProven_ = raw[8] == 1;
            listAnswered_ = true;
        }
    }
    if (options_.changesPerBatch == 0) options_.changesPerBatch = 1;
    if (options_.changesPerBatch > kMaxChangesPerBatch) options_.changesPerBatch = kMaxChangesPerBatch;
    if (options_.maxReplacesPerBatch == 0) options_.maxReplacesPerBatch = 1;
    if (options_.maxReplacesPerBatch > kMaxReplacesPerBatch) options_.maxReplacesPerBatch = kMaxReplacesPerBatch;
    leaveOut_ = std::make_shared<const LeaveOutList>(options_.leaveOut);
    // A pack this program has just put is written down at once, before any batch can announce it.
    index_.onPackWritten = [this](const std::string &key) {
        Fingerprint name;
        if (!packNameOfKey(key, name)) return;
        if (std::find(unannounced_.begin(), unannounced_.end(), name) != unannounced_.end()) return;
        unannounced_.push_back(name);
        saveUnannounced();
    };
}

Device::~Device() = default;

bool saveListAfterWriteProven(const fs::path &stateFolder, bool proven) {
    Bytes o(kListProvenMagic, kListProvenMagic + 8);
    o.push_back(proven ? 1 : 0);
    std::error_code ec;
    fs::create_directories(stateFolder, ec);
    return writeAtomic(stateFolder / "list-proven", withChecksum(std::move(o))).ok();
}

void Device::setListAfterWriteProven(bool proven) {
    listProven_ = proven;
    listAnswered_ = true;
    (void)jd::saveListAfterWriteProven(state_, proven);
}

Status Device::probeListIfNeeded() {
    if (!opened_ || !drive_ || !policyKnown_ || listAnswered_.load()) return Status::good();
    if (retentionState(policyEntries_, clockMs() / 1000, policyUnreadable_).chosenDays == kForeverDays) return Status::good();
    const int64_t mono = monoNowMs();
    if (listProbeAtMs_ >= 0 && mono < listProbeAtMs_) return Status::good();
    switch (probeListAfterWrite(*store_, clockMs() / 1000)) {
    case ListProbe::Proven: setListAfterWriteProven(true); break;
    case ListProbe::NotProven: setListAfterWriteProven(false); break;
    case ListProbe::Unknown: {   // a request failed: not an answer
        ++listProbeRetries_;
        int64_t wait = kCleanupRetryMs;
        for (int i = 1; i < listProbeRetries_ && wait < kCleanupEveryMs; ++i) wait *= 2;
        listProbeAtMs_ = mono + std::min(wait, kCleanupEveryMs);
        break;
    }
    }
    return Status::good();
}

void Device::setLeaveOut(const std::vector<std::string> &patterns) {
    auto next = std::make_shared<const LeaveOutList>(patterns);
    std::lock_guard<std::mutex> lock(leaveOutM_);
    leaveOut_ = std::move(next);
}

std::shared_ptr<const LeaveOutList> Device::leaveOut() const {
    std::lock_guard<std::mutex> lock(leaveOutM_);
    return leaveOut_;
}

void Device::forgetLeftOut(const LeaveOutList &list) {
    if (list.stamp() == leaveOutApplied_) return;
    leaveOutApplied_ = list.stamp();
    if (list.empty() && snap_.parked.empty()) return;
    // A name that stopped being left out: its entry comes back, to be read and compared once (recordedAtMs 0), so an unchanged
    // file is still exactly an old synced version. A file that is gone or is no longer a file was deleted or swapped while it was
    // left out: leaving out never deletes, so the entry is discarded and nothing is journaled for it.
    bool again = false;  // an entry kept parked because the system would not say what its path is
    for (auto it = snap_.parked.begin(); it != snap_.parked.end();) {
        if (!list.empty() && list.matchesPath(it->first)) { ++it; continue; }
        const FileFacts::Kind there = fileFacts(folder_ / fs::u8path(it->first)).kind;
        if (there == FileFacts::Unknown) { again = true; ++it; continue; }  // not shown is not gone: the entry waits, and is looked at again
        if (there == FileFacts::File) {
            Entry e = std::move(it->second);
            e.recordedAtMs = 0;
            snap_.files.insert_or_assign(it->first, std::move(e));
        }
        it = snap_.parked.erase(it);
        dirty_ = true;
    }
    if (again) leaveOutApplied_ = 0;  // the next call looks at those entries again
    if (list.empty()) return;
    for (auto it = snap_.files.begin(); it != snap_.files.end();) {
        if (list.matchesPath(it->first)) {
            snap_.parked.insert_or_assign(it->first, std::move(it->second));
            it = snap_.files.erase(it);
            dirty_ = true;
        } else ++it;
    }
    for (std::set<std::string> *names : {&snap_.folders, &snap_.dirs})
        for (auto it = names->begin(); it != names->end();) {
            if (list.matchesPath(*it)) { it = names->erase(it); dirty_ = true; }
            else ++it;
        }
    for (auto it = snap_.unverifiedFolders.begin(); it != snap_.unverifiedFolders.end();)
        it = snap_.folders.count(*it) ? std::next(it) : snap_.unverifiedFolders.erase(it);
}

uint64_t Device::storeRequestCount() const { return store_->requests; }
uint64_t Device::storeBytesDownloaded() const { return store_->bytesGot; }
ObjectStore &Device::countedStore() { return *store_; }

TransferPool *Device::transferPool() {
    if (!pool_) {
        const unsigned cores = options_.cores ? options_.cores : coresHere();
        pool_ = options_.pool ? options_.pool : makeThreadPool(options_.transfers > 0 ? options_.transfers : defaultTransfers(cores));
    }
    return pool_.get();
}

FileStore::RestoreOptions Device::fetchSettings() {
    TransferPool *base = transferPool();
    FileStore::RestoreOptions o;
    const size_t workers = options_.transfers > 0 ? size_t(options_.transfers) : base->workers();
    size_t connections = options_.fetchConnections > 0 ? size_t(options_.fetchConnections) : defaultFetchConnections(workers);
    connections = std::min<size_t>(kMaxTransfers, std::max<size_t>(1, connections));
    o.busy = std::min(workers, connections);
    // A fetch thread only waits for its reply and asks again at once; the replies are opened (decrypted, checked,
    // written) by the `workers` threads of the base pool, so those are the only threads doing processor work.
    // A pool the caller supplied (a deterministic one in a test) has no threads of its own to spare: it does both.
    if (options_.pool) {
        o.pool = base;
        o.connections = std::min(connections, base->workers());
        o.busy = std::min(o.busy, o.connections);
    } else {
        // Left to the engine (no number asked for), on a network store with no speed limit, the pull measures and
        // may add connections: the threads that wait for the replies are made for the most it may ask.
        // (The budget is applied to each pass, from what the pass really fetches: the threads are only waiting.)
        size_t cap = connections;
        if (options_.fetchConnections <= 0 && store_ && store_->isNetwork()) cap = std::min<size_t>(kMaxTransfers, std::max(connections, kMaxAutoConnections));
        if (!fetchPool_) fetchPool_ = makeThreadPool(int(cap));
        o.pool = fetchPool_.get();
        o.process = base;
        o.connections = std::min(connections, fetchPool_->workers());
        o.memoryBudget = options_.fetchMemoryBudget;
        if (cap > o.connections && options_.fetchConnections <= 0) {
            ConnectionTuner::Config c;
            c.start = o.connections;
            c.cap = std::min(cap, fetchPool_->workers());
            Counted *net = store_.get();
            c.mayGrow = [net] { return net->isNetwork() && !net->downloadLimited(); };
            if (hooks.steadyNow) c.now = hooks.steadyNow;
            if (hooks.arrivedBytes) c.arrived = hooks.arrivedBytes;
            o.tuner = std::make_shared<ConnectionTuner>(c);
        }
    }
    o.groupSize = std::max<size_t>(1, options_.saveEvery);
    return o;
}

TransferPool *Device::cuttingPool() {
    TransferPool *all = transferPool();
    if (options_.pool || options_.transfers > 0) return all;  // the caller's pool, or a number asked for: as it is
    if (!cutPool_) {
        const unsigned cores = options_.cores ? options_.cores : coresHere();
        const size_t window = cuttingWindow(all->workers(), cores);
        if (window > 0) cutPool_ = makeWindowView(pool_, window);
    }
    return cutPool_.get();  // null: the caller sends each pack itself
}

namespace {
// The version in a pin's first line ("JDPIN " and digits only, no leading zero, at most 6): 0 when it is not one.
int pinVersionOf(const std::string &line) {
    if (line.compare(0, 6, "JDPIN ") != 0 || line.size() < 7 || line.size() > 6 + 6 || line[6] == '0') return 0;
    int v = 0;
    for (size_t i = 6; i < line.size(); ++i) {
        if (line[i] < '0' || line[i] > '9') return 0;
        v = v * 10 + (line[i] - '0');
    }
    return v;
}
constexpr int kNewestPin = 2;  // the newest pin this build opens; the pin file never goes down from what it holds
}  // namespace

Status Device::checkPin() {
    const fs::path file = state_ / "pin";
    std::string kind;
    uint64_t sequence = 0;
    if (const OwnedCrypto *c = options_.crypto.get()) {
        const DeviceId id(c->driveId());
        kind = "encrypted " + toHex(id);
        sequence = c->keySequence();
    } else {
        kind = "plain";
    }
    const auto text = [&](uint64_t seen, int version) {
        std::string t = "JDPIN " + std::to_string(version) + "\n" + kind + "\n";
        if (options_.crypto) t += "sequence " + std::to_string(seen) + "\n";
        return Bytes(t.begin(), t.end());
    };
    Bytes raw;
    if (!readWhole(file, raw)) {
        // A pin that is there but cannot be read is a refusal, never a reason to make a new one.
        std::error_code ec;
        if (fs::status(file, ec).type() != fs::file_type::not_found)
            return Status::error(Status::DriveMismatch, "this computer's record of the drive cannot be read; not opening it");
        // A state folder from before pins exists only for a plain drive.
        if (options_.crypto && fs::exists(state_ / "device", ec))
            return Status::error(Status::DriveMismatch, "this computer was set up for a plain drive; not opening an encrypted one");
        if (Status st = writeAtomic(file, text(sequence, 1)); !st.ok()) return st;
        pinVersion_ = 1;
        return Status::good();
    }
    // "JDPIN 1", the kind, and for an encrypted drive the highest key object sequence seen ("sequence N",
    // absent in a pin from before sequences: 0).
    const std::string all(raw.begin(), raw.end());
    std::vector<std::string> lines;
    for (size_t at = 0; at < all.size();) {
        size_t end = all.find('\n', at);
        if (end == std::string::npos) { lines.clear(); lines.push_back(""); break; }  // no final newline: damaged
        lines.push_back(all.substr(at, end - at));
        at = end + 1;
    }
    uint64_t pinned = 0;
    const int version = lines.empty() ? 0 : pinVersionOf(lines[0]);
    if (version > kNewestPin && (lines.size() == 2 || lines.size() == 3))
        return Status::error(Status::DriveMismatch,
                             "this computer's record of the drive was written by a newer JeffDrive; this version will not open it");
    bool fine = (lines.size() == 2 || lines.size() == 3) && version >= 1 && version <= kNewestPin;
    if (fine && lines.size() == 3) {
        const std::string &l = lines[2];
        fine = l.compare(0, 9, "sequence ") == 0 && l.size() > 9 && l.size() <= 9 + 12;
        for (size_t i = 9; fine && i < l.size(); ++i) {
            fine = l[i] >= '0' && l[i] <= '9';
            if (fine) pinned = pinned * 10 + uint64_t(l[i] - '0');
        }
    }
    if (!fine)
        return Status::error(Status::DriveMismatch, "this computer's record of the drive is damaged; not opening it");
    if (lines[1] != kind)
        return Status::error(Status::DriveMismatch,
                             "this computer was set up for a different drive or kind of drive (encrypted or not); not opening it");
    pinVersion_ = version;
    if (!options_.crypto) return lines.size() == 2 ? Status::good()
        : Status::error(Status::DriveMismatch, "this computer's record of the drive is damaged; not opening it");
    if (sequence < pinned)
        return Status::error(Status::DriveMismatch,
                             "the key object in the bucket is older than one this computer has already seen; not opening it");
    if (sequence > pinned) return writeAtomic(file, text(sequence, std::max(version, 1)));
    return Status::good();
}

// Raises the pin file's first line to JDPIN <version>, keeping the rest of the file as it is. Never lowers it.
Status Device::raisePinTo(int version) {
    const fs::path file = state_ / "pin";
    Bytes raw;
    if (!readWhole(file, raw))
        return Status::error(Status::DriveMismatch, "this computer's record of the drive cannot be read; not changing it");
    const std::string all(raw.begin(), raw.end());
    const size_t nl = all.find('\n');
    const int have = nl == std::string::npos ? 0 : pinVersionOf(all.substr(0, nl));
    if (have < 1 || have > kNewestPin || version > kNewestPin)
        return Status::error(Status::DriveMismatch, "this computer's record of the drive is damaged; not changing it");
    if (version <= have) { pinVersion_ = have; return Status::good(); }
    const std::string t = "JDPIN " + std::to_string(version) + all.substr(nl);
    if (Status st = writeAtomic(file, Bytes(t.begin(), t.end())); !st.ok()) return st;
    pinVersion_ = version;
    return Status::good();
}

// A batch just read from a journal. Version 4 batches carry Free records; one of this computer's own id, or of an id it gave up (retired),
// proves the feature was used here, whatever else was lost (design 4.2, signal c). Static `fold` cannot set a member, so the read sites call this.
void Device::noteFreed(const Batch &b) {
    if (ooSeen_ || b.freed.empty()) return;
    if (b.device == id_ || retiredIds().count(toHex(b.device)) != 0) {
        ooSeen_ = true;
        ooSettle_ = true;  // the pin and the policy are settled once, when the pass that read it ends (refresh)
    }
}

int Device::ooProbe() const {
    if (ooLatched_ || ooSeen_ || pinVersion_ >= 2) { ooLatched_ = true; return 1; }
    if (ooAbsent_) return 0;
    bool unknown = false;
    const auto look = [&](const fs::path &p) {  // true: there
        const FileFacts::Kind k = fileFacts(p).kind;
        if (k == FileFacts::Unknown) unknown = true;
        return k != FileFacts::Missing && k != FileFacts::Unknown;
    };
    bool there = look(state_ / "policy") || look(freedIndexPath(folder_, id_));  // there, even if it cannot be read
    if (!there) {
        const bool retiredKnown = fileFacts(state_ / "retired").kind != FileFacts::Unknown;
        if (!retiredKnown) unknown = true;
        for (const std::string &r : retiredIds()) {
            DeviceId d;
            if (deviceFromHex(r, d) && look(freedIndexPath(folder_, d))) { there = true; break; }
        }
    }
    if (there) { ooLatched_ = true; return 1; }
    if (unknown) return -1;
    ooAbsent_ = true;
    return 0;
}

bool Device::oo() const { return ooProbe() == 1; }

void Device::loadPolicy() {
    policy_ = FolderPolicy();
    policyLost_ = false;
    if (!oo()) return;
    Bytes raw;
    FolderPolicy p;
    if (readWhole(state_ / "policy", raw) && FolderPolicy::decode(raw, p)) policy_ = std::move(p);
    else policyLost_ = true;
}

// F1: once the feature is known to have been used, the pin says so, whichever file that fact was read from.
Status Device::settleOo() {
    ooSettle_ = false;
    if (ooProbe() < 0)  // like a pin that cannot be read: not a reason to say "not used" (nothing is raised) nor "used" (it is for good)
        return Status::error(Status::DriveMismatch, "this computer's record of the folders it keeps cannot be read; not opening the drive");
    if (oo() && pinVersion_ < 2) {
        if (Status st = raisePinTo(2); !st.ok()) return st;
        if (hooks.afterPinRaise) hooks.afterPinRaise();
    }
    loadPolicy();
    return Status::good();
}

Status Device::setPolicy(const FolderPolicy &p) {
    if (!options_.folderChoice) return Status::error(Status::BadArgument, "choosing folders is not turned on");
    if (!p.valid()) return Status::error(Status::BadArgument, "the folder policy is not valid");
    if (!opened_)
        if (Status st = open(); !st.ok()) return st;
    return writeFolderPolicy(p);
}

// The first-use order (design 4.2): the policy, then the pin, and only then anything that acts on the policy.
Status Device::writeFolderPolicy(const FolderPolicy &p) {
    const Bytes raw = p.encode();
    if (Status st = writeAtomic(state_ / "policy", raw); !st.ok()) return st;
    ooLatched_ = true;
    policy_ = p;
    policyLost_ = false;
    if (hooks.afterPolicyWrite) hooks.afterPolicyWrite();
    if (pinVersion_ < 2) {
        if (Status st = raisePinTo(2); !st.ok()) return st;
        if (hooks.afterPinRaise) hooks.afterPinRaise();
    }
    return Status::good();
}

namespace {
// The rule of a drive file's folder under a policy, asked once for each folder (the pull and the online list ask it of every file).
class OffFolders {
public:
    OffFolders(const FolderPolicy &policy, bool lost) : policy_(policy), lost_(lost) {}
    bool lost() const { return lost_; }
    // True if the policy turns off the folder that holds the file (never when the policy is lost: nothing is known then).
    bool off(const std::string &path) {
        if (lost_) return false;
        const size_t at = path.rfind('/');
        const std::string folder = at == std::string::npos ? std::string() : path.substr(0, at);
        auto it = memo_.find(folder);
        if (it == memo_.end()) it = memo_.emplace(folder, policy_.ruleFor(path, false) == FolderRule::Off).first;
        return it->second;
    }

private:
    const FolderPolicy &policy_;
    bool lost_;
    std::unordered_map<std::string, bool> memo_;
};
}  // namespace

OnlineList Device::onlineList(const std::string &folder, size_t limit) {
    OnlineList out;
    if (!drive_ || !oo()) return out;
    out.policyLost = policyLost_;
    const State &drive = currentState();
    const std::shared_ptr<const LeaveOutList> left = leaveOut();
    OffFolders rules(policy_, policyLost_);
    const std::string from = folder.empty() ? std::string() : folder + "/";
    for (auto it = drive.files.lower_bound(from); it != drive.files.end() && it->first.compare(0, from.size(), from) == 0; ++it) {
        const std::string &path = it->first;
        if (snap_.files.count(path) || parked_.count(path)) continue;
        if (!left->empty() && left->matchesPath(path)) continue;
        if (!policyLost_ && !rules.off(path)) continue;
        // (the pull brings the computer's own conflict copy whatever its folder says: it is not online-only)
        if (!policyLost_ && it->second.conflictCopy && it->second.version.device == id_) continue;
        ++out.total;
        out.totalBytes += it->second.size;
        if (out.files.size() < limit) out.files.push_back({path, it->second.size, it->second.mtimeMs, it->second.executable, it->second.version});
    }
    return out;
}

bool Device::adoptAsEdit(const std::string &path) {
    if (!drive_ || !oo() || snap_.files.count(path)) return false;
    const State &drive = currentState();
    const auto head = drive.files.find(path);
    if (head == drive.files.end() || head->second.conflictCopy) return false;
    const FileFacts f = fileFacts(folder_ / fs::u8path(path));
    if (f.kind != FileFacts::File) return false;
    Entry e;
    e.mtimeMs = f.mtimeMs;
    e.executable = head->second.executable;  // the head's flag, not the file's: a restore that changed only the flag is an edit the publish finds
    e.version = head->second.version;
    e.recipe = head->second.recipe();
    e.recordedAtMs = 0;   // never trusted: the file is read again and compared
    e.unverified = true;  // made from a record, not from a look
    snap_.files[path] = std::move(e);
    dirty_ = true;
    if (saveSnapshot().ok()) dirty_ = false;
    return true;
}

bool Device::isOnlineOnly(const std::string &path) {
    if (!drive_ || !oo() || policyLost_) return false;
    const State &drive = currentState();
    const auto it = drive.files.find(path);
    if (it == drive.files.end() || snap_.files.count(path) || parked_.count(path)) return false;
    if (leaveOut()->matchesPath(path)) return false;
    if (policy_.ruleFor(path, false) != FolderRule::Off) return false;
    return !(it->second.conflictCopy && it->second.version.device == id_);  // (the pull brings the computer's own conflict copy whatever its folder says)
}

Result<DeleteOnlineSummary> Device::deleteOnline(const std::vector<OnlineDelete> &files, const std::function<bool()> &stop) {
    Result<DeleteOnlineSummary> r;
    DeleteOnlineSummary &sum = r.value;
    sum.results.assign(files.size(), OnlineDeleteResult::NotReached);
    if (!opened_) {
        if (Status st = open(); !st.ok()) { r.status = st; return r; }
    }
    if (!oo()) { sum.refused = "online-only files are not in use on this computer"; return r; }
    if (policyLost_) { sum.refused = "this computer does not know which folders it keeps"; return r; }
    if (held_) { sum.refused = "the folder is empty where files are recorded; nothing is removed from the drive until the person answers"; return r; }
    killed_ = false;
    ownDiverged_ = false;
    // The versions asked about are the drive's as this computer last read them: read again just before, so that a head another computer
    // changed since the list is seen now.
    if (Status st = refresh(false, false); !st.ok()) { opened_ = false; r.status = st; return r; }
    if (!ownVerified_) {
        bool same = true;
        if (Status st = verifyOwnJournal(same); !st.ok()) { opened_ = false; r.status = st; return r; }
        if (!same) {
            ownDiverged_ = cacheSuspect_ = dropSnapshot_ = true;
            opened_ = false;
            r.status = io("this computer's journal differs from its local cache");
            return r;
        }
    }
    HistoryOptions ho;
    ho.packsExist = ho.searchPacks = true;
    History asking(*this, ho);
    PackAsk packThere;  // packs asked about in this call
    std::vector<size_t> chunkAt;  // positions in `files` of the Deletes waiting to be written
    std::vector<Change> chunk;
    uint64_t chunkBytes = 0;
    auto flush = [&]() -> Status {
        if (chunk.empty()) return Status::good();
        if (hooks.beforeDeleteOnlineBatch && hooks.beforeDeleteOnlineBatch()) { killed_ = true; return io("stopped before the batch (test)"); }
        joinRoster();
        const size_t announce = std::min(unannounced_.size(), kMaxAnnouncedPacks);
        auto w = writer_->append(std::move(chunk), clockMs(), std::vector<Fingerprint>(unannounced_.begin(), unannounced_.begin() + std::ptrdiff_t(announce)));
        chunk.clear();
        if (!w.ok()) {
            for (size_t k : chunkAt) sum.results[k] = OnlineDeleteResult::Refused;
            chunkAt.clear();
            chunkBytes = 0;
            if (w.status.code == Status::Exists) ownDiverged_ = cacheSuspect_ = true;
            return w.status;
        }
        forgetAnnounced(w.value);
        noteUnsaved(w.value);
        fold(snap_, w.value);
        dirty_ = true;
        addToDrive(w.value);
        readSeq_[id_] = std::max(readSeq_[id_], w.value.sequence);
        saveCache();
        if (unannouncedDirty_) saveUnannounced();
        if (observer.published)
            for (const Change &c : w.value.changes)
                if (c.kind == Change::Delete) observer.published(c.path, Note::Deleted);
        for (size_t k : chunkAt) sum.results[k] = OnlineDeleteResult::Deleted;
        sum.deleted += chunkAt.size();
        sum.deletedBytes += chunkBytes;
        chunkAt.clear();
        chunkBytes = 0;
        if (hooks.afterDeleteOnlineBatch && hooks.afterDeleteOnlineBatch()) { killed_ = true; return io("stopped after the batch (test)"); }
        if (Status s = saveSnapshot(); !s.ok()) return s;
        dirty_ = false;
        return Status::good();
    };
    std::set<std::string> seen;
    Status result = Status::good();
    for (size_t i = 0; i < files.size() && result.ok(); ++i) {
        if (stop && stop()) { sum.stopped = true; break; }
        const OnlineDelete &f = files[i];
        const State &drive = currentState();
        const auto it = drive.files.find(f.path);
        if (it == drive.files.end() || !seen.insert(f.path).second) { sum.results[i] = OnlineDeleteResult::NotOnlineOnly; continue; }
        if (snap_.files.count(f.path)) { sum.results[i] = OnlineDeleteResult::HasEntry; continue; }
        if (leaveOut()->matchesPath(f.path)) { sum.results[i] = OnlineDeleteResult::LeftOut; continue; }
        if (!isOnlineOnly(f.path)) { sum.results[i] = OnlineDeleteResult::NotOnlineOnly; continue; }
        // The disk is looked at too: a lost record (a dropped snapshot, the unsure marker) makes a held file look online-only, and removing its name from
        // the drive from here would take the person's file away at the next pull.
        if (fileFacts(folder_ / fs::u8path(f.path)).kind != FileFacts::Missing) { sum.results[i] = OnlineDeleteResult::OnThisComputer; continue; }
        if (!(it->second.version == f.version)) { sum.results[i] = OnlineDeleteResult::HeadMoved; continue; }
        if (it->second.conflictCopy || drive_->liveHeads(f.path) > 1) { sum.results[i] = OnlineDeleteResult::Conflict; continue; }
        // The bytes must be restorable from Deleted Files: every piece of the head is in a pack the bucket still has.
        bool there = false;
        {
            auto page = asking.versions(f.path, 0, size_t(1) << 20, &packThere);
            if (page.ok())
                for (const VersionInfo &vi : page.value.items)
                    if (vi.id == f.version) there = vi.available == Availability::Yes;
        }
        if (!there) { sum.results[i] = OnlineDeleteResult::PiecesMissing; continue; }
        Change c;
        c.kind = Change::Delete;
        c.path = f.path;
        c.base = f.version;
        chunk.push_back(std::move(c));
        chunkAt.push_back(i);
        chunkBytes += it->second.size;
        if (chunk.size() >= options_.changesPerBatch) result = flush();
    }
    if (result.ok()) result = flush();
    if (!result.ok()) opened_ = false;
    r.status = result;
    return r;
}

constexpr size_t kMoveOnlineMaxChanges = 10000;  // one batch (the cap of a batch's changes): a Delete and a Put for each file, so half as many files

Status Device::readyForNoUploadWrite() {
    killed_ = false;
    ownDiverged_ = false;
    if (Status st = refresh(true, false, false); !st.ok()) { opened_ = false; return st; }
    if (!ownVerified_) {
        bool same = true;
        if (Status st = verifyOwnJournal(same); !st.ok()) { opened_ = false; return st; }
        if (!same) {
            ownDiverged_ = cacheSuspect_ = dropSnapshot_ = true;
            opened_ = false;
            return io("this computer's journal differs from its local cache");
        }
    }
    return Status::good();
}

Status Device::writeNoUploadBatch(std::vector<Change> changes, const std::function<bool()> &before, const std::function<bool()> &after, bool *durable) {
    if (durable) *durable = false;
    if (changes.empty()) return Status::good();
    if (before && before()) { killed_ = true; return io("stopped before the batch (test)"); }
    joinRoster();
    const size_t announce = std::min(unannounced_.size(), kMaxAnnouncedPacks);
    auto w = writer_->append(std::move(changes), clockMs(), std::vector<Fingerprint>(unannounced_.begin(), unannounced_.begin() + std::ptrdiff_t(announce)));
    if (!w.ok()) {
        if (w.status.code == Status::Exists) ownDiverged_ = cacheSuspect_ = true;
        return w.status;
    }
    if (durable) *durable = true;
    forgetAnnounced(w.value);
    noteUnsaved(w.value);
    fold(snap_, w.value);
    // A Put of bytes this disk does not hold makes no record here (a record without its file would be journaled as a Delete by the next walk):
    // the entry fold made for it goes, as a pull leaves none for a file it did not place.
    for (const Change &c : w.value.changes)
        if (c.kind == Change::Put && fileFacts(folder_ / fs::u8path(c.path)).kind == FileFacts::Missing) snap_.files.erase(c.path);
    dirty_ = true;
    addToDrive(w.value);
    readSeq_[id_] = std::max(readSeq_[id_], w.value.sequence);
    saveCache();
    if (unannouncedDirty_) saveUnannounced();
    if (observer.published)
        for (const Change &c : w.value.changes)
            observer.published(c.path, c.kind == Change::Delete ? Note::Deleted : Note::Added);
    if (after && after()) { killed_ = true; return io("stopped after the batch (test)"); }
    if (Status s = saveSnapshot(); !s.ok()) return s;
    dirty_ = false;
    return Status::good();
}

Result<MoveOnlineResult> Device::moveOnline(const std::string &from, const std::string &to, const std::vector<OnlineDelete> &expected) {
    Result<MoveOnlineResult> r;
    MoveOnlineResult &sum = r.value;
    if (!opened_) {
        if (Status st = open(); !st.ok()) { r.status = st; return r; }
    }
    if (!oo()) { sum.refused = "online-only files are not in use on this computer"; return r; }
    if (policyLost_) { sum.refused = "this computer does not know which folders it keeps"; return r; }
    if (held_) { sum.refused = "the folder is empty where files are recorded; nothing is moved on the drive until the person answers"; return r; }
    const auto folderName = [](const std::string &f) { return !f.empty() && f.front() != '/' && f.back() != '/' && validPath(f); };
    if (!folderName(from) || !folderName(to) || from == to || to.compare(0, from.size() + 1, from + "/") == 0 || from.compare(0, to.size() + 1, to + "/") == 0) {
        sum.refused = "that is not a folder name that can be used";
        return r;
    }
    if (Status st = readyForNoUploadWrite(); !st.ok()) { r.status = st; return r; }
    std::map<std::string, VersionId> listed;
    for (const OnlineDelete &e : expected) listed[e.path] = e.version;
    const std::string under = from + "/";
    const State &drive = currentState();
    // Every file of the drive under the folder: a file with a record or a file on the disk here is no online-only file, and the person renames
    // a folder that is partly on this disk with the file manager (the next publish follows it); nothing is written then.
    std::vector<std::string> names;
    for (auto it = drive.files.lower_bound(under); it != drive.files.end() && it->first.compare(0, under.size(), under) == 0; ++it) names.push_back(it->first);
    if (names.empty()) { sum.refused = "there are no files of the drive under that folder"; return r; }
    if (names.size() * 2 > std::min<size_t>(kMoveOnlineMaxChanges, options_.changesPerBatch)) {
        sum.refused = "that folder has too many files to rename here at once";
        return r;
    }
    for (const std::string &p : names)
        if (snap_.files.count(p) || parked_.count(p) || fileFacts(folder_ / fs::u8path(p)).kind != FileFacts::Missing) {
            sum.refused = "some of its files are on this computer: rename the folder in your file manager instead";
            return r;
        }
    HistoryOptions ho;
    ho.packsExist = ho.searchPacks = true;
    History asking(*this, ho);
    PackAsk packThere;
    std::vector<Change> deletes, puts;
    const auto skip = [&](const std::string &p, const char *why) { sum.skipped.push_back({p, why}); };
    for (const std::string &p : names) {
        const FileEntry &fe = drive.files.at(p);
        const std::string dest = to + "/" + p.substr(under.size());
        auto l = listed.find(p);
        if (l == listed.end()) { skip(p, "it was not in the list you were shown"); continue; }
        if (leaveOut()->matchesPath(p)) { skip(p, "it is on the Leave Out list"); continue; }
        if (!isOnlineOnly(p)) { skip(p, "it is not an online-only file of this computer"); continue; }
        if (!(fe.version == l->second)) { skip(p, "another computer changed it since you saw it"); continue; }
        if (fe.conflictCopy || drive_->liveHeads(p) > 1) { skip(p, "it has more than one version that is current"); continue; }
        if (pathFault(dest) != PathFault::None) { skip(p, "its new name cannot be used"); continue; }
        bool taken = drive.files.count(dest) != 0 || drive.folders.count(dest) != 0;  // a file or a folder is at the new name
        for (size_t at = dest.find('/'); !taken && at != std::string::npos; at = dest.find('/', at + 1)) taken = drive.files.count(dest.substr(0, at)) != 0;
        if (taken) { skip(p, "there is already something at its new name"); continue; }
        if (leaveOut()->matchesPath(dest)) { skip(p, "its new name is on the Leave Out list"); continue; }
        // This computer's own view of the new name: a file or a folder on the disk, a record, or a file waiting to be pulled there. The drive does not
        // show these yet, and a Put there would meet them (a download, a conflict copy, or a name the person is using).
        bool here = fileFacts(folder_ / fs::u8path(dest)).kind != FileFacts::Missing;
        const std::string below = dest + "/";
        const auto inside = [&](const auto &m) {
            if (m.count(dest)) return true;
            auto it = m.lower_bound(below);
            return it != m.end() && it->first.compare(0, below.size(), below) == 0;
        };
        here = here || inside(snap_.files) || inside(parked_);
        if (here) { skip(p, "there is already something at its new name on this computer"); continue; }
        bool there = false;
        {
            auto page = asking.versions(p, 0, size_t(1) << 20, &packThere);
            if (page.ok())
                for (const VersionInfo &vi : page.value.items)
                    if (vi.id == fe.version) there = vi.available == Availability::Yes;
        }
        if (!there) { skip(p, "its pieces are not all in the storage"); continue; }
        Change d;
        d.kind = Change::Delete;
        d.path = p;
        d.base = fe.version;
        deletes.push_back(std::move(d));
        Change c;
        c.kind = Change::Put;
        c.path = dest;
        c.recipe = fe.recipe();
        c.mtimeMs = fe.mtimeMs;
        c.executable = fe.executable;
        puts.push_back(std::move(c));
    }
    sum.moved = deletes.size();
    // The rule first, and only added to: a power cut between the two writes leaves the new name off and the old rule where it was (nothing downloads).
    FolderPolicy next = policy_;
    if (!deletes.empty()) {
        next = policy_.withRuleMoved(from, to, true);
        if (next.ruleFor(to, true) != FolderRule::Off && !next.byFolder.count(to)) next.byFolder[to] = FolderRule::Off;  // (C6 i: the person renamed an off folder)
        if (next != policy_ && next.valid())
            if (Status st = writeFolderPolicy(next); !st.ok()) { sum.moved = 0; r.status = st; return r; }
    }
    std::vector<Change> batch = std::move(deletes);  // deletes first, then the puts
    for (Change &c : puts) batch.push_back(std::move(c));
    bool durable = false;
    if (Status st = writeNoUploadBatch(std::move(batch), hooks.beforeMoveOnlineBatch, hooks.afterMoveOnlineBatch, &durable); !st.ok()) {
        opened_ = false;
        if (!durable) sum.moved = 0;  // (a save that failed after the batch was written leaves the files moved: the count stands beside the error)
        r.status = st;
        return r;
    }
    // C5, as the drive is now: with nothing left under the old folder its rules go (a file another computer added under it meanwhile, or one that was
    // skipped, keeps them beside the new). A rule below the old folder that was not copied (the new place has rules of its own) stays.
    bool left = refresh(true, false, false).ok() ? false : true;  // (the drive is read again: a file another computer put there meanwhile counts; unread, the rules stay)
    if (!left) {
        const State &now = currentState();
        auto it = now.files.lower_bound(under);
        left = it != now.files.end() && it->first.compare(0, under.size(), under) == 0;
    }
    if (sum.moved > 0) {
        if (!left) {
            FolderPolicy done = policy_;  // (as it is now: the refresh above may have followed another computer's rename)
            for (auto it = done.byFolder.lower_bound(from); it != done.byFolder.end() && it->first.compare(0, from.size(), from) == 0;) {
                const bool inFrom = it->first.size() == from.size() || it->first[from.size()] == '/';
                if (inFrom && (it->first.size() == from.size() || policy_.byFolder.count(to + it->first.substr(from.size())))) it = done.byFolder.erase(it);  // (the folder's own rule goes even when a rule above the new name covers it)
                else ++it;
            }
            if (done != policy_ && done.valid())
                if (Status st = writeFolderPolicy(done); !st.ok()) { r.status = st; return r; }
            sum.ruleMoved = true;
        }
    }
    return r;
}

Status Device::loadIdentity() {
    const fs::path file = state_ / "device";
    identityMinted_ = false;
    Bytes raw;
    if (readWhole(file, raw)) {
        // "JDDEVICE 1\n<32 hex digits>\n<display name>\n"
        std::string text(raw.begin(), raw.end());
        size_t a = text.find('\n'), b = a == std::string::npos ? a : text.find('\n', a + 1),
               c = b == std::string::npos ? b : text.find('\n', b + 1);
        DeviceId id;
        if (c == std::string::npos || text.compare(0, a, "JDDEVICE 1") != 0 ||
            !deviceFromHex(text.substr(a + 1, b - a - 1), id) || !validDeviceName(text.substr(b + 1, c - b - 1)))
            return Status::error(Status::Corrupt, "damaged device file: " + file.string());
        id_ = id;
        name_ = text.substr(b + 1, c - b - 1);
        // An id given up earlier is never written under again, even after a stop
        // between recording that and saving the new one.
        if (retiredIds().count(toHex(id_)) != 0) return saveIdentity(randomDeviceId());
        return Status::good();
    }
    if (!validDeviceName(options_.displayName)) return Status::error(Status::BadArgument, "bad device name");
    name_ = options_.displayName;
    identityMinted_ = true;
    return saveIdentity(randomDeviceId());
}

Status Device::saveIdentity(const DeviceId &id) {
    id_ = id;
    ooAbsent_ = false;
    std::string text = "JDDEVICE 1\n" + toHex(id_) + "\n" + name_ + "\n";
    return writeAtomic(state_ / "device", Bytes(text.begin(), text.end()));
}

std::set<std::string> Device::retiredIds() const {
    ++retiredReads_;
    std::set<std::string> out;
    Bytes raw;
    if (!readWhole(state_ / "retired", raw)) return out;
    std::string text(raw.begin(), raw.end());
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        out.insert(text.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

// Nobody reads a device's journal past a damaged batch, so what this device
// journals under its old id after that point reaches no one. It takes a new
// id (keeping its name and its snapshot), and every file whose recorded
// version is in the lost part goes back to the last version of that path the
// drive can still read, so the next publish journals the file again under the
// new id and on top of the right base: no conflict copy, for a device that
// works alone. A delete that only the lost part recorded cannot be found
// again: the file comes back at the next pull, and nothing of the user's is lost.
Status Device::retireIdentity(const std::string &damagedKey) {
    const DeviceId old = id_;
    uint64_t from = 0;  // first lost sequence; 0 if the key cannot be read: everything of the old id is suspect
    {
        const size_t slash = damagedKey.rfind('/');
        const std::string tail = slash == std::string::npos ? std::string() : damagedKey.substr(slash + 1);
        for (char ch : tail) {
            if (ch < '0' || ch > '9') { from = 0; break; }
            from = from * 10 + uint64_t(ch - '0');
        }
    }
    // What the entries say about the files is no evidence from here on (they may name the lost part): written first.
    if (Status st = setDoubtAll(); !st.ok()) return st;
    // U1 (design 8): the snapshot never saw some own batch (a list that fails counts), so a Free may be in the lost part. The marker is written
    // before state/retired. A "first" marker stands as it is; a "pending" one is widened back to "first": this retire may have lost more Frees
    // than the walks since the last one had read past.
    if (oo()) {
        bool fire = unsureMark_ == UnsureMark::Pending;
        if (unsureMark_ == UnsureMark::None) {
            auto l = store_->list(journalPrefix(old), l0_ == 0 ? std::string() : journalKey(old, l0_), 1);
            fire = !l.ok() || !l.value.empty();
        }
        if (fire) {
            if (Status st = writeUnsureMark(UnsureMark::First, {}); !st.ok()) return st;
            if (hooks.afterUnsureMarker) hooks.afterUnsureMarker();
        }
    }
    const State &known = currentState();
    std::set<std::string> retired = retiredIds();
    retired.insert(toHex(old));
    std::string list;
    for (const std::string &r : retired) list += r + "\n";
    if (Status st = writeAtomic(state_ / "retired", Bytes(list.begin(), list.end())); !st.ok()) return st;
    ooAbsent_ = false;
    for (auto it = snap_.files.begin(); it != snap_.files.end();) {
        Entry &e = it->second;
        if (e.version.device != old || e.version.sequence < from) { ++it; continue; }
        const HistoryEntry *keep = nullptr;
        std::vector<HistoryEntry> history = drive_->history(it->first);
        for (const HistoryEntry &h : history)
            if (h.version.device == old && h.version.sequence < from) keep = &h;
        if (!keep || keep->kind != Change::Put) {
            // Nothing of the old id's before the lost part. The lost put was edited from `base`: if this computer
            // knows that version of the path, the entry stands on it, and the file is put again from it (the same
            // bytes under the same base are one version with the lost put, and an edit of another computer's that
            // this computer has not applied stays a second edit of that base: a conflict copy, never replaced).
            // The put had no base, or none is recorded (an older snapshot), or it is not known here: the file is
            // put as new. The version the path has in this computer's view is never taken for the base.
            const HistoryEntry *from = nullptr;
            if (e.baseRecorded && !e.base.none())
                for (const HistoryEntry &h : history)
                    if (h.version == e.base && h.kind == Change::Put) from = &h;
            if (!from) {
                it = snap_.files.erase(it);
                continue;
            }
            e.version = from->version;
            e.recipe = from->recipe;
            e.mtimeMs = from->mtimeMs;
            e.executable = from->executable;
            e.baseRecorded = false;
            e.base = VersionId();
            e.conflictCopy = false;
            e.recordedAtMs = 0;
            e.unverified = true;  // rewritten from the journal: no file was seen
            ++it;
            continue;
        }
        e.version = keep->version;
        e.baseRecorded = false;
        e.base = VersionId();
        e.recipe = keep->recipe;
        e.mtimeMs = keep->mtimeMs;
        e.executable = keep->executable;
        e.conflictCopy = false;
        e.recordedAtMs = 0;  // never trusted: the file is read again and compared
        e.unverified = true;
        ++it;
    }
    for (auto it = snap_.parked.begin(); it != snap_.parked.end();)
        it = it->second.version.device == old && it->second.version.sequence >= from ? snap_.parked.erase(it) : std::next(it);
    for (auto it = snap_.folders.begin(); it != snap_.folders.end();)
        it = known.folders.count(*it) ? std::next(it) : snap_.folders.erase(it);
    for (auto it = snap_.unverifiedFolders.begin(); it != snap_.unverifiedFolders.end();)
        it = snap_.folders.count(*it) ? std::next(it) : snap_.unverifiedFolders.erase(it);
    snap_.lastSequence = 0;  // sequences are per id
    if (Status st = saveSnapshot(); !st.ok()) return st;
    return saveIdentity(randomDeviceId());
}

// The snapshot is a cache of what this device knows it has journaled. If it
// is missing or damaged it is simply empty, and open() rebuilds it from the
// device's own journal.
void Device::loadSnapshot() {
    leaveOutApplied_ = 0;  // what this snapshot holds of the left-out names has not been dropped yet
    snap_ = Snapshot();
    snapshotLost_ = true;  // until a snapshot has been read to its end
    savedUnverifiedFiles_.clear();
    savedUnverifiedFolders_.clear();
    Bytes raw;
    if (!readWhole(state_ / "snapshot", raw)) return;
    Snapshot s;
    if (!decodeSnapshot(raw, s)) return;  // damaged: start from the journal
    snap_ = std::move(s);
    snapshotLost_ = false;
}

bool Device::decodeSnapshot(const Bytes &raw, Snapshot &out) {
    if (raw.size() < 8) return false;
    const bool v5 = std::memcmp(raw.data(), kSnapMagic, 8) == 0;
    const bool v4 = v5 || std::memcmp(raw.data(), kSnapMagic4, 8) == 0;
    const bool v3 = v4 || std::memcmp(raw.data(), kSnapMagic3, 8) == 0;
    if (!v3 && std::memcmp(raw.data(), kSnapMagic2, 8) != 0) return false;
    In in{raw, 8};
    Snapshot s;
    s.lastSequence = in.u64();
    s.lamport = in.u64();
    auto readEntries = [&](std::map<std::string, Entry> &into) {
    uint64_t files = in.u64();
    for (uint64_t i = 0; i < files && !in.bad; ++i) {
        std::string path = in.str();
        Entry e;
        e.mtimeMs = int64_t(in.u64());
        uint32_t flags = in.u32();
        e.executable = (flags & 1) != 0;
        e.conflictCopy = (flags & 2) != 0;
        e.unverified = (flags & 4) != 0;
        if (in.left() < 28) { in.bad = true; break; }
        std::memcpy(e.version.device.data(), &raw[in.at], 16);
        in.at += 16;
        e.version.sequence = in.u64();
        e.version.index = in.u32();
        e.recipe.size = in.u64();
        uint32_t n = in.u32();
        if (in.bad || n > in.left() / 36) { in.bad = true; break; }
        for (uint32_t k = 0; k < n; ++k) {
            RecipePiece p;
            if (in.left() < 32) { in.bad = true; break; }
            std::memcpy(p.fp.data(), &raw[in.at], 32);
            in.at += 32;
            p.length = in.u32();
            e.recipe.pieces.push_back(p);
        }
        if (v3 && !in.bad) {
            e.changeNs = int64_t(in.u64());
            e.inode = in.u64();
            e.recordedAtMs = int64_t(in.u64());
        }
        if (v4 && !in.bad) {
            // 0: not recorded (an older snapshot says nothing); 1: recorded, and the version follows (none if the put had no base)
            const uint32_t state = in.u32();
            if (state > 1 || in.left() < 28) { in.bad = true; break; }
            if (state == 1) {
                e.baseRecorded = true;
                std::memcpy(e.base.device.data(), &raw[in.at], 16);
                in.at += 16;
                e.base.sequence = in.u64();
                e.base.index = in.u32();
            } else {
                in.at += 28;  // written as zeros
            }
        }
        into.emplace(std::move(path), std::move(e));
    }
    };
    readEntries(s.files);
    uint64_t folders = in.bad ? 0 : in.u64();
    for (uint64_t i = 0; i < folders && !in.bad; ++i) s.folders.insert(in.str());
    uint64_t dirs = in.bad ? 0 : in.u64();
    for (uint64_t i = 0; i < dirs && !in.bad; ++i) s.dirs.insert(in.str());
    if (v5 && !in.bad) readEntries(s.parked);
    // Written only when some folder record is unverified, so a snapshot without any is the same bytes as before.
    if (v5 && !in.bad && in.left() > 0) {
        uint64_t unverified = in.u64();
        for (uint64_t i = 0; i < unverified && !in.bad; ++i) {
            std::string f = in.str();
            if (s.folders.count(f)) s.unverifiedFolders.insert(std::move(f));
        }
    }
    if (in.bad || in.left() != 0) return false;
    out = std::move(s);
    return true;
}

Status Device::saveSnapshot() {
    Bytes o;
    if (sweptEntries_.empty()) {
        o = encodeSnapshot(snap_, hooks.oldSnapshotFormat);
    } else {  // the sweep's entries stay in the saved snapshot until their Free batch is written (design 8: Free batch, snapshot, marker)
        Snapshot withSwept = snap_;
        for (const auto &kv : sweptEntries_) withSwept.files.emplace(kv.first, kv.second);
        o = encodeSnapshot(withSwept, hooks.oldSnapshotFormat);
    }
    if (Status st = writeSnapshotBytes(o); !st.ok()) return st;
    // An open doubt window learns that a snapshot stands now (the "?snap" line), written right after the snapshot.
    if (doubtOn_) (void)flushDoubt();
    return Status::good();
}

Bytes Device::encodeSnapshot(const Snapshot &snap, bool old) {
    Bytes o(old ? kSnapMagic3 : kSnapMagic, (old ? kSnapMagic3 : kSnapMagic) + 8);
    put64(o, snap.lastSequence);
    put64(o, snap.lamport);
    auto writeEntries = [&](const std::map<std::string, Entry> &from) {
    put64(o, from.size());
    for (const auto &kv : from) {
        const Entry &e = kv.second;
        putStr(o, kv.first);
        put64(o, uint64_t(e.mtimeMs));
        put32(o, (e.executable ? 1u : 0u) | (e.conflictCopy ? 2u : 0u) | (e.unverified ? 4u : 0u));
        o.insert(o.end(), e.version.device.begin(), e.version.device.end());
        put64(o, e.version.sequence);
        put32(o, e.version.index);
        put64(o, e.recipe.size);
        put32(o, uint32_t(e.recipe.pieces.size()));
        for (const RecipePiece &p : e.recipe.pieces) {
            o.insert(o.end(), p.fp.begin(), p.fp.end());
            put32(o, p.length);
        }
        put64(o, uint64_t(e.changeNs));
        put64(o, e.inode);
        put64(o, uint64_t(e.recordedAtMs));
        if (old) continue;
        put32(o, e.baseRecorded ? 1u : 0u);
        const VersionId zero;
        const VersionId &b = e.baseRecorded ? e.base : zero;
        o.insert(o.end(), b.device.begin(), b.device.end());
        put64(o, b.sequence);
        put32(o, b.index);
    }
    };
    writeEntries(snap.files);
    put64(o, snap.folders.size());
    for (const std::string &f : snap.folders) putStr(o, f);
    put64(o, snap.dirs.size());
    for (const std::string &f : snap.dirs) putStr(o, f);
    if (!old) writeEntries(snap.parked);
    if (!old && !snap.unverifiedFolders.empty()) {
        put64(o, snap.unverifiedFolders.size());
        for (const std::string &f : snap.unverifiedFolders) putStr(o, f);
    }
    return o;
}

Status Device::writeSnapshotBytes(const Bytes &o) const {
    const bool old = hooks.oldSnapshotFormat;
    const Status written = writeAtomic(state_ / "snapshot", o);
    if (written.ok()) {
        // The entries of the files a pull placed are in this snapshot: its record has done its work. (A group that has written
        // its record and not made its entries yet is not covered by a save in between.)
        if (!placing_.empty() && !placingOpen_) {
            placing_.clear();
            std::error_code pec;
            fs::remove(state_ / "placing", pec);
        }
        savedUnverifiedFiles_.clear();
        savedUnverifiedFolders_.clear();
        for (const auto &kv : snap_.files)
            if (kv.second.unverified) savedUnverifiedFiles_.insert(kv.first);
        if (!old) savedUnverifiedFolders_ = snap_.unverifiedFolders;
        if (hooks.snapshotSaved) hooks.snapshotSaved();
    }
    return written;
}

// ---- what a pull placed, written down before it renamed (see applyPlacing)

constexpr size_t kDoubtMax = 5000;  // names in the doubt file (Options::doubtMax: 0 is this); more than this and all of them stay in doubt
const char kPlaceMagic[8] = {'J', 'D', 'P', 'L', 'A', 'C', 0x01, '\n'};

Status Device::writePlacing() {
    Bytes o(kPlaceMagic, kPlaceMagic + 8);
    put64(o, placing_.size());
    for (const Placed &p : placing_) {
        putStr(o, p.path);
        o.insert(o.end(), p.version.device.begin(), p.version.device.end());
        put64(o, p.version.sequence);
        put32(o, p.version.index);
        put64(o, p.size);
        put64(o, uint64_t(p.mtimeMs));
        put64(o, p.inode);
        put32(o, p.executable ? 1u : 0u);
    }
    return writeAtomic(state_ / "placing", withChecksum(std::move(o)));
}

// What a pull did before it was stopped, as far as the snapshot does not say: a file it placed whose entry was not saved. The pull
// wrote each placement down (version, size, time, identity) before it renamed the file; a file on the disk that is exactly what was
// written down is the file the pull placed, so its entry is made from that, and nothing is guessed from dates. The entry is
// unverified and never trusted: the file is read once and stamped by the next scan. The record goes away only once a snapshot that
// holds the entries has been saved.
Status Device::applyPlacing() {
    std::error_code ec;
    if (fileFacts(state_ / "placing").kind == FileFacts::Missing) return Status::good();
    Bytes raw;
    bool changed = false;
    // A record that cannot be read says nothing about what the pull placed: every path is in doubt (written before the
    // record goes away).
    if (!readWhole(state_ / "placing", raw) || !checksumOk(raw) || std::memcmp(raw.data(), kPlaceMagic, 8) != 0) {
        if (Status st = setDoubtAll(); !st.ok()) return st;
        fs::remove(state_ / "placing", ec);
        return Status::good();
    }
    std::set<std::string> uncovered;  // paths of the record that no entry could be made for: the file may be the pulled one
    bool torn = false;
    {
        In in{raw, 8};
        const uint64_t n = in.u64();
        for (uint64_t i = 0; i < n && !in.bad; ++i) {
            Placed p;
            p.path = in.str();
            if (in.bad || in.left() < 28 + 8 * 3 + 4) { in.bad = true; break; }
            std::memcpy(p.version.device.data(), &raw[in.at], 16);
            in.at += 16;
            p.version.sequence = in.u64();
            p.version.index = in.u32();
            p.size = in.u64();
            p.mtimeMs = int64_t(in.u64());
            p.inode = in.u64();
            p.executable = in.u32() != 0;
            if (in.bad) break;
            auto have = snap_.files.find(p.path);
            if (have != snap_.files.end() && have->second.version == p.version) continue;  // the snapshot already says it
            const FileFacts f = fileFacts(folder_ / fs::u8path(p.path));
            if (f.kind != FileFacts::File || f.size != p.size || f.mtimeMs != p.mtimeMs) { uncovered.insert(p.path); continue; }
            if (p.inode != 0 && f.inode != 0 && f.inode != p.inode) { uncovered.insert(p.path); continue; }
            if (hasExecutableFlag() && f.executable != p.executable) { uncovered.insert(p.path); continue; }
            VersionRef vr;
            if (!drive_->findVersion(p.version, vr) || vr.kind != Change::Put || vr.change().recipe.size != p.size) { uncovered.insert(p.path); continue; }
            Entry e;
            e.mtimeMs = f.mtimeMs;
            e.executable = hasExecutableFlag() ? f.executable : vr.change().executable;
            e.version = p.version;
            e.recipe = vr.change().recipe;
            const State &st = currentState();
            auto fe = st.files.find(p.path);
            e.conflictCopy = fe != st.files.end() && fe->second.version == p.version && fe->second.conflictCopy;
            e.recordedAtMs = 0;   // never trusted: the file is read again and compared
            e.unverified = true;  // made from a record, not from a look: a deletion before the next look is not a person's
            snap_.files[p.path] = std::move(e);
            changed = true;
        }
        torn = in.bad;
    }
    // A path whose entry could not be made may still hold the pulled file (the entry is old or missing): it is in doubt, and the
    // marker is written before the record goes away. A record read only in part says that of every path.
    if (torn) {
        if (Status st = setDoubtAll(); !st.ok()) return st;
    } else if (!uncovered.empty() && !(doubtOn_ && doubtAll_)) {
        doubtOn_ = true;
        for (const std::string &u : uncovered) {
            doubtDone_.erase(u);
            if (u.find('\n') != std::string::npos || doubtSet_.size() >= doubtLimit()) { doubtAll_ = true; break; }
            doubtSet_.insert(u);
        }
        if (doubtAll_) { doubtSet_.clear(); doubtDone_.clear(); }
        if (Status st = flushDoubt(); !st.ok()) return st;
    }
    if (!changed) {  // nothing to cover (no file matched)
        fs::remove(state_ / "placing", ec);
        return Status::good();
    }
    dirty_ = true;
    placing_.clear();
    if (saveSnapshot().ok()) {  // (the save takes the record away)
        dirty_ = false;
        fs::remove(state_ / "placing", ec);
    }
    return Status::good();
}

// ---- the doubt marker (state/doubt)
//
// When nothing says what the files on the disk are (no snapshot, a retired identity, a record of a pull that cannot be read), what
// the entries say is no evidence that a person wrote the bytes that are there. The marker names the paths in that state: all of
// them, or a list of files and folders (folders end in '/'). It is written before anything is decided from the entries, kept
// until a walk of the folder that ends has decided each path (what the walk could not look at stays), and rewritten only when
// its text changes. A path this program has itself put or pulled since (`doubtDone_`) is no longer in doubt.

const char kDoubtHead[] = "JDDOUBT 1\n";
const char kDoubtUnreadable[] = "\x01unreadable";

void Device::loadDoubt() {
    doubtOn_ = doubtAll_ = false;
    doubtSet_.clear();
    doubtDone_.clear();
    doubtOnDisk_.clear();
    doubtSnapSeen_ = false;
    unsureSinceMs_ = 0;
    unsureWalks_ = 0;
    const fs::path file = state_ / "doubt";
    if (fileFacts(file).kind == FileFacts::Missing) return;
    doubtOn_ = true;
    Bytes raw;
    if (!readWhole(file, raw)) {  // cannot be read: all of it
        doubtAll_ = true;
        doubtOnDisk_ = kDoubtUnreadable;
        return;
    }
    const std::string text(raw.begin(), raw.end());
    doubtOnDisk_ = text;
    doubtAll_ = true;  // until it is read to its end
    const size_t headLen = sizeof(kDoubtHead) - 1;
    if (text.compare(0, headLen, kDoubtHead) != 0) return;
    size_t at = headLen;
    bool all = false, set = false, ended = false, seenSnap = false;
    std::set<std::string> in, done;
    int64_t sureSince = 0;
    uint64_t sureWalks = 0;
    while (at < text.size() && !ended) {
        const size_t nl = text.find('\n', at);
        if (nl == std::string::npos) return;  // torn
        const std::string line = text.substr(at, nl - at);
        at = nl + 1;
        if (line == "end") ended = true;
        else if (line == "all") all = true;
        else if (line == "set") set = true;
        else if (line == "?snap") seenSnap = true;
        else if (!line.empty() && line[0] == '+') in.insert(line.substr(1));
        else if (!line.empty() && line[0] == '-') done.insert(line.substr(1));
        else if (line.compare(0, 6, "?sure ") == 0) {  // since when (ms), and over how many walks, files were held for want of an answer
            long long since = 0;
            unsigned long long walks = 0;
            if (std::sscanf(line.c_str() + 6, "%lld %llu", &since, &walks) != 2 || since < 0) return;
            sureSince = since;
            sureWalks = walks;
        } else return;  // not a line of this file
    }
    if (!ended || at != text.size() || all == set) return;
    doubtAll_ = all;
    if (set) doubtSet_ = std::move(in);
    doubtDone_ = std::move(done);
    doubtSnapSeen_ = seenSnap;
    unsureSinceMs_ = sureSince;
    unsureWalks_ = sureWalks;
}

// Writes the file if what it should say differs from what it says (nothing is written for a marker that did not change).
Status Device::flushDoubt() {
    std::string text;
    if (doubtOn_) {
        text = kDoubtHead;
        text += doubtAll_ ? "all\n" : "set\n";
        if (!doubtAll_)
            for (const std::string &p : doubtSet_) text += "+" + p + "\n";
        for (const std::string &p : doubtDone_) text += "-" + p + "\n";
        // The done-list belongs to the snapshot that stood while it was written: when a snapshot stands, the file says so, and a later
        // start that finds none knows that the snapshot was lost again after this window opened (see open()).
        if (fileFacts(state_ / "snapshot").kind == FileFacts::File) text += "?snap\n";
        if (unsureWalks_ != 0) text += "?sure " + std::to_string((long long)unsureSinceMs_) + " " + std::to_string((unsigned long long)unsureWalks_) + "\n";
        text += "end\n";
    }
    if (text == doubtOnDisk_) return Status::good();
    const fs::path file = state_ / "doubt";
    if (!doubtOn_) {
        std::error_code ec;
        fs::remove(file, ec);
        syncFolder(state_);
        if (fileFacts(file).kind != FileFacts::Missing) return io("cannot remove " + file.string());
        doubtOnDisk_.clear();
        return Status::good();
    }
    if (Status st = writeAtomic(file, Bytes(text.begin(), text.end())); !st.ok()) return st;
    doubtOnDisk_ = text;
    return Status::good();
}

// Every path is in doubt, whatever was said before (the paths this program put or pulled are in doubt again too).
Status Device::setDoubtAll() {
    doubtOn_ = doubtAll_ = true;
    doubtSet_.clear();
    doubtDone_.clear();
    return flushDoubt();
}

bool Device::doubtful(const std::string &path) const {
    if (!doubtOn_ || doubtDone_.count(path)) return false;
    if (doubtAll_ || doubtSet_.count(path)) return true;
    for (size_t at = path.find('/'); at != std::string::npos; at = path.find('/', at + 1))
        if (doubtSet_.count(path.substr(0, at + 1))) return true;
    return false;
}

bool Device::personActed(const std::string &path) {
    if (!doubtOn_ || !doubtful(path)) return true;
    doubtSettled(path);
    if (doubtful(path)) return false;  // a name the file cannot hold, or past its limit
    return flushDoubt().ok();
}

// This program has itself put, pulled, or been told by a person to bring back `path`: it is no longer in doubt. (Written with
// the next flush; a name the file cannot hold, or past its limit, stays in doubt after a stop, never the other way.)
void Device::doubtSettled(const std::string &path) {
    if (!doubtOn_ || path.find('\n') != std::string::npos || doubtDone_.size() >= doubtLimit()) return;
    doubtDone_.insert(path);
}

// Files held for want of an answer (see publish(): M2): when a walk ends, the count of walks and the day the hold began are kept in the
// doubt file. After 3 walks and 24 hours, whichever is later, the person is told ("Some files are not backed up yet"); the hold itself
// goes on (nothing is put or removed on a guess) until the drive answers.
void Device::finishUnsureReport(const std::set<std::string> &unsure) {
    constexpr int64_t kReportAfterMs = 24ll * 3600 * 1000;
    constexpr uint64_t kReportAfterWalks = 3;
    if (unsure.empty()) {
        unsureWalks_ = 0;
        unsureSinceMs_ = 0;
    } else {
        if (unsureWalks_ == 0) unsureSinceMs_ = clockMs();
        ++unsureWalks_;
    }
    const bool tell = !unsure.empty() && unsureWalks_ >= kReportAfterWalks && clockMs() - unsureSinceMs_ >= kReportAfterMs;
    std::set<std::string> now;
    if (tell) now = unsure;
    if (now == unsureReported_) return;
    unsureReported_ = std::move(now);
    if (observer.notBackedUp) observer.notBackedUp(std::vector<std::string>(unsureReported_.begin(), unsureReported_.end()), unsureReported_.empty() ? std::string() : notBackedUpReason());
}

// The files that wait for the person's choice are those this walk found; the choice "keep as copies" lasts until the copy is made (or the
// file is gone or changed). What changed is told to the app.
void Device::finishChoiceReport(std::set<std::string> awaiting, std::map<std::string, AwaitInfo> info, const std::set<std::string> &stillPending) {
    for (auto it = keepChosen_.begin(); it != keepChosen_.end();)
        it = stillPending.count(*it) ? std::next(it) : keepChosen_.erase(it);
    awaiting_ = std::move(awaiting);
    awaitInfo_ = std::move(info);
    if (awaiting_ == awaitReported_) return;
    awaitReported_ = awaiting_;
    if (observer.awaitingChoice) observer.awaitingChoice(std::vector<std::string>(awaiting_.begin(), awaiting_.end()));
}

// "Delete Here": the file goes to the system's Trash (never deleted for good), when it is still the bytes that were found.
Device::ChoiceResult Device::deleteHere(const std::vector<std::string> &paths) {
    ChoiceResult out;
    bool changed = false;
    for (const std::string &path : paths) {
        // A stop (quit, another drive) ends the batch between files: each file below is looked at and moved whole or not at all; the
        // rest are neither done nor failed, so they still wait and are offered again.
        if (pause_.load()) break;
        auto at = awaiting_.find(path);
        if (at == awaiting_.end()) {  // answered already, or never found: the person is told, not left to guess
            out.failed.push_back({path, "Nothing is waiting for an answer about this file any more, so nothing was done."});
            continue;
        }
        const fs::path disk = folder_ / fs::u8path(path);
        const AwaitInfo info = awaitInfo_[path];
        const FileFacts now = fileFacts(disk);
        if (now.kind == FileFacts::Missing) {  // gone already: nothing to ask any more
            out.done.push_back(path);
            awaiting_.erase(at);
            awaitInfo_.erase(path);
            doubtSettled(path);
            changed = true;
            continue;
        }
        bool same = now.kind == FileFacts::File && now.size == info.size && now.mtimeMs == info.mtimeMs;
        if (same) {
            Result<Recipe> cut = cutRecipe(disk, crypto());
            same = cut.ok() && sameRecipe(cut.value, info.recipe);
        }
        if (!same) {  // the person changed it since: it is theirs again, decided by the next walk
            out.failed.push_back({path, "The file changed since this was found, so it was left as it is."});
            awaiting_.erase(at);
            awaitInfo_.erase(path);
            changed = true;
            continue;
        }
        if (hooks.afterDeleteHereCheck) hooks.afterDeleteHereCheck(path);
        // The look just before the move: the person may have saved the file while it was being read (a big file takes seconds). Size, time,
        // identity and the bytes' fingerprint must all be what was just found; the new bytes are the person's, never moved.
        {
            const FileFacts last = fileFacts(disk);
            bool unchanged = last.kind == FileFacts::File && last.size == now.size && last.mtimeMs == now.mtimeMs &&
                             last.inode == now.inode && last.changeNs == now.changeNs;
            if (unchanged) {
                Result<Recipe> again = cutRecipe(disk, crypto());
                unchanged = again.ok() && sameRecipe(again.value, info.recipe);
            }
            if (!unchanged) {
                out.failed.push_back({path, "The file changed since this was found, so it was left as it is."});
                awaiting_.erase(at);
                awaitInfo_.erase(path);
                changed = true;
                continue;
            }
        }
        if (!trashFunction) {
            out.failed.push_back({path, "This computer cannot move files to the Trash, so the file was left as it is."});
            continue;
        }
        if (!trashFunction(disk) || fileFacts(disk).kind != FileFacts::Missing) {
            out.failed.push_back({path, "The file could not be moved to the Trash, so it was left as it is."});
            continue;
        }
        out.done.push_back(path);
        awaiting_.erase(at);
        awaitInfo_.erase(path);
        doubtSettled(path);  // (a file the person puts there again is the person's)
        changed = true;
    }
    if (changed) {
        if (doubtOn_) (void)flushDoubt();
        awaitReported_ = awaiting_;
        if (observer.awaitingChoice) observer.awaitingChoice(std::vector<std::string>(awaiting_.begin(), awaiting_.end()));
    }
    return out;
}

// M4: is every piece of `recipe` in a pack that is in the bucket now (asked, once per pack) and that a batch names? A pack this computer
// wrote that no batch announces yet is its own copy of the bytes, not the drive's: it does not count. 1 yes, 0 no, -1 the bucket could not say.
int Device::packThere(const std::string &packKey, PackAsk &ask) {
    if (gcSeen_) {
        const int64_t now = monoNowMs();
        if (!ask.started || now - ask.since >= std::chrono::duration_cast<std::chrono::milliseconds>(kPackAskMaxAge).count()) {
            ask.started = true;
            ask.since = now;
            ask.there.clear();
            ask.guard.reset();
        }
    }
    auto it = ask.there.find(packKey);
    if (it != ask.there.end()) return it->second;
    int answer;
    if (gcSeen_) {
        if (!ask.guard) ask.guard = std::make_shared<GcGuard>(countedStore(), crypto());
        Result<GcGuard::PackState> b = ask.guard->packState(packKey);
        answer = !b.ok() ? -1 : b.value == GcGuard::PackState::Free ? 1 : b.value == GcGuard::PackState::Held ? 2 : 0;
    } else {
        Result<bool> e = countedStore().exists(packKey);
        answer = e.ok() ? (e.value ? 1 : 0) : -1;
    }
    ask.there.emplace(packKey, answer);
    return answer;
}

int Device::piecesInAnnouncedPacks(const Recipe &recipe, PackAsk &there) {
    std::set<Fingerprint> seen;
    bool unknown = false;
    for (const RecipePiece &p : recipe.pieces) {
        if (!seen.insert(p.fp).second) continue;
        bool good = false, couldNot = false;
        for (const PieceLocation &loc : index_.locations(p.fp)) {
            if (index_.isBad(p.fp, loc.packKey)) continue;
            Fingerprint name;
            if (packNameOfKey(loc.packKey, name) && std::find(unannounced_.begin(), unannounced_.end(), name) != unannounced_.end()) continue;
            const int here = packThere(loc.packKey, there);
            if (here == 1) { good = true; break; }
            if (here < 0) couldNot = true;
        }
        if (good) continue;
        if (!couldNot) return 0;
        unknown = true;
    }
    return unknown ? -1 : 1;
}

// The pieces of `recipe` that this computer's index places only in packs that are not in the bucket are marked bad, so that the next walk
// stores them again (a kept copy must never be journaled with a recipe whose pieces are nowhere). False if the bucket could not say for
// some pack: nothing is known, and nothing was marked for it.
bool Device::forgetMissingPacks(const Recipe &recipe) {
    bool told = true;
    std::set<Fingerprint> seen;
    PackAsk there;
    for (const RecipePiece &p : recipe.pieces) {
        if (!seen.insert(p.fp).second) continue;
        for (const PieceLocation &loc : index_.locations(p.fp)) {
            if (index_.isBad(p.fp, loc.packKey)) continue;
            const int here = packThere(loc.packKey, there);
            if (here < 0) told = false;
            else if (here == 0) index_.markBad(p.fp, loc.packKey);
        }
    }
    if (index_.badChanged()) saveBadList();
    return told;
}

// "Keep as Copies": the next publish() makes the copies, by the rule that already makes a kept copy of a file the drive has not seen.
// A file whose pieces the index places in packs that are gone is made ready to be stored again; if the bucket cannot say, it is not taken.
size_t Device::keepAsCopies(const std::vector<std::string> &paths) {
    size_t taken = 0;
    for (const std::string &path : paths) {
        auto at = awaiting_.find(path);
        if (at == awaiting_.end()) continue;
        if (!forgetMissingPacks(awaitInfo_[path].recipe)) continue;
        keepChosen_.insert(path);
        awaiting_.erase(at);
        awaitInfo_.erase(path);
        ++taken;
    }
    if (taken != 0) {
        awaitReported_ = awaiting_;
        if (observer.awaitingChoice) observer.awaitingChoice(std::vector<std::string>(awaiting_.begin(), awaiting_.end()));
    }
    return taken;
}

std::string Device::notBackedUpReason() {
    return "The drive could not be asked whether the old copies of these files are still there, so nothing has been uploaded for them yet. They are unchanged on this computer, and it keeps trying.";
}

Device::NotBackedUp Device::notBackedUpNow() const {
    NotBackedUp n;
    n.paths.assign(unsureReported_.begin(), unsureReported_.end());
    if (!n.paths.empty()) n.reason = notBackedUpReason();
    return n;
}

// ---- the packs written and not announced yet

void Device::loadUnannounced() {
    unannounced_.clear();
    Bytes raw;
    if (!readWhole(state_ / "unannounced", raw)) return;
    if (!checksumOk(raw) || std::memcmp(raw.data(), kUnannMagic, 8) != 0) return;  // lost: the fallback list finds them
    In in{raw, 8};
    const uint64_t n = in.u64();
    if (in.bad || n > (raw.size() - 8 - 8 - 32) / 32) return;
    for (uint64_t i = 0; i < n; ++i) {
        Fingerprint name;
        std::memcpy(name.data(), &raw[in.at], 32);
        in.at += 32;
        unannounced_.push_back(name);
    }
}

Status Device::saveUnannounced() {
    Bytes o(kUnannMagic, kUnannMagic + 8);
    put64(o, unannounced_.size());
    for (const Fingerprint &n : unannounced_) o.insert(o.end(), n.begin(), n.end());
    std::error_code ec;
    fs::create_directories(state_, ec);
    unannouncedDirty_ = false;
    return writeAtomic(state_ / "unannounced", withChecksum(std::move(o)));
}

// ---- the cleanup guard (gcguard.h; design 2 "the writer's half", amendments R6)

// state/gc-pending: a flag (a policy shorter than Forever has been seen), then the packs a put reused pieces from. Written only when
// the flag is set, so a drive without a retention policy gets no file.
void Device::loadGcPending() {
    gcPending_.clear();
    gcSeen_ = false;
    std::error_code ec;
    if (!fs::exists(state_ / "gc-pending", ec)) return;
    // A file that is there and cannot be trusted may have held the flag and packs: it counts as seen, so the next walk guards every
    // pack it reuses (the pieces of a walk that was cut short are reused again by the next one, and so recorded again).
    auto damaged = [&] {
        gcPending_.clear();
        gcSeen_ = true;
    };
    Bytes raw;
    constexpr size_t kHead = 8 + 8 + 8, kSum = 32;
    if (!readWhole(state_ / "gc-pending", raw) || raw.size() < kHead + kSum || !checksumOk(raw) ||
        std::memcmp(raw.data(), kGcPendMagic, 8) != 0)
        return damaged();
    In in{raw, 8};
    const uint64_t seen = in.u64();
    const uint64_t n = in.u64();
    if (in.bad || n > (raw.size() - kHead - kSum) / 32 || raw.size() != kHead + n * 32 + kSum) return damaged();
    gcSeen_ = seen != 0;
    for (uint64_t i = 0; i < n; ++i) {
        Fingerprint name;
        std::memcpy(name.data(), &raw[in.at], 32);
        in.at += 32;
        gcPending_.insert(packKeyOfName(name));
    }
    // The pieces the after-check must keep: a missing or damaged record with a pack pending counts every piece of that pack as needed.
    gcNeeded_.clear();
    gcNeededAll_ = false;
    if (gcPending_.empty()) return;
    Bytes nraw;
    constexpr size_t kNHead = 8 + 8 + 8;
    bool ok = readWhole(state_ / "gc-needed", nraw) && nraw.size() >= kNHead + kSum && checksumOk(nraw) &&
              std::memcmp(nraw.data(), kGcNeedMagic, 8) == 0;
    if (ok) {
        In nin{nraw, 8};
        const uint64_t flags = nin.u64();
        const uint64_t cnt = nin.u64();
        ok = !nin.bad && cnt <= (nraw.size() - kNHead - kSum) / 32 && nraw.size() == kNHead + cnt * 32 + kSum;
        for (uint64_t i = 0; ok && i < cnt; ++i) {
            Fingerprint f;
            std::memcpy(f.data(), &nraw[nin.at], 32);
            nin.at += 32;
            gcNeeded_.insert(f);
        }
        if (ok && (flags & 1) != 0) gcNeededAll_ = true;   // the marker: every piece counts until nothing is pending
    }
    if (!ok) {
        gcNeeded_.clear();
        gcNeededAll_ = true;
        gcNeededDirty_ = true;   // the marker is written at the next walk, so a later reuse cannot leave a partial record behind
    }
}

Status Device::saveGcNeeded() {
    Bytes o(kGcNeedMagic, kGcNeedMagic + 8);
    put64(o, gcNeededAll_ ? 1 : 0);   // (while the marker stands the record is never a partial set)
    put64(o, gcNeeded_.size());
    for (const Fingerprint &f : gcNeeded_) o.insert(o.end(), f.begin(), f.end());
    std::error_code ec;
    fs::create_directories(state_, ec);
    Status st = writeAtomic(state_ / "gc-needed", withChecksum(std::move(o)));
    gcNeededDirty_ = !st.ok();
    return st;
}

// Nothing is pending any more: the record of what was needed goes with it.
void Device::dropGcNeededIfIdle() {
    if (!gcPending_.empty()) return;
    const bool had = !gcNeeded_.empty() || gcNeededAll_;
    gcNeeded_.clear();
    gcNeededAll_ = false;
    gcNeededDirty_ = false;
    std::error_code ec;
    if (had || fs::exists(state_ / "gc-needed", ec)) fs::remove(state_ / "gc-needed", ec);
}

// The pieces of the current heads this computer published, under its own id or one it gave up.
std::set<Fingerprint> Device::neededFromHeads() const {
    std::set<Fingerprint> out;
    const std::set<std::string> retired = retiredIds();
    for (const auto &kv : snap_.files) {
        if (kv.second.conflictCopy || (kv.second.version.device != id_ && retired.count(toHex(kv.second.version.device)) == 0)) continue;
        for (const RecipePiece &p : kv.second.recipe.pieces) out.insert(p.fp);
    }
    return out;
}

Status Device::saveGcPending() {
    Bytes o(kGcPendMagic, kGcPendMagic + 8);
    put64(o, gcSeen_ ? 1 : 0);
    put64(o, gcPending_.size());
    for (const std::string &k : gcPending_) {
        Fingerprint name;
        if (!packNameOfKey(k, name)) name = Fingerprint{};
        o.insert(o.end(), name.begin(), name.end());
    }
    std::error_code ec;
    fs::create_directories(state_, ec);
    Status st = writeAtomic(state_ / "gc-pending", withChecksum(std::move(o)));
    gcPendingDirty_ = !st.ok();
    return st;
}

void Device::noteRetention(const RetentionState &s) {
    if (gcSeen_ || (s.chosenDays == kForeverDays && s.effectiveDays == kForeverDays)) return;
    gcSeen_ = true;
    (void)saveGcPending();
}

// The guard turns on for any policy of the drive shorter than Forever, or one that cannot be read (it may be short). No service time is
// needed: a policy that is not yet in force turns the guard on early, which costs a few lists and loses nothing.
Status Device::seePolicy() {
    auto set = readPolicies(*store_, crypto());
    if (!set.ok()) return set.status;
    policyEntries_ = set.value.entries;
    policyUnreadable_ = set.value.unreadable;
    policyKnown_ = true;
    bool shorter = set.value.unreadable > 0;
    for (const PolicyEntry &e : set.value.entries) shorter = shorter || e.days != kForeverDays;
    if (shorter && !gcSeen_) {
        gcSeen_ = true;
        (void)saveGcPending();
    }
    policyReadAwakeMs_ = monoNowMs();
    return Status::good();
}

// Before a walk puts anything: a drive this computer has not seen a policy on is looked at again when the last read is more than
// kPolicyRefreshAwakeMs old on the suspend-inclusive clock (a laptop that slept for days), so no put reuses a piece unguarded. When
// the read fails the walk does not go on (nothing is written; the next try reads again): reusing without a look could use a pack a
// cleaner removed. A guard already on (gcSeen_) needs no read, and a fresh read costs nothing.
Status Device::ensurePolicyFresh() {
    if (gcSeen_ || policyReadAwakeMs_ < 0) return Status::good();
    if (monoNowMs() - policyReadAwakeMs_ <= kPolicyRefreshAwakeMs) return Status::good();
    return seePolicy();
}

Status Device::refreshPolicy(int64_t nowMs, int64_t maxAgeMs) {
    if (!opened_ || !drive_) return Status::good();
    if (policyReadMs_ < 0) {
        policyReadMs_ = nowMs;
        return Status::good();
    }
    if (nowMs - policyReadMs_ <= maxAgeMs) return Status::good();
    // Stamped before the read: a failure is tried again in the next cycle only after the same wait would not do; one minute here.
    Status st = seePolicy();
    policyReadMs_ = st.ok() ? nowMs : nowMs - maxAgeMs + 60 * 1000;
    return st;
}

// The before-check. Pieces a put found in the index are reused: their packs are recorded (durably, before any batch names the pieces),
// and then each is asked of gcBlocked(). A pack that is blocked has all its pieces marked bad, so the next walk stores them again and the
// batch that announces the new pack is the one that goes out; this walk writes nothing (`hit`). A pack this computer wrote that no batch
// announces yet is its own copy and is never recorded. Without a policy seen, nothing here makes a request.
Status Device::guardReused(FileStore &fstore, bool journals, bool &hit) {
    hit = false;
    const std::vector<Fingerprint> reused = fstore.takeReused();
    if (!gcSeen_ || !journals) return Status::good();
    bool added = false, neededAdded = false;
    std::set<std::string> thisWalk;
    for (const Fingerprint &fp : reused) {
        bool mine = false;
        std::vector<std::string> keys;
        for (const PieceLocation &loc : index_.locations(fp)) {
            if (index_.isBad(fp, loc.packKey)) continue;
            Fingerprint name;
            if (!packNameOfKey(loc.packKey, name)) continue;
            if (std::find(unannounced_.begin(), unannounced_.end(), name) != unannounced_.end()) mine = true;
            else keys.push_back(loc.packKey);
        }
        if (mine) continue;
        for (const std::string &k : keys) {
            added = gcPending_.insert(k).second || added;
            thisWalk.insert(k);
        }
        if (!keys.empty()) neededAdded = gcNeeded_.insert(fp).second || neededAdded;
    }
    // A save that failed earlier is made again now, before any batch, even when nothing here is new.
    gcNeededDirty_ = gcNeededDirty_ || neededAdded;
    gcPendingDirty_ = gcPendingDirty_ || added;
    if (gcNeededDirty_)   // (before the pack is written down: a pack pending always has its record)
        if (Status s = saveGcNeeded(); !s.ok()) return s;
    if (gcPendingDirty_)
        if (Status s = saveGcPending(); !s.ok()) return s;
    return runGcGuard(hit, &thisWalk);
}

// While the guard is on, a new pack never takes a name a cleaner has taken (an intent names it, or it is in trash/): pads and names again.
void Device::guardNames(FileStore &fstore) {
    if (!gcSeen_) return;
    auto guard = std::make_shared<GcGuard>(*store_, crypto());
    fstore.setNameBlocked([guard](const std::string &key) { return guard->nameBlocked(key); });
}

// A held pending pack has its pieces marked bad; `hit` is true when one of `only` (the packs this walk reuses from; null: any) is held.
Status Device::runGcGuard(bool &hit, const std::set<std::string> *only) {
    hit = false;
    if (!gcSeen_ || gcPending_.empty()) return Status::good();
    GcGuard guard(*store_, crypto());
    std::vector<std::string> blocked;
    for (const std::string &k : gcPending_) {
        Result<bool> b = guard.gcBlocked(k);
        if (!b.ok()) return b.status;
        if (b.value) blocked.push_back(k);
    }
    if (blocked.empty()) return Status::good();
    for (const std::string &k : blocked) {   // (the pack stays pending: the after-check heals what an earlier batch named from it)
        for (const Fingerprint &fp : index_.piecesInPack(k)) index_.markBad(fp, k);
        hit = hit || !only || only->count(k) != 0;
    }
    if (index_.badChanged()) saveBadList();
    return Status::good();
}

int64_t Device::monoNowMs() const {
    if (hooks.monotonicMs) return hooks.monotonicMs();
    return awakeAndAsleepMs();   // through suspend: a sleep between the before-check and the append is time that passed
}

// The gap rule (R6): more than 10 minutes of service time between two looks (a computer that slept, or a very slow upload) redoes the
// before-check: `trips` is true when a pending pack is held now. The service's time is a real request, so it is asked only when more than
// 60 s of this computer's own monotonic time have passed since the last answer; a failed ask redoes the before-check once and waits the
// same 60 s (never a gc/ list per chunk). Nothing is marked here.
Status Device::gapCheck(GapState &gap, bool &trips) {
    trips = false;
    if (!gcSeen_ || gcPending_.empty()) return Status::good();
    const int64_t now = monoNowMs();
    if (gap.localMs >= 0 && now - gap.localMs <= kGapAskMs) return Status::good();
    const Result<int64_t> t = store_->serviceTime();
    const bool jumped = !t.ok() || gap.svc == kNoTime || t.value - gap.svc > kGapSeconds;
    gap.localMs = now;
    if (t.ok()) gap.svc = t.value;
    if (!jumped) return Status::good();
    GcGuard guard(*store_, crypto());
    for (const std::string &k : gcPending_) {
        Result<bool> b = guard.gcBlocked(k);
        if (!b.ok()) return b.status;
        if (b.value) { trips = true; return Status::good(); }
    }
    return Status::good();
}

// A batch that only announces this computer's unannounced packs (as flushSweepFree does with its free records).
Status Device::announceOwnPacks() {
    while (!unannounced_.empty()) {
        if (!ownVerified_) {
            bool same = true;
            if (Status s = verifyOwnJournal(same); !s.ok()) return s;
            if (!same) {
                ownDiverged_ = cacheSuspect_ = dropSnapshot_ = true;
                return io("this computer's journal differs from its local cache");
            }
        }
        joinRoster();
        const size_t announce = std::min(unannounced_.size(), kMaxAnnouncedPacks);
        auto w = writer_->append({}, clockMs(), std::vector<Fingerprint>(unannounced_.begin(), unannounced_.begin() + std::ptrdiff_t(announce)));
        if (!w.ok()) {
            if (w.status.code == Status::Exists) ownDiverged_ = cacheSuspect_ = true;
            return w.status;
        }
        forgetAnnounced(w.value);
        noteUnsaved(w.value);
        fold(snap_, w.value);
        dirty_ = true;
        addToDrive(w.value);
        readSeq_[id_] = std::max(readSeq_[id_], w.value.sequence);
        saveCache();
        if (unannouncedDirty_) saveUnannounced();
    }
    return Status::good();
}

// The after-check (R6), redone from the persisted gc-pending at open() and at the end of every publish. A pending pack is kept until it is
// verified free (no intent names it, it is not in trash/, and it is there), or it is held and every piece of it that the index knows
// stands in another pack that is announced: those pieces are read from the BUCKET (packs/ or trash/: the disk may have changed), checked
// against their fingerprints, stored in a new pack, and that pack is announced by a batch of its own right away. A piece whose bytes
// are nowhere keeps its pack pending and is an error (Corrupt) every time. It does not matter which batch named which piece.
Status Device::settleGcPending(PublishSummary *sum) {
    if (!gcSeen_ || gcPending_.empty()) return Status::good();
    GcGuard guard(*store_, crypto());
    std::set<std::string> held;
    bool changed = false;
    for (auto it = gcPending_.begin(); it != gcPending_.end();) {
        Result<bool> b = guard.gcBlocked(*it);
        if (!b.ok()) {
            if (changed) (void)saveGcPending();
            return b.status;
        }
        if (b.value) {
            held.insert(*it);
            ++it;
        } else {
            it = gcPending_.erase(it);
            changed = true;
        }
    }
    if (changed) (void)saveGcPending();
    dropGcNeededIfIdle();
    if (held.empty()) return Status::good();
    auto isUnannounced = [&](const std::string &packKey) {
        Fingerprint n;
        return packNameOfKey(packKey, n) && std::find(unannounced_.begin(), unannounced_.end(), n) != unannounced_.end();
    };
    std::map<std::string, std::vector<Fingerprint>> inPack;
    for (const std::string &k : held) {
        if (!index_.hasPack(k)) {
            Status s = index_.addPack(*store_, k, crypto());
            if (!s.ok() && s.code != Status::NotFound) return s;
        }
        inPack[k] = index_.piecesInPack(k);
        if (!inPack[k].empty()) continue;
        // The index does not know the pack and its packs/ copy cannot be read (a cleaner moved it): its index is read from trash/ before
        // the name is let go. If that cannot be read either (gone, or damaged) the pieces reused from it cannot be named, so they cannot be
        // healed here: it is said in the log, and what a file still names is found missing by the next walk.
        // Every copy a cleaner made is a copy of the same pack (each was verified before the pack was removed), but a copy can be a damaged
        // one (a store that copies in two steps): they are tried in key order, the first whose index reads is used, and a missing or damaged
        // one is passed over.
        Result<std::vector<std::string>> copies = trashCopiesOf(*store_, k);
        if (!copies.ok()) return copies.status;
        Status last = Status::error(Status::NotFound, "no copy was moved aside");
        bool got = false;
        for (const std::string &tk : copies.value) {
            Result<std::vector<PackEntry>> t = readPackIndex(*store_, tk, crypto());
            if (t.ok()) {
                index_.adoptPack(k, t.value);
                inPack[k] = index_.piecesInPack(k);
                got = true;
                break;
            }
            if (t.status.code != Status::NotFound && t.status.code != Status::Corrupt) return t.status;
            last = t.status;
        }
        if (!got)
            std::fprintf(stderr, "jeffdrive: WARNING after-check: the index of pack %s cannot be read from its own copy or the cleaner's (%s); pieces reused from it cannot be healed\n",
                         k.c_str(), last.message.c_str());
    }
    std::vector<std::pair<Fingerprint, Bytes>> healed;
    std::vector<Fingerprint> lost;
    std::set<Fingerprint> dead;   // not needed by this computer, and no copy can be read: said in the log, never a refusal
    std::set<Fingerprint> seen;
    bool needAnnounce = false;
    // What this computer needs from a held pack: the pieces its batches named since the pack was held (the record kept by guardReused),
    // and the pieces of the heads it published. With no record every piece counts.
    std::set<Fingerprint> needed;
    bool neededBuilt = false;
    auto isNeeded = [&](const Fingerprint &fp) {
        if (gcNeededAll_) return true;
        if (!neededBuilt) {
            needed = neededFromHeads();
            needed.insert(gcNeeded_.begin(), gcNeeded_.end());
            neededBuilt = true;
        }
        return needed.count(fp) != 0;
    };
    // The local file that holds a needed piece, if its bytes still hash to the piece's name (the third source, after packs/ and trash/).
    struct At { std::string path; uint64_t offset; uint32_t length; };
    std::map<Fingerprint, std::vector<At>> inFiles;
    bool filesBuilt = false;
    auto filesOf = [&](const Fingerprint &fp) -> const std::vector<At> & {
        if (!filesBuilt) {
            for (const auto &kv : snap_.files) {
                if (kv.second.conflictCopy || kv.second.unverified || sweepFree_.count(kv.first)) continue;   // (online-only and freed files have no bytes here)
                uint64_t off = 0;
                for (const RecipePiece &p : kv.second.recipe.pieces) {
                    inFiles[p.fp].push_back(At{kv.first, off, p.length});
                    off += p.length;
                }
            }
            filesBuilt = true;
        }
        static const std::vector<At> none;
        auto it = inFiles.find(fp);
        return it == inFiles.end() ? none : it->second;
    };
    auto fromDisk = [&](const Fingerprint &fp, Bytes &out) {
        for (const At &f : filesOf(fp)) {
            // Only an ordinary file that is here: a link, a placeholder, or a file that is not there is never read, and nothing is hydrated.
            const fs::path disk = folder_ / fs::u8path(f.path);
            const FileFacts facts = fileFacts(disk);
            if (facts.kind != FileFacts::File || facts.size < f.offset + f.length) continue;
            std::ifstream in(disk, std::ios::binary);
            if (!in) continue;
            in.seekg(std::streamoff(f.offset));
            Bytes buf(f.length);
            in.read(reinterpret_cast<char *>(buf.data()), std::streamsize(f.length));
            if (size_t(in.gcount()) != f.length || pieceFingerprint(crypto(), buf.data(), buf.size()) != fp) continue;
            out = std::move(buf);
            return true;
        }
        return false;
    };
    for (const auto &kv : inPack) {
        for (const Fingerprint &fp : kv.second) {
            if (!seen.insert(fp).second) continue;
            bool safe = false;
            std::vector<PieceLocation> where;
            for (const PieceLocation &loc : index_.locations(fp)) {
                if (held.count(loc.packKey)) {
                    where.push_back(loc);
                    continue;
                }
                if (index_.isBad(fp, loc.packKey)) continue;
                safe = true;
                needAnnounce = needAnnounce || isUnannounced(loc.packKey);
            }
            if (safe) continue;
            Bytes got;
            bool have = false;
            for (const PieceLocation &loc : where) {
                // packs/x first: a drive no cleaner has touched makes the requests it always made. Only when that fails (the pack was moved
                // aside, or its bytes are damaged) are the cleaner's per-attempt copies listed and tried.
                Result<Bytes> r = readPiece(*store_, loc, fp, crypto());
                if (r.ok()) { got = std::move(r.value); have = true; break; }
                if (r.status.code != Status::NotFound && r.status.code != Status::Corrupt) return r.status;   // (not known: nothing is decided)
                Result<std::vector<std::string>> copies = trashCopiesOf(*store_, loc.packKey);
                if (!copies.ok()) return copies.status;
                for (const std::string &key : copies.value) {
                    PieceLocation at = loc;
                    at.packKey = key;
                    r = readPiece(*store_, at, fp, crypto());
                    if (r.ok()) { got = std::move(r.value); have = true; break; }
                    if (r.status.code != Status::NotFound && r.status.code != Status::Corrupt) return r.status;
                }
                if (have) break;
            }
            if (!have && isNeeded(fp)) have = fromDisk(fp, got);
            if (have) {
                healed.emplace_back(fp, std::move(got));
            } else if (isNeeded(fp)) {
                lost.push_back(fp);
            } else {
                dead.insert(fp);
                if (sum) ++sum->piecesDamaged;
                std::fprintf(stderr, "jeffdrive: WARNING after-check: a piece of a pack a cleaner took cannot be read from the bucket; nothing here needs it (%s)\n",
                             toHex(fp).c_str());
            }
        }
    }
    for (const auto &kv : inPack)   // a held pack is never reused from again
        for (const Fingerprint &fp : kv.second) index_.markBad(fp, kv.first);
    if (index_.badChanged()) saveBadList();
    if (!healed.empty()) {
        FileStore fstore(*store_, index_, options_.packTarget, crypto(), cuttingPool());
        guardNames(fstore);
        for (const auto &h : healed)
            if (!fstore.storeVerified(h.first, h.second)) return io("a piece read for the after-check does not hash to its name");
        if (Status s = fstore.flush(); !s.ok()) return s;
        if (sum) sum->piecesHealed += healed.size();
        needAnnounce = true;
    }
    if (needAnnounce && !unannounced_.empty()) {
        if (hooks.stopAfterHeal && hooks.stopAfterHeal()) {
            killed_ = true;
            return io("stopped after the heal (test)");
        }
        if (Status s = announceOwnPacks(); !s.ok()) return s;   // (gc-pending stays until this is on the bucket)
    }
    for (const auto &kv : inPack) {
        bool done = true;
        for (const Fingerprint &fp : kv.second) {
            bool safe = dead.count(fp) != 0;   // (a dead piece nobody reads again does not keep the pack pending)
            for (const PieceLocation &loc : index_.locations(fp))
                safe = safe || (!held.count(loc.packKey) && !index_.isBad(fp, loc.packKey) && !isUnannounced(loc.packKey));
            done = done && safe;
        }
        if (done && gcPending_.erase(kv.first)) changed = true;
    }
    if (changed) (void)saveGcPending();
    if (!gcPending_.empty() && !gcNeededAll_) {   // the record keeps only pieces of a pack that is still pending
        std::set<Fingerprint> keep;
        bool known = true;
        for (const std::string &k : gcPending_) {
            auto it = inPack.find(k);
            if (it == inPack.end() || it->second.empty()) { known = false; break; }   // (a pack whose pieces are not known keeps everything)
            keep.insert(it->second.begin(), it->second.end());
        }
        if (known) {
            const size_t before = gcNeeded_.size();
            for (auto it = gcNeeded_.begin(); it != gcNeeded_.end();) it = keep.count(*it) ? std::next(it) : gcNeeded_.erase(it);
            if (gcNeeded_.size() != before) (void)saveGcNeeded();
        }
    }
    dropGcNeededIfIdle();
    if (!lost.empty()) {
        if (sum) sum->piecesUnhealed += lost.size();
        std::string files;
        std::set<std::string> named;
        for (const Fingerprint &fp : lost)
            for (const auto &f : filesOf(fp))
                if (named.insert(f.path).second && named.size() <= 3) files += (files.empty() ? "" : ", ") + std::string("\"") + f.path + "\"";
        const std::string why = std::to_string(lost.size()) + " pieces named by batches of this computer are in a pack a cleaner took, and no copy of them can be read from the bucket" +
                                (files.empty() ? std::string() : "; the file " + files + " changed on this computer or is gone, so it cannot be mended from the disk");
        // (a needed piece that no file here holds any more was named by an older version of a file)
        std::fprintf(stderr, "jeffdrive: ERROR after-check: %s\n", why.c_str());
        return Status::error(Status::Corrupt, why);
    }
    return Status::good();
}

// open(): each own unannounced pack is asked for (never announced without that): one that is gone drops its name and its pieces are
// marked bad, so the next walk stores them again; one the index has not read yet is read now, so nothing is stored twice.
Status Device::checkUnannounced() {
    for (size_t i = 0; i < unannounced_.size();) {
        const std::string key = packKeyOfName(unannounced_[i]);
        Result<bool> there = store_->exists(key);
        if (!there.ok()) return there.status;
        if (!there.value) {
            for (const Fingerprint &fp : index_.piecesInPack(key)) index_.markBad(fp, key);
            unannounced_.erase(unannounced_.begin() + std::ptrdiff_t(i));
            unannouncedDirty_ = true;
            continue;
        }
        if (!index_.hasPack(key))
            if (Status st = index_.addPack(*store_, key, crypto()); !st.ok()) return st;
        ++i;
    }
    if (index_.badChanged()) saveBadList();
    if (unannouncedDirty_) saveUnannounced();
    return Status::good();
}

// A batch of this computer's own that names packs: they are announced now.
void Device::forgetAnnounced(const Batch &b) {
    for (const Fingerprint &n : b.packs) {
        auto it = std::find(unannounced_.begin(), unannounced_.end(), n);
        if (it == unannounced_.end()) continue;
        unannounced_.erase(it);
        unannouncedDirty_ = true;
    }
}

// Packs a batch announces that this computer has not read yet.
void Device::noteAnnounced(const Batch &b) {
    for (const Fingerprint &n : b.packs) {
        const std::string key = packKeyOfName(n);
        if (!index_.hasPack(key) && pendingSet_.insert(key).second) pendingPacks_.push_back(key);
    }
}

Status Device::readPendingPack(const std::string &key) {
    pendingSet_.erase(key);
    return index_.addPack(*store_, key, crypto());
}

// The indexes of `keys`, asked for together (each by its own two requests); a missing or damaged pack is noted.
Status Device::readPendingPacks(const std::vector<std::string> &keys) {
    std::vector<std::string> todo;
    for (const std::string &k : keys) {
        pendingSet_.erase(k);
        if (!index_.hasPack(k)) todo.push_back(k);
    }
    if (todo.empty()) return Status::good();
    if (todo.size() == 1) return index_.addPack(*store_, todo[0], crypto());
    const FileStore::RestoreOptions o = fetchSettings();
    const size_t window = std::max<size_t>(1, o.connections);
    for (size_t from = 0; from < todo.size(); from += window) {
        const size_t n = std::min(window, todo.size() - from);
        std::vector<Result<std::vector<PackEntry>>> got(n);
        std::vector<TransferPool::Ticket> tickets;
        for (size_t k = 0; k < n; ++k) {
            const std::string &key = todo[from + k];
            tickets.push_back(o.pool->submit([this, &key, &got, k] {
                try {
                    got[k] = readPackIndex(*store_, key, crypto());
                } catch (...) {
                    got[k].status = Status::error(Status::IoError, "a pack index could not be read");
                }
            }));
        }
        for (auto t : tickets) o.pool->wait(t);
        for (size_t k = 0; k < n; ++k) {
            const Status &st = got[k].status;
            if (st.code == Status::NotFound || st.code == Status::Corrupt) index_.markUnreadable(todo[from + k]);
            else if (!st.ok()) return st;
            else index_.addPackEntries(todo[from + k], got[k].value);
        }
    }
    return Status::good();
}

Status Device::findPieces(const FileEntry &fe, std::set<std::string> *deferred, const std::function<bool(const std::string &)> *whole) {
    auto missing = [&]() {
        for (const RecipePiece &p : fe.recipe().pieces)
            if (!index_.knows(p.fp)) return true;
        return false;
    };
    if (!missing()) return Status::good();
    std::vector<std::string> own;
    for (const Fingerprint &n : fe.batch->packs) {
        const std::string key = packKeyOfName(n);
        if (!pendingSet_.count(key)) continue;
        if (index_.hasPack(key)) { pendingSet_.erase(key); continue; }  // (read whole by an earlier restore)
        if (deferred && (!whole || (*whole)(key))) { deferred->insert(key); continue; }
        own.push_back(key);
    }
    if (Status st = readPendingPacks(own); !st.ok()) return st;
    if (deferred && !deferred->empty()) return Status::good();  // (the caller gives each file its own set)
    const size_t window = std::max<size_t>(1, fetchSettings().connections);
    while (missing() && !pendingPacks_.empty()) {
        std::vector<std::string> next;
        while (next.size() < window && !pendingPacks_.empty()) {
            const std::string key = pendingPacks_.back();
            pendingPacks_.pop_back();
            if (!pendingSet_.count(key)) continue;
            if (index_.hasPack(key)) { pendingSet_.erase(key); continue; }
            if (deferred && whole && (*whole)(key)) {  // fetched whole anyway: its index comes with it
                deferred->insert(key);
                break;
            }
            next.push_back(key);
        }
        if (Status st = readPendingPacks(next); !st.ok()) return st;
        if (deferred && !deferred->empty()) return Status::good();
    }
    return Status::good();
}

void Device::loadPackIndex() {
    Bytes raw;
    if (!readWhole(state_ / "cache" / "packs", raw)) { index_.clear(); index_.saved(); return; }
    if (!index_.load(raw)) {
        ++cacheDamaged_;
        std::error_code ec;
        fs::remove(state_ / "cache" / "packs", ec);
    }
}

void Device::savePackIndex() {
    if (!index_.changed()) return;
    std::error_code ec;
    fs::create_directories(state_ / "cache", ec);
    if (writeAtomic(state_ / "cache" / "packs", index_.save()).ok()) index_.saved();
}

// ---- the journal cache

void Device::dropCache() {
    std::error_code ec;
    for (fs::directory_iterator it(state_ / "cache", ec), end; !ec && it != end; it.increment(ec)) {
        const std::string n = it->path().filename().string();
        if (n.compare(0, 2, "j-") == 0 || n == "meta") fs::remove(it->path(), ec);
    }
    unsaved_.clear();
    cachedLast_.clear();
    cacheSegments_.clear();
    metaOnDisk_.clear();
}

void Device::noteUnsaved(const Batch &b) {
    auto e = encodeBatch(b);
    if (e.ok()) unsaved_[b.device].push_back({b.sequence, std::move(e.value)});
}

// Folds what the cache files hold into the drive's state (and this computer's own batches after the snapshot
// into the snapshot). A file that fails its check, or does not follow on from the one before it, is removed
// along with the later ones of that computer, which are read from the bucket again.
void Device::loadCache() {
    readSeq_.clear();
    cachedLast_.clear();
    cacheSegments_.clear();
    unsaved_.clear();
    pendingPacks_.clear();
    pendingSet_.clear();
    metaOnDisk_.clear();
    ownCachedSeq_ = 0;
    ownCachedBytes_.clear();
    ownVerified_ = false;
    const fs::path dir = state_ / "cache";
    std::error_code ec;
    fs::create_directories(dir, ec);
    struct Seg {
        fs::path path;
        uint64_t first, last;
    };
    std::map<DeviceId, std::vector<Seg>> segs;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.size() > 4 && name.compare(name.size() - 4, 4, ".tmp") == 0) { fs::remove(it->path(), ec); continue; }
        if (name.compare(0, 2, "j-") != 0) continue;
        DeviceId d;
        Seg sg;
        sg.path = it->path();
        if (!parseSegmentName(name, d, sg.first, sg.last)) {
            ++cacheDamaged_;
            fs::remove(it->path(), ec);
            continue;
        }
        segs[d].push_back(sg);
    }
    for (auto &kv : segs) {
        const DeviceId &d = kv.first;
        auto &list = kv.second;
        std::sort(list.begin(), list.end(), [](const Seg &a, const Seg &b) { return a.first != b.first ? a.first < b.first : a.last > b.last; });
        uint64_t expected = 1;
        bool broken = false;
        for (const Seg &sg : list) {
            if (broken || sg.last < expected) { fs::remove(sg.path, ec); continue; }  // after a damaged file, or an old piece of a joined one
            std::vector<Bytes> raws;
            bool good = sg.first <= expected && readSegment(sg.path, sg.first, sg.last, raws);
            std::vector<Batch> batches;
            for (size_t i = 0; good && i < raws.size(); ++i) {
                auto b = decodeBatch(raws[i], journalKey(d, sg.first + i), nullptr);
                good = b.ok() && b.value.sequence == sg.first + i;
                if (good) batches.push_back(std::move(b.value));
            }
            if (!good) {
                ++cacheDamaged_;
                broken = true;
                fs::remove(sg.path, ec);
                continue;
            }
            for (size_t i = 0; i < batches.size(); ++i) {
                Batch &b = batches[i];
                if (b.sequence < expected) continue;
                noteFreed(b);
                if (d == id_) {
                    ownCachedSeq_ = b.sequence;
                    ownCachedBytes_ = raws[i];
                    forgetAnnounced(b);
                    if (b.sequence > snap_.lastSequence) {
                        fold(snap_, b, true);
                        dirty_ = true;
                        for (const Change &c : b.changes)
                            if (c.kind == Change::Put && !c.base.none()) keepCandidates_.push_back({c.path, c.base});
                    }
                }
                noteAnnounced(b);
                addToDrive(std::move(b));
            }
            expected = sg.last + 1;
            ++cacheSegments_[d];
        }
        if (expected > 1) {
            readSeq_[d] = expected - 1;
            cachedLast_[d] = expected - 1;
        }
    }
    Bytes raw;
    if (readWhole(dir / "meta", raw)) {
        bool good = checksumOk(raw) && std::memcmp(raw.data(), kMetaMagic, 8) == 0 && raw.size() >= 8 + 1 + 4 + 32;
        if (good) {
            In in{raw, 9};
            const uint32_t n = in.u32();
            good = !in.bad && uint64_t(n) * 16 <= raw.size() - in.at - 32;
            for (uint32_t i = 0; good && i < n; ++i) {
                DeviceId d;
                std::memcpy(d.data(), &raw[in.at], 16);
                in.at += 16;
                readSeq_.emplace(d, 0);
            }
            if (good) {
                probeMemory_.forbiddenMeansMissing = raw[8] != 0;
                metaOnDisk_ = raw;
            }
        }
        if (!good) {
            ++cacheDamaged_;
            fs::remove(dir / "meta", ec);
        }
    }
}

void Device::saveCache() {
    const fs::path dir = state_ / "cache";
    std::error_code ec;
    fs::create_directories(dir, ec);
    for (auto &kv : unsaved_) {
        const DeviceId &d = kv.first;
        auto &v = kv.second;
        uint64_t &last = cachedLast_[d];
        size_t at = 0;
        while (at < v.size() && v[at].first <= last) ++at;  // read again, already in a file
        if (at == v.size()) { v.clear(); continue; }
        bool joined = v[at].first == last + 1;
        for (size_t i = at + 1; joined && i < v.size(); ++i) joined = v[i].first == v[i - 1].first + 1;
        if (!joined) { v.clear(); continue; }  // would leave a gap in the files: these are read from the bucket next time
        std::vector<const Bytes *> bytes;
        for (size_t i = at; i < v.size(); ++i) bytes.push_back(&v[i].second);
        const uint64_t first = v[at].first, newLast = v.back().first;
        if (!writeAtomic(dir / segmentName(d, first, newLast), segmentBytes(bytes)).ok()) continue;  // tried again next time
        last = newLast;
        v.clear();
        if (++cacheSegments_[d] > kMaxSegments) {  // join this computer's files into one
            std::vector<std::pair<uint64_t, fs::path>> files;
            std::map<fs::path, std::pair<uint64_t, uint64_t>> spans;
            for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                DeviceId fd;
                uint64_t a, b;
                if (parseSegmentName(it->path().filename().string(), fd, a, b) && fd == d) files.push_back({a, it->path()}), spans[it->path()] = {a, b};
            }
            std::sort(files.begin(), files.end());
            std::vector<Bytes> all;
            bool ok = true;
            uint64_t next = 1;
            for (const auto &f : files) {
                const auto span = spans[f.second];
                std::vector<Bytes> one;
                if (span.first > next || !readSegment(f.second, span.first, span.second, one)) { ok = false; break; }
                for (size_t i = 0; i < one.size(); ++i)
                    if (span.first + i >= next) all.push_back(std::move(one[i]));
                next = std::max(next, span.second + 1);
            }
            if (ok && !all.empty() && all.size() == next - 1) {
                std::vector<const Bytes *> ptrs;
                for (const Bytes &b : all) ptrs.push_back(&b);
                const fs::path merged = dir / segmentName(d, 1, next - 1);
                if (writeAtomic(merged, segmentBytes(ptrs)).ok()) {
                    for (const auto &f : files)
                        if (f.second != merged) fs::remove(f.second, ec);
                    cacheSegments_[d] = 1;
                }
            }
        }
    }
    // The set of known computers and what a refused request for a missing key has meant so far.
    Bytes meta(kMetaMagic, kMetaMagic + 8);
    meta.push_back(probeMemory_.forbiddenMeansMissing ? 1 : 0);
    put32(meta, uint32_t(readSeq_.size()));
    for (const auto &kv : readSeq_) meta.insert(meta.end(), kv.first.begin(), kv.first.end());
    meta = withChecksum(std::move(meta));
    if (meta != metaOnDisk_ && writeAtomic(dir / "meta", meta).ok()) metaOnDisk_ = meta;
}

Status Device::verifyOwnJournal(bool &same) {
    same = true;
    if (ownVerified_ || ownCachedSeq_ == 0) {
        ownVerified_ = true;
        return Status::good();
    }
    JournalReader reader(*store_, crypto(), &probeMemory_);
    std::string damagedKey;
    auto got = reader.readAfter(id_, ownCachedSeq_ - 1, 1, &damagedKey);
    if (!got.ok() && damagedKey.empty()) return got.status;  // the store failed: nothing is known
    if (got.ok() && got.value.size() == 1 && got.value[0].sequence == ownCachedSeq_) {
        auto e = encodeBatch(got.value[0]);
        same = e.ok() && e.value == ownCachedBytes_;
    } else {
        same = false;
    }
    if (same) ownVerified_ = true;
    return Status::good();
}

// ---- drive checkpoints (docs/format.md, "Checkpoints")

bool Device::listCheckpoints(std::vector<std::string> &names) {
    names.clear();
    std::string after;
    for (int page = 0; page < 4; ++page) {  // a bucket stuffed with names cannot make this list for ever
        auto l = store_->list(kCheckpointPrefix, after, 1000);
        if (!l.ok()) return false;
        for (const std::string &k : l.value) {
            uint64_t t;
            DeviceId w;
            if (parseCheckpointKey(k, t, w)) names.push_back(k);
        }
        if (l.value.size() < 1000) break;
        after = l.value.back();
    }
    std::sort(names.begin(), names.end());
    return true;
}

uint64_t Device::checkpointByteLimit() const {
    return options_.checkpointMaxBytes ? std::min<uint64_t>(options_.checkpointMaxBytes, kMaxBatchObjectBytes) : kMaxBatchObjectBytes;
}

bool Device::checkpointDue() const {
    uint64_t folded = 0;
    for (const auto &kv : readSeq_) folded += kv.second;
    if (folded <= checkpointKnownTotal_ || folded - checkpointKnownTotal_ < options_.checkpointEveryBatches) return false;
    return !checkpointEverWrote_ || clockMs() - checkpointLastWriteMs_ >= options_.checkpointEveryMs;
}

void Device::loadCheckpointTime() {
    checkpointTimeLoaded_ = true;
    IFile in(state_ / "checkpoint-time", std::ios::binary);
    long long ms = 0;
    if (in >> ms && ms > 0) {
        checkpointLastWriteMs_ = ms;
        checkpointEverWrote_ = true;
    }
}

void Device::tryCheckpoint() {
    checkpointUsed_ = false;
    checkpointBatchesLoaded_ = checkpointsRejected_ = 0;
    // Only a computer with no journals of its own: a checkpoint is never trusted over what this computer has.
    if (drive_->batchCount() != 0 || snap_.lastSequence != 0) return;
    std::vector<std::string> names;
    if (!listCheckpoints(names) || names.empty()) return;
    JournalReader reader(*store_, crypto(), &probeMemory_);
    for (size_t tried = 0; tried < kCheckpointsTried && tried < names.size(); ++tried) {
        const std::string &key = names[names.size() - 1 - tried];
        auto got = store_->getRange(key, 0, checkpointByteLimit() + 1);
        if (got.status.code == Status::NotFound) { ++checkpointsRejected_; continue; }
        if (!got.ok()) return;  // the store failed: the full read will meet the same failure and say so
        auto cp = decodeCheckpoint(got.value, key, crypto(), nullptr, options_.checkpointMaxBytes, options_.checkpointMaxChanges);
        if (!cp.ok()) { ++checkpointsRejected_; continue; }
        // The last batch it names of each computer must be in the journal, and the same: a checkpoint that
        // is ahead of the journals (or names a batch that is not there, or differs) is not used.
        bool agrees = true;
        size_t end = 0;
        for (const auto &p : cp.value.positions) {
            end += size_t(p.second);
            std::string damagedKey;
            auto last = reader.readAfter(p.first, p.second - 1, 1, &damagedKey);
            if (!last.ok() && damagedKey.empty()) return;  // the store failed
            if (!last.ok() || last.value.size() != 1) { agrees = false; break; }
            auto a = encodeBatch(last.value[0]), b = encodeBatch(cp.value.batches[end - 1]);
            if (!a.ok() || !b.ok() || a.value != b.value) { agrees = false; break; }
        }
        if (!agrees) { ++checkpointsRejected_; continue; }
        for (Batch &b : cp.value.batches) {
            const DeviceId d = b.device;
            readSeq_[d] = std::max(readSeq_[d], b.sequence);
            writer_->observe(b.lamport);
            if (d != id_) ++batchesReadOfOthers_;
            noteUnsaved(b);
            noteAnnounced(b);
            noteFreed(b);
            if (d == id_) {
                forgetAnnounced(b);
                if (b.sequence > snap_.lastSequence) {
                    fold(snap_, b, true);
                    dirty_ = true;
                    for (const Change &c : b.changes)
                        if (c.kind == Change::Put && !c.base.none()) keepCandidates_.push_back({c.path, c.base});
                }
            }
            addToDrive(std::move(b));
        }
        for (const auto &p : cp.value.positions)
            if (p.first != id_) ++devicesFound_;
        uint64_t total = 0;
        for (const auto &p : cp.value.positions) total += p.second;
        checkpointKnownTotal_ = std::max(checkpointKnownTotal_, total);
        checkpointUsed_ = true;
        checkpointUsedKey_ = key;
        checkpointBatchesLoaded_ = total;
        return;
    }
}

// Every computer's batches 1 to the last this computer has read, in order; false if one is missing (no checkpoint then).
bool Device::collectSources(std::vector<CheckpointSource> &out) const {
    out.clear();
    std::map<DeviceId, std::map<uint64_t, std::shared_ptr<const Batch>>> by;
    for (const auto &b : drive_->batches()) {
        auto it = readSeq_.find(b->device);
        if (it != readSeq_.end() && b->sequence <= it->second) by[b->device][b->sequence] = b;
    }
    for (const auto &kv : readSeq_) {
        if (kv.second == 0) continue;
        auto it = by.find(kv.first);
        if (it == by.end() || it->second.size() != kv.second) return false;
        CheckpointSource s;
        s.device = kv.first;
        uint64_t want = 1;
        for (const auto &sb : it->second) {
            if (sb.first != want++) return false;
            s.batches.push_back(sb.second);
        }
        out.push_back(std::move(s));
    }
    return !out.empty();
}

void Device::maybeWriteCheckpoint(uint64_t &written, uint64_t &tooLarge) {
    if (killed_ || !opened_ || !drive_ || !checkpointDue()) return;
    // Due by this computer's own counts: one list shows whether another computer has written one since.
    std::vector<std::string> names;
    if (!listCheckpoints(names)) return;
    if (!names.empty()) {
        uint64_t t;
        DeviceId w;
        if (parseCheckpointKey(names.back(), t, w)) checkpointKnownTotal_ = std::max(checkpointKnownTotal_, t);
    }
    if (!checkpointDue()) return;
    std::vector<CheckpointSource> sources;
    if (!collectSources(sources)) return;
    uint64_t total = 0;
    for (const auto &s : sources) total += s.batches.size();
    const std::string key = checkpointKey(total, id_);
    bool big = false;
    auto obj = encodeCheckpoint(sources, key, crypto(), &big, options_.checkpointMaxBytes, options_.checkpointMaxChanges);
    if (!obj.ok()) {
        if (big) {
            ++tooLarge;
            // Not tried again until the drive has grown by the same number of batches.
            checkpointKnownTotal_ = std::max(checkpointKnownTotal_, total);
        }
        return;
    }
    Status s = store_->putIfAbsent(key, obj.value);
    if (!s.ok() && s.code != Status::Exists) return;
    if (s.ok()) ++written;
    checkpointKnownTotal_ = std::max(checkpointKnownTotal_, total);
    checkpointLastWriteMs_ = clockMs();
    checkpointEverWrote_ = true;
    {
        const std::string t = std::to_string(checkpointLastWriteMs_);
        writeAtomic(state_ / "checkpoint-time", Bytes(t.begin(), t.end()));
    }
    // Keep this computer's two newest; never touch another computer's.
    std::vector<std::string> own;
    for (const std::string &k : names) {
        uint64_t t;
        DeviceId w;
        if (parseCheckpointKey(k, t, w) && w == id_) own.push_back(k);
    }
    if (std::find(own.begin(), own.end(), key) == own.end()) { own.push_back(key); std::sort(own.begin(), own.end()); }
    for (size_t i = 0; i + 2 < own.size(); ++i) store_->remove(own[i]);
}

int64_t Device::clockMs() const { return hooks.clock ? hooks.clock() : nowMs(); }

std::unique_ptr<HoldKeeper> Device::makeHold() {
    if (!gcSeen_) return nullptr;
    return std::make_unique<HoldKeeper>(countedStore(), crypto(), id_, [this]() { return ++holdSerial_; }, [this]() { return clockMs(); });
}

void Device::stamp(Entry &e, const FileFacts &f, int64_t atMs) {
    e.changeNs = f.changeNs;
    e.inode = f.inode;
    e.recordedAtMs = atMs;
    e.unverified = false;  // the file was just seen
}

const char *Device::trustReason(const Entry &e, const FileFacts &f) {
    if (e.recordedAtMs == 0) return "not-recorded";                    // from an older snapshot, or made without a look
    if (e.recordedAtMs - f.mtimeMs < kRacyMs) return "modified-near-record";  // too near the moment of the record to tell
    // Without a change time and an identity (the system gave none) an edit that keeps the size and the modification time
    // cannot be seen, so nothing is trusted: the file is read.
    if (f.changeNs == 0 || f.inode == 0) return "no-change-time-or-identity";
    if (e.recordedAtMs - f.changeNs / 1000000 < kRacyChangeMs) return "changed-near-record";  // changed too near the record
    if (e.changeNs != f.changeNs) return "change-time-moved";
    if (e.inode != f.inode) return "identity-differs";
    return "trusted";
}

bool Device::trusted(const Entry &e, const FileFacts &f) { return std::strcmp(trustReason(e, f), "trusted") == 0; }

std::string Device::explainFile(const std::string &rel) const {
    const auto it = snap_.files.find(rel);
    const FileFacts f = fileFacts(folder_ / fs::u8path(rel));
    std::string out = "on disk: kind " + std::to_string(int(f.kind)) + " size " + std::to_string(f.size) + " mtime " +
                      std::to_string(f.mtimeMs) + " changeNs " + std::to_string(f.changeNs) + " identity " + std::to_string(f.inode);
    if (it == snap_.files.end()) return out + "; no entry in the snapshot";
    const Entry &e = it->second;
    return out + "; snapshot: size " + std::to_string(e.recipe.size) + " mtime " + std::to_string(e.mtimeMs) + " changeNs " +
           std::to_string(e.changeNs) + " identity " + std::to_string(e.inode) + " recordedAtMs " + std::to_string(e.recordedAtMs) +
           "; trust decision: " + trustReason(e, f);
}

bool Device::unchangedOnDisk(const fs::path &file, const FileFacts &f, const Entry &e, uint64_t *rechecked) const {
    if (f.kind != FileFacts::File || f.size != e.recipe.size || f.mtimeMs != e.mtimeMs ||
        (hasExecutableFlag() && f.executable != e.executable))
        return false;
    if (trusted(e, f)) return true;
    if (rechecked) ++*rechecked;
    Result<Recipe> cut = cutRecipe(file, crypto());
    return cut.ok() && sameRecipe(cut.value, e.recipe);
}

// What the device's own batch said, as the snapshot sees it.
void Device::fold(Snapshot &s, const Batch &b, bool replay) {
    for (uint32_t i = 0; i < b.changes.size(); ++i) {
        const Change &c = b.changes[i];
        if (c.kind == Change::Put) {
            Entry e;
            e.mtimeMs = c.mtimeMs;
            e.executable = c.executable;
            e.version.device = b.device;
            e.version.sequence = b.sequence;
            e.version.index = i;
            e.recipe = c.recipe;
            e.base = c.base;  // what this put was edited from, as journaled (none if it had none)
            e.baseRecorded = true;
            e.unverified = replay;  // made from the journal, not from a file that was seen
            s.files[c.path] = std::move(e);
        } else if (c.kind == Change::Delete) {
            // A file's Delete always names the version it replaces. One with no base is a folder record's removal: a file
            // recorded at that path (the folder was replaced by a file) is not touched.
            if (!c.base.none()) s.files.erase(c.path);
            s.dropFolder(c.path);
        } else {
            s.addFolder(c.path, replay);  // a replay made it from the journal, not from a folder that was seen
        }
    }
    // Free records (version 4) apply after the changes, in the order written: this computer no longer holds the bytes of the path, so no
    // entry may stay for it (a stale entry is how a freed file would be journaled as deleted). By path, never by version: a snapshot that
    // is behind the Free must still erase. Nothing but the entry is touched.
    for (const FreeRecord &r : b.freed) s.files.erase(r.path);
    s.lastSequence = std::max(s.lastSequence, b.sequence);
    s.lamport = std::max(s.lamport, b.lamport);
}

Status Device::open() {
    opened_ = false;
    std::error_code ec;
    fs::create_directories(state_, ec);
    if (!fs::is_directory(folder_, ec)) return io("not a folder: " + folder_.string());
    // The state must not be inside the synced folder, or it would be synced.
    fs::path f = fs::weakly_canonical(folder_, ec), s = fs::weakly_canonical(state_, ec);
    auto fi = f.begin(), si = s.begin();
    while (fi != f.end() && si != s.end() && *fi == *si) { ++fi; ++si; }
    if (fi == f.end()) return Status::error(Status::BadArgument, "the state folder is inside the synced folder");
    ooAbsent_ = false;
    if (Status st = checkPin(); !st.ok()) return st;
    if (options_.upgradeKeyObject) {
        const KeyResult k = upgradeKeyObject(*store_, options_.crypto ? options_.crypto->crypto()->key : nullptr);
        if (k.error == KeyError::Unsupported) {
            Status st = Status::error(Status::DriveMismatch, k.message);
            st.why = Status::Why::DriveTooNew;
            return st;
        }
        // Anything else is only a key object that stays as it is: the drive syncs without it, and the next open tries again.
        if (!k.ok()) std::fprintf(stderr, "JeffDrive: the drive's key object was not brought up to date (tried again at the next start): %s\n", k.message.c_str());
    }
    if (Status st = loadIdentity(); !st.ok()) return st;
    // F1 (design 4.2; after the identity, because one signal is the reserved folder's index of this computer's id): the pin follows oo().
    if (Status st = settleOo(); !st.ok()) return st;
    // U2 (design 8): the feature was used here and the identity file is gone while the snapshot or the cache stand: they belong to a computer
    // that no longer exists under this id, and nothing they say about the files is evidence. Dropped now: no entry, so no delete.
    if (identityMinted_ && oo()) {
        const bool had = fileFacts(state_ / "snapshot").kind != FileFacts::Missing || fileFacts(state_ / "cache").kind != FileFacts::Missing;
        if (had) {
            dropCache();
            fs::remove(state_ / "snapshot", ec);
        }
    }
    cacheDamaged_ = 0;
    if (!pieceIndexLoaded_) {
        loadBadList();
        loadPackIndex();
        loadUnannounced();
        loadGcPending();
        pieceIndexLoaded_ = true;
    }
    if (!checkpointTimeLoaded_) loadCheckpointTime();
    // Only when this computer's own journal disagreed with its cache: everything is read from the bucket.
    const bool ignoredCache = cacheSuspect_;
    if (cacheSuspect_) {
        dropCache();
        if (dropSnapshot_) fs::remove(state_ / "snapshot", ec);
        cacheSuspect_ = false;
        dropSnapshot_ = false;
    }
    loadSnapshot();
    l0_ = snap_.lastSequence;  // (0 for a snapshot that is lost or dropped)
    loadDoubt();
    loadUnsureMark();
    if (snapshotLost_ && doubtSnapSeen_) {
        // A snapshot stood while this doubt window was open, and now none does: the paths this program put or pulled in the window were
        // settled against records that are gone, and a person or the drive may have changed them since. They are in doubt again.
        doubtDone_.clear();
    }
    if (snapshotLost_) {
        // No usable snapshot (never made, lost, or damaged; dropped for a cache that disagreed): no record says what the
        // files on the disk are. Written before anything is decided from them.
        // (The paths this program put, pulled, or was told to restore since the doubt began stay done when no snapshot ever stood in the
        // window: a stop that left the snapshot missing must not undo the settle of a restore, or the snapshot's absence would make the
        // next start doubt it again. When one did stand, the list was cleared just above.)
        doubtOn_ = doubtAll_ = true;
        doubtSet_.clear();
        if (Status st = flushDoubt(); !st.ok()) return st;
    } else if (doubtOn_) {
        (void)flushDoubt();  // (says that a snapshot stands: a stop between a save and the flush is repaired here; a marker that cannot be written stays as it is)
    }
    placing_.clear();
    placingOpen_ = false;
    dirty_ = false;
    damaged_.clear();
    keepCandidates_.clear();
    resetDrive();
    pollFound_ = false;
    rosterNext_ = 1;
    rosterHasSelf_ = false;
    rosterFailStreak_ = 0;
    probation_.clear();
    // The cache, then the bucket's own journal after it (refresh() below): batches of this computer's that
    // the snapshot lacks are folded into it either way. The writer is made again once the end is known.
    writer_.reset(new JournalWriter(*store_, id_, name_, snap_.lastSequence + 1, snap_.lamport, crypto()));
    loadCache();
    // A cache that is gone (all of it, or what it held of a computer this one knows of) does not make the drive's old batches new: what is read
    // for such a computer in this first refresh pairs no rename. A computer found only now is new.
    firstReadOf_.clear();
    for (const auto &kv : readSeq_)
        if (kv.second == 0 && kv.first != id_) firstReadOf_.insert(kv.first);
    if (readSeq_.empty()) readingFirst_ = true;
    writer_->observe(drive_->maxLamport());
    // A computer with nothing of its own to go on starts from a drive checkpoint, if there is a good one.
    checkpointUsed_ = false;
    checkpointUsedKey_.clear();
    checkpointBatchesLoaded_ = checkpointsRejected_ = 0;
    if (!ignoredCache) tryCheckpoint();
    // What the cache lacks is read from the bucket: each known computer's next batch, and the list of computers.
    refreshNew_.clear();  // (what an earlier try left: the cache and the bucket are read again below)
    const Status firstRefresh = refresh(true, true);
    firstReadOf_.clear();
    if (!firstRefresh.ok()) return firstRefresh;
    if (ooSettle_)  // a Free record was read from the journals: the pin and the policy are looked at again
        if (Status st = settleOo(); !st.ok()) return st;
    if (Status st = reconcileIndex(); !st.ok()) return st;
    if (Status st = gapTest(); !st.ok()) return st;
    if (auto own = damaged_.find(id_); own == damaged_.end()) {
        writer_.reset(new JournalWriter(*store_, id_, name_, std::max(snap_.lastSequence, readSeq_[id_]) + 1,
                                        std::max(snap_.lamport, drive_->maxLamport()), crypto()));
    }
    // Packs of this computer's own that no batch announced, and the index file does not know (it was lost, or
    // the program was stopped before it was saved): read now, so that nothing is stored twice.
    if (Status st = checkUnannounced(); !st.ok()) return st;
    // The policy is read once here (one LIST), so that a computer whose person never opens the retention page guards too.
    policyReadMs_ = -1;
    if (Status st = seePolicy(); !st.ok()) return st;
    if (!gcPending_.empty()) {  // a stop between a put's reuse and its healing: redone from what is written down (not from memory)
        Status st = settleGcPending(nullptr);
        if (!st.ok() && st.code != Status::Corrupt) return st;   // (bytes nowhere: said by every publish, which still stores what the disk has)
    }
    // Temporary files of a pull that was stopped, and files it had moved aside.
    {
        std::vector<fs::path> leftovers, aside, emptyFolders;
        std::error_code lec;
        const std::string prefix = toHex(id_).substr(0, 8);
        std::string leaf;
        for (fs::recursive_directory_iterator it(folder_, lec), end; !lec && it != end; it.increment(lec)) {
            const std::string name = it->path().filename().u8string();
            const FileFacts nf = fileFacts(it->path());
            if (nf.kind == FileFacts::Folder && asideFolder(name, prefix) && fs::is_directory(it->path(), lec)) {
                // The folder form of an aside: the file in it has its own leaf. Nothing in it is looked at as a name of the folder.
                it.disable_recursion_pending();
                std::vector<fs::path> inside;
                for (fs::directory_iterator in(it->path(), lec), inEnd; !lec && in != inEnd; in.increment(lec)) inside.push_back(in->path());
                lec.clear();
                if (inside.empty()) emptyFolders.push_back(it->path());
                for (const fs::path &c : inside)
                    if (fileFacts(c).kind == FileFacts::File) aside.push_back(c);
                continue;
            }
            if (pullTempName(name, prefix) && nf.kind == FileFacts::File) leftovers.push_back(it->path());
            else if (asideLeaf(name, prefix, leaf) && nf.kind == FileFacts::File) aside.push_back(it->path());
        }
        for (const fs::path &e : emptyFolders) fs::remove(e, lec);
        for (const fs::path &l : leftovers) fs::remove(l, lec);
        openReport_ = OpenReport();
        parked_.clear();  // (found again below, by their hidden names)
        for (const fs::path &q : aside) {
            std::string qleaf;
            const bool inFolder = asideFolder(q.parent_path().filename().u8string(), prefix);
            if (inFolder) qleaf = q.filename().u8string();
            else asideLeaf(q.filename().u8string(), prefix, qleaf);
            const fs::path dest = (inFolder ? q.parent_path().parent_path() : q.parent_path()) / fs::u8path(qleaf);
            const FileFacts df = fileFacts(dest);
            const std::string rel = fs::relative(dest, folder_).generic_u8string();
            if (df.kind == FileFacts::Unknown) {  // cannot tell; leave it for the next open, and no publish takes its name for deleted
                parked_[rel] = q;
                continue;
            }
            if (df.kind == FileFacts::Missing) {
                // The pull stopped between moving it aside and putting the new one there: put it back.
                MoveResult m = hooks.probeHold && hooks.probeHold(rel) != Hold::None ? MoveResult::Failed : renameNoReplace(q, dest);
                if (m == MoveResult::NotSupported) {
                    fs::rename(q, dest, lec);
                    m = lec ? MoveResult::Failed : MoveResult::Moved;
                }
                if (m == MoveResult::Moved) { ++openReport_.quarantineMovedBack; continue; }
                if (m != MoveResult::Exists) {  // (held by another program): it stays parked, and every pull tries again first
                    parked_[rel] = q;
                    continue;
                }
            }
            // The name is taken. A second name of the very file that is there (a restore gave it one before it replaced
            // the file, and stopped) holds nothing more.
            if (df.kind == FileFacts::File && df.inode != 0 && fileFacts(q).inode == df.inode) {
                fs::remove(q, lec);
                ++openReport_.quarantineRemoved;
                continue;
            }
            // If this is exactly what was last synced, the bucket has it. If not, it may
            // be the only copy of the user's change, and it stays, under a name that shows.
            auto known = snap_.files.find(fs::relative(dest, folder_).generic_u8string());
            if (known != snap_.files.end() && unchangedOnDisk(q, fileFacts(q), known->second)) {
                fs::remove(q, lec);
                ++openReport_.quarantineRemoved;
            } else if (keepBeside(q, dest)) {
                ++openReport_.quarantineKeptAside;
            } else {  // no visible name could be made: it stays where it is, no publish takes its name for deleted, and a pull says so
                parked_[rel] = q;
                ++openReport_.quarantineStuck;
            }
        }
        for (const fs::path &q : aside) asideDropRoom(q);  // (the folder of the folder form, once its file is gone)
    }
    openReport_.cacheFilesDamaged = cacheDamaged_;
    openReport_.cacheIgnored = ignoredCache;
    openReport_.checkpointUsed = checkpointUsed_;
    openReport_.checkpointKey = checkpointUsedKey_;
    openReport_.checkpointBatches = checkpointBatchesLoaded_;
    openReport_.checkpointsRejected = checkpointsRejected_;
    // A keep of a copy this device had not fetched is journaled before the snapshot
    // is saved, and the normal path drops it from the snapshot again. After a stop
    // between the two, the snapshot would claim a copy that is not on the disk, pull
    // would skip it, and the next publish would journal its delete. Drop such entries.
    // A keep is a put whose base is a version at another path (its own copy's original).
    for (const auto &kc : keepCandidates_) {
        std::string basePath;
        if (!drive_->pathOf(kc.second, basePath) || basePath == kc.first) continue;
        auto it = snap_.files.find(kc.first);
        if (it != snap_.files.end() && it->second.version.device == id_ &&
            fileFacts(folder_ / fs::u8path(kc.first)).kind == FileFacts::Missing)
            snap_.files.erase(it);
    }
    if (auto own = damaged_.find(id_); own != damaged_.end()) {
        if (Status st = retireIdentity(own->second); !st.ok()) return st;
        return open();  // as the new id: nothing of its own to be damaged
    }
    if (Status st = applyPlacing(); !st.ok()) return st;
    if (Status st = reconcileHydrated(); !st.ok()) return st;
    if (unannouncedDirty_) saveUnannounced();
    savePackIndex();
    writeStampAtOpen();
    schedule_ = PollSchedule(clockMs());
    if (held_ && snap_.files.empty()) endHold();  // a hold from before a stop: nothing is recorded now, so nothing is held
    (void)ownRemovedPaths();                      // a restore that was stopped before it ended answers nothing: its record goes
    opened_ = true;
    return Status::good();
}

// R5a: a computer is stamped by its newest batch being version 5, and an idle one has no batch to write (an empty batch is refused). So an
// open on which the newest own batch is not version 5 leaves a stamp object saying the journal ended where it does now; a write that
// fails (a key that may not write there, no network) is not an error, the next open tries again.
void Device::writeStampAtOpen() {
    if (!options_.writeStamp) return;
    uint64_t end = std::max(snap_.lastSequence, readSeq_[id_]);
    uint32_t version = 0;
    uint64_t newest = 0;
    for (const auto &b : drive_->batches())
        if (b->device == id_ && b->sequence >= newest) { newest = b->sequence; version = b->version; }
    end = std::max(end, newest);
    if (newest != 0 && newest == end && isStamped(version)) return;
    Status st = writeStamp(*store_, crypto(), id_, end);
    if (!st.ok() && st.code != Status::AccessRefused)
        std::fprintf(stderr, "JeffDrive: the stamp object was not written (tried again at the next start): %s\n", st.message.c_str());
}

// The unsure marker (design 8): "JDUNSURE 1", "first" or "pending", then one "path <p>" line for each pending prefix. A marker that cannot be
// read is "first" (the safe side: nothing is deleted for a missing file until a walk has run to its end).
void Device::loadUnsureMark() {
    unsureMark_ = UnsureMark::None;
    unsurePaths_.clear();
    Bytes raw;
    if (!readWhole(state_ / "unsure", raw)) return;
    unsureMark_ = UnsureMark::First;
    const std::string text(raw.begin(), raw.end());
    std::vector<std::string> lines;
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        lines.push_back(text.substr(at, end - at));
        at = end + 1;
    }
    if (lines.size() < 2 || lines[0] != "JDUNSURE 1") return;
    if (lines[1] == "pending") {
        unsureMark_ = UnsureMark::Pending;
        for (size_t i = 2; i < lines.size(); ++i)
            if (lines[i].compare(0, 5, "path ") == 0) unsurePaths_.insert(lines[i].substr(5));
    } else if (lines[1] != "first") {
        return;
    }
}

Status Device::writeUnsureMark(UnsureMark m, const std::set<std::string> &paths) {
    std::error_code ec;
    if (m == UnsureMark::None) {
        fs::remove(state_ / "unsure", ec);
        unsureMark_ = UnsureMark::None;
        unsurePaths_.clear();
        return Status::good();
    }
    std::string text = std::string("JDUNSURE 1\n") + (m == UnsureMark::First ? "first\n" : "pending\n");
    if (m == UnsureMark::Pending)
        for (const std::string &p : paths) text += "path " + p + "\n";
    if (Status st = writeAtomic(state_ / "unsure", Bytes(text.begin(), text.end())); !st.ok()) return st;
    unsureMark_ = m;
    unsurePaths_ = paths;
    return Status::good();
}

// Does the marker say that a missing file at `path` is swept, not deleted?
bool Device::unsureCovers(const std::string &path) const {
    if (unsureMark_ == UnsureMark::First) return true;
    for (const std::string &p : unsurePaths_)
        if (p.empty() || (path.compare(0, p.size(), p) == 0 && (path.size() == p.size() || path[p.size()] == '/'))) return true;
    return false;
}

// The end of a walk that ran to its end: the first walk turns "first" into the prefixes it could not read; later walks keep only the
// pending prefixes that are still unreadable (or the unreadable part of one). Nothing left: the marker is gone.
Status Device::advanceUnsureMark(const std::vector<std::string> &blocked) {
    std::set<std::string> next;
    auto under = [](const std::string &path, const std::string &prefix) {
        return prefix.empty() || (path.compare(0, prefix.size(), prefix) == 0 && (path.size() == prefix.size() || path[prefix.size()] == '/'));
    };
    if (unsureMark_ == UnsureMark::First) {
        for (const std::string &b : blocked) next.insert(b);
    } else {
        for (const std::string &p : unsurePaths_)
            for (const std::string &b : blocked) {
                if (under(p, b)) next.insert(p);
                else if (under(b, p)) next.insert(b);
            }
    }
    constexpr size_t kMaxUnsurePaths = 1000;  // (a walk that blocks more than this is a folder that cannot be read at all)
    for (const std::string &p : next)
        if (p.find('\n') != std::string::npos) { next = std::set<std::string>{std::string()}; break; }
    if (next.size() > kMaxUnsurePaths) next = std::set<std::string>{std::string()};
    if (next.empty()) return writeUnsureMark(UnsureMark::None, next);
    if (unsureMark_ == UnsureMark::Pending && next == unsurePaths_) return Status::good();
    return writeUnsureMark(UnsureMark::Pending, next);
}

// Design 8, the gap test: no batch is missing in the middle of this computer's own journal. M is the newest own batch the snapshot or the
// bucket reads showed; one list after it. A later key with no readable batch M+1 is a gap, and is handled as a damaged batch (a retire).
// A list or a read that fails fails the open (nothing fires on a network blip).
Status Device::gapTest() {
    if (!oo() || damaged_.count(id_)) return Status::good();
    if (probeMemory_.forbiddenMeansMissing) return Status::good();  // a store that answers "refused" for a missing key: no key is known to be missing
    JournalReader strict(*store_, crypto());
    for (int round = 0; round < 8; ++round) {  // (a bucket that lists late shows its batches within a few reads)
        const uint64_t m = std::max(l0_, readSeq_[id_]);
        auto l = store_->list(journalPrefix(id_), m == 0 ? std::string() : journalKey(id_, m), 1);
        if (!l.ok()) return l.status;
        if (l.value.empty()) return Status::good();
        std::string damagedKey;
        auto got = strict.readAfter(id_, m, 256, &damagedKey);
        for (Batch &b : got.value) {  // a bucket that listed late: folded as refresh does
            readSeq_[id_] = std::max(readSeq_[id_], b.sequence);
            writer_->observe(b.lamport);
            noteUnsaved(b);
            noteAnnounced(b);
            noteFreed(b);
            forgetAnnounced(b);
            if (b.sequence > snap_.lastSequence) {
                fold(snap_, b, true);
                dirty_ = true;
                for (const Change &c : b.changes)
                    if (c.kind == Change::Put && !c.base.none()) keepCandidates_.push_back({c.path, c.base});
            }
            addToDrive(std::move(b));
        }
        if (!got.ok()) {
            if (damagedKey.empty()) return got.status;
            damaged_[id_] = damagedKey;
            return Status::good();
        }
        if (got.value.empty()) {  // listed after M, and the reader found no M+1: asked once more, to tell "not there" from "refused"
            auto next = store_->getRange(journalKey(id_, m + 1), 0, 1);
            if (next.status.code == Status::NotFound) {  // a gap
                damaged_[id_] = journalKey(id_, m + 1);
                return Status::good();
            }
            if (next.status.code == Status::AccessRefused) return Status::good();  // refused is not "missing" (nothing fires on it)
            if (!next.ok()) return next.status;
            // it is there now (a lagging bucket): read on
        }
    }
    return Status::good();
}

std::vector<DeviceId> Device::indexIds(const std::set<std::string> &retired) const {
    std::vector<DeviceId> ids{id_};
    for (const std::string &r : retired) {
        DeviceId d;
        if (deviceFromHex(r, d) && d != id_) ids.push_back(d);
    }
    return ids;
}

// The paths whose newest index line is F, M, or D: freed (a later H or C line says the file came back). The first id that has a line for a path
// decides, this computer's own id before the retired ones; no clock is read.
std::set<std::string> Device::freedIndexPaths() {
    std::map<std::string, char> newest;
    for (const DeviceId &d : indexIds(retiredIds())) {
        const FreedIndexRead idx = readFreedIndex(freedIndexPath(folder_, d));
        if (!idx.readable) continue;
        std::map<std::string, char> mine;
        for (const SpareLine &l : idx.lines)
            if (l.kind != 'R') mine[l.path] = l.kind;
        for (const auto &kv : mine) newest.emplace(kv.first, kv.second);
    }
    std::set<std::string> out;
    for (const auto &kv : newest)
        if (kv.second == 'F' || kv.second == 'M' || kv.second == 'D') out.insert(kv.first);
    return out;
}

std::map<std::string, Device::Entry>::iterator Device::sweepEntry(std::map<std::string, Entry>::iterator it) {
    sweptEntries_.emplace(it->first, std::move(it->second));
    sweepFree_.insert(it->first);
    dirty_ = true;
    return snap_.files.erase(it);
}

void Device::sweepEntry(const std::string &path) {
    auto it = snap_.files.find(path);
    if (it != snap_.files.end()) sweepEntry(it);
}

// While the unsure marker stands: the paths with an entry that an index line says are freed, and that the marker covers.
std::set<std::string> Device::unsureFreed() {
    std::set<std::string> out;
    if (!unsureActive() || snap_.files.empty()) return out;
    for (const std::string &p : freedIndexPaths())
        if (snap_.files.count(p) && unsureCovers(p)) out.insert(p);
    return out;
}

// A freed file that is not on the disk is swept before any hold is judged and in any walk, a held one and a Delete All's included: it is never a
// Delete (a retire gives the entry back from the drive's view, and the drive still lists the file), and it is not part of what a prompt counts.
void Device::sweepUnsureFreed(const std::set<std::string> &leaveOut, const std::set<std::string> &own) {
    for (const std::string &p : unsureFreed()) {
        if (leaveOut.count(p) || parked_.count(p) || own.count(p)) continue;
        if (fileFacts(folder_ / fs::u8path(p)).kind != FileFacts::Missing) continue;  // there, or not known to be gone
        sweepEntry(p);
    }
}

Status Device::reconcileIndex() {
    if (!oo()) return Status::good();
    const std::set<std::string> retired = retiredIds();  // (read once)
    const std::vector<DeviceId> ids = indexIds(retired);
    const std::shared_ptr<const LeaveOutList> left = leaveOut();
    std::vector<FreedIndexRead> reads;
    // A freeing is one F line and then, once the Free batch is written, an M line; the batch comes between them. So a path has been freed as many
    // times as it has F lines followed by an M or a D line (an F line the next line for the path does not follow with M or D was cancelled or never
    // went on; the last line counts as it stands). Free records are counted over this computer's batches (the current id's and the retired ones')
    // once. A path with fewer records than freeings has a lost Free. Order is never judged, so no clock: after a clock that stepped back the
    // same Free is not asked for twice, and each F line asks for at most one.
    std::map<std::string, uint32_t> freeings;
    for (const DeviceId &d : ids) {
        reads.push_back(readFreedIndex(freedIndexPath(folder_, d)));
        const FreedIndexRead &idx = reads.back();
        if (!idx.readable) continue;
        std::map<std::string, char> last;
        for (const SpareLine &l : idx.lines) {
            if (l.kind == 'R') continue;
            auto at = last.find(l.path);
            if (at != last.end() && at->second == 'F' && (l.kind == 'M' || l.kind == 'D')) ++freeings[l.path];
            last[l.path] = l.kind;
        }
        for (const auto &kv : last)
            if (kv.second == 'F') ++freeings[kv.first];
    }
    std::map<std::string, uint32_t> freesWritten;
    std::set<std::string> idSet;
    for (const DeviceId &d : ids) idSet.insert(toHex(d));
    for (const auto &b : drive_->batches()) {
        if (b->freed.empty() || !idSet.count(toHex(b->device))) continue;
        for (const FreeRecord &f : b->freed) ++freesWritten[f.path];
    }
    for (size_t at = 0; at < ids.size(); ++at) {
        const FreedIndexRead &idx = reads[at];
        if (!idx.readable) continue;
        std::map<std::string, char> newest;  // the newest line that names the path as a path of the drive
        for (const SpareLine &l : idx.lines)
            if (l.kind != 'R') newest[l.path] = l.kind;
        for (const auto &kv : newest) {
            if (kv.second != 'F' && kv.second != 'M' && kv.second != 'D') continue;  // a later H or C: the file came back
            if (!left->empty() && left->matchesPath(kv.first)) continue;
            auto e = snap_.files.find(kv.first);
            if (e == snap_.files.end()) {
                // No entry: the Free batch is there, or the entry was erased and saved and the batch was never written (a stop between
                // the two, or the folder held). The drive's own view tells: a drive file with fewer Free records of this computer's than
                // freeings is a lost Free, swept again. Re-derived, so a rewound state folder cannot lose it.
                if (!currentState().files.count(kv.first)) continue;
                if (fileFacts(folder_ / fs::u8path(kv.first)).kind != FileFacts::Missing) continue;
                const auto need = freeings.find(kv.first);
                const auto have = freesWritten.find(kv.first);
                if ((have == freesWritten.end() ? 0u : have->second) >= std::max<uint32_t>(1, need == freeings.end() ? 0u : need->second)) continue;
                sweepFree_.insert(kv.first);
                continue;
            }
            if (fileFacts(folder_ / fs::u8path(kv.first)).kind != FileFacts::Missing) continue;  // a file, or not known to be gone (blocked)
            sweepEntry(e);
        }
    }
    return Status::good();
}

Status Device::reconcileHydrated() {
    if (!oo()) return Status::good();
    std::vector<DeviceId> ids{id_};
    for (const std::string &r : retiredIds()) {
        DeviceId d;
        if (deviceFromHex(r, d) && d != id_) ids.push_back(d);
    }
    struct Settled { DeviceId id; std::vector<SpareLine> lines; };
    std::vector<Settled> settled;
    bool changed = false;
    for (const DeviceId &d : ids) {
        const FreedIndexRead idx = readFreedIndex(freedIndexPath(folder_, d));
        if (!idx.readable) continue;
        std::map<std::string, const SpareLine *> newest;  // the newest line that names the path as a path of the drive
        for (const SpareLine &l : idx.lines)
            if (l.kind != 'R') newest[l.path] = &l;
        Settled st;
        st.id = d;
        for (const auto &kv : newest) {
            const SpareLine &l = *kv.second;
            if (l.kind != 'H') continue;  // (a live H line: nothing later says what became of it)
            SpareLine c;
            c.kind = 'C';
            c.atMs = clockMs();
            c.path = l.path;
            st.lines.push_back(c);
            if (snap_.files.count(l.path) || snap_.parked.count(l.path)) continue;  // (a parked entry is newer than the line: the name is left out)
            const FileFacts f = fileFacts(folder_ / fs::u8path(l.path));
            if (f.kind != FileFacts::File || f.size != l.size || f.mtimeMs != l.mtimeMs) continue;  // not placed (or a person's own file): the scan decides
            for (const HistoryEntry &h : drive_->history(l.path)) {
                if (!(h.version == l.version) || h.kind != Change::Put) continue;  // (a restore's line has the facts of the restored bytes, not of V's)
                Entry e;
                e.mtimeMs = f.mtimeMs;
                e.executable = h.executable;  // (the version's flag: a file with another flag is an edit the scan finds)
                e.version = h.version;
                e.recipe = h.recipe;
                e.recordedAtMs = 0;   // never trusted: the file is read again and compared
                e.unverified = true;  // made from a record, not from a look
                snap_.files[l.path] = std::move(e);
                changed = true;
                break;
            }
        }
        if (!st.lines.empty()) settled.push_back(std::move(st));
    }
    if (changed) {
        dirty_ = true;
        if (Status s = saveSnapshot(); !s.ok()) return s;  // (the lines stay live: the next open does it again)
        dirty_ = false;
    }
    for (const Settled &st : settled) (void)appendFreedIndex(folder_, st.id, st.lines);
    return Status::good();
}

Status Device::flushSweepFree() {
    for (auto it = sweepFree_.begin(); it != sweepFree_.end();) {  // a path that has an entry again (a pull placed it) is not freed
        if (snap_.files.count(*it)) {
            sweptEntries_.erase(*it);
            it = sweepFree_.erase(it);
        } else {
            ++it;
        }
    }
    if (sweepFree_.empty()) sweptEntries_.clear();
    if (sweepFree_.empty() || held_) return Status::good();
    if (!ownVerified_) {
        bool same = true;
        if (Status s = verifyOwnJournal(same); !s.ok()) return s;
        if (!same) {
            ownDiverged_ = cacheSuspect_ = dropSnapshot_ = true;
            return io("this computer's journal differs from its local cache");
        }
    }
    while (!sweepFree_.empty()) {
        std::vector<FreeRecord> freed;
        while (!sweepFree_.empty() && freed.size() < kFreesPerWrittenBatch) {
            freed.push_back(FreeRecord{*sweepFree_.begin()});
            sweepFree_.erase(sweepFree_.begin());
        }
        joinRoster();
        const size_t announce = std::min(unannounced_.size(), kMaxAnnouncedPacks);
        auto w = writer_->append({}, clockMs(), std::vector<Fingerprint>(unannounced_.begin(), unannounced_.begin() + std::ptrdiff_t(announce)), freed);
        if (!w.ok()) {
            for (const FreeRecord &f : freed) sweepFree_.insert(f.path);  // (the next open finds them again)
            if (w.status.code == Status::Exists) ownDiverged_ = cacheSuspect_ = true;
            return w.status;
        }
        forgetAnnounced(w.value);
        noteUnsaved(w.value);
        fold(snap_, w.value);
        for (const FreeRecord &f : freed) sweptEntries_.erase(f.path);  // (their Free is written: the snapshot below may drop the entries)
        dirty_ = true;
        addToDrive(w.value);
        readSeq_[id_] = std::max(readSeq_[id_], w.value.sequence);
        saveCache();
        if (unannouncedDirty_) saveUnannounced();
    }
    if (Status s = saveSnapshot(); !s.ok()) return s;
    dirty_ = false;
    return Status::good();
}

Status Device::refresh(bool findNew, bool ownToo, bool roster) {
    readingFirst_ = readingFirst_ || drive_->batchCount() == 0;  // C13: no batch at all when this refresh began
    Status st = refreshInner(findNew, ownToo, roster);
    settleProbation(roster && st.ok());
    bool saveIt = true;
    if (st.ok()) {
        const bool first = readingFirst_;
        readingFirst_ = false;
        if (Status f = followRenames(first); !f.ok()) {
            st = f;
            saveIt = false;  // the policy was not written: the cache stays as it was, and the pairing runs again
        }
    }
    if (saveIt) saveCache();  // what was read before a failure is as good as the rest
    if (st.ok() && ooSettle_) st = settleOo();  // a Free record of this computer's own was read now, not at open: the same step as there
    return st;
}

// The roster (roster.h): every entry added since this computer last looked, one small request per entry and
// one that finds nothing when there is none. The roster is a hint: nothing here fails a caller. A name found
// only here is on probation (see settleProbation) until its journal has been read.
void Device::readRoster() {
    if (rosterUnusable_) return;
    for (size_t n = 0; n < kRosterEntriesPerRefresh; ++n) {
        if (rosterNext_ > kRosterMaxEntries) {
            rosterUnusable_ = true;
            return;
        }
        auto got = store_->getRange(rosterKey(rosterNext_), 0, kMaxRosterObjectBytes + 1);
        // "Not there", or Amazon's 403 for a key that is not there when the access key may not list.
        if (got.status.code == Status::NotFound || got.status.code == Status::AccessRefused) {
            rosterFailStreak_ = 0;
            return;
        }
        if (!got.ok()) {
            // Keep the place and ask again at the next poll; an entry that never reads is given up on.
            if (++rosterFailStreak_ >= kRosterReadTries) {
                rosterFailStreak_ = 0;
                ++rosterNext_;
            }
            return;
        }
        rosterFailStreak_ = 0;
        const uint64_t number = rosterNext_++;
        if (got.value.size() > kMaxRosterObjectBytes) continue;
        auto d = decodeRosterEntry(got.value, number, crypto());
        if (!d.ok()) continue;  // damaged: the list of the journal folders finds that computer
        if (d.value == id_) {
            rosterHasSelf_ = true;
            readSeq_.emplace(d.value, 0);
        } else if (!readSeq_.count(d.value) && !probation_.count(d.value)) {
            probation_.emplace(d.value, kRosterProbationAsks);
        }
    }
}

// Names that only the roster gave are asked for a journal along with the known computers; one whose journal
// has been read is known from then on (and counts as found), one that has none is asked again on the next
// few polls, then dropped and never saved: only the list can bring it back. `asked`: the read finished.
void Device::settleProbation(bool asked) {
    for (auto it = probation_.begin(); it != probation_.end();) {
        auto rs = readSeq_.find(it->first);
        if (rs == readSeq_.end()) { ++it; continue; }  // not put to the question this time
        if (rs->second > 0 || damaged_.count(it->first)) {
            ++devicesFound_;
            it = probation_.erase(it);
            continue;
        }
        readSeq_.erase(rs);
        if (asked && --it->second == 0) it = probation_.erase(it);
        else ++it;
    }
}

// Puts this computer in the roster, before its first batch of this run: at the next free number, never over
// another's. Whatever goes wrong, the batch is still written: a roster that cannot be kept up costs the others a
// list. A write the service refuses for good (access refused) turns the roster off for the run; a temporary failure
// (a lost connection, a time-out, an I/O error, the service unavailable) leaves it on and the join is tried again at
// the next publish, once per publish. A join that cannot find a free number is not tried again in this run.
void Device::joinRoster() {
    if (rosterHasSelf_ || rosterUnusable_ || rosterJoinGaveUp_ || rosterJoinTried_) return;
    for (int tries = 0; tries < 16; ++tries) {
        readRoster();
        if (rosterHasSelf_ || rosterUnusable_) return;
        if (rosterFailStreak_ > 0) return;  // the end of the roster is not known: ask again at the next batch
        const uint64_t number = rosterNext_;
        Status s = store_->putIfAbsent(rosterKey(number), encodeRosterEntry(id_, number, crypto()));
        if (s.ok()) {
            rosterHasSelf_ = true;
            rosterNext_ = number + 1;
            return;
        }
        if (s.code != Status::Exists) {
            rosterJoinTried_ = true;
            const bool temporary = s.code == Status::IoError || s.code == Status::Unavailable || s.code == Status::Paused;
            if (!temporary) rosterUnusable_ = true;
            return;
        }
    }
    rosterJoinGaveUp_ = true;
}

Result<RetentionState> Device::retention() {
    Result<RetentionState> r;
    if (!opened_ || !drive_) {
        r.status = open();
        if (!r.ok()) return r;
    }
    auto set = readPolicies(*store_, crypto());
    if (!set.ok()) { r.status = set.status; return r; }
    auto now = store_->serviceTime();
    if (!now.ok()) { r.status = now.status; return r; }
    // A policy that cannot be read does not fail the call: the state says so (Forever is in effect, nothing is shortened) and a
    // change of the setting is still possible.
    r.value = retentionState(set.value.entries, now.value, set.value.unreadable);
    policyEntries_ = set.value.entries;
    policyUnreadable_ = set.value.unreadable;
    policyKnown_ = true;
    noteRetention(r.value);
    return r;
}

Result<Device::CleanupReport> Device::cleanupReport(bool listAfterWriteProven) {
    Result<CleanupReport> r;
    if (!opened_ || !drive_) {
        r.status = open();
        if (!r.ok()) return r;
    }
    GatherOptions o;
    o.self = id_;
    o.localNow = clockMs() / 1000;
    o.listAfterWriteProven = listAfterWriteProven || listProven_.load();
    o.packCache = packCache();
    auto in = gatherPlanInput(*store_, crypto(), o);
    if (!in.ok()) { r.status = in.status; return r; }
    {   // (the last run's fields)
        loadCleanupLast();
        CleanupReport &last = cleanupLast_;
        r.value.lastCheckedAt = last.lastCheckedAt;
        r.value.lastOutcome = last.lastOutcome;
        r.value.lastRunAt = last.lastRunAt;
        r.value.lastMoved = last.lastMoved;
        r.value.lastEmptied = last.lastEmptied;
        r.value.lastPruned = last.lastPruned;
        r.value.lastRestored = last.lastRestored;
        r.value.lastPolicyWait = last.lastPolicyWait;
        r.value.lastRefused = last.lastRefused;
        r.value.lastRefusal = last.lastRefusal;
        r.value.lastUnchanged = last.lastUnchanged;
    }
    r.value.listProven = listAfterWriteProven || listProven_.load();
    r.value.listAnswered = listAnswered_.load();
    r.value.figures = dryRun(in.value);
    const PlanResult p = plan(in.value);
    if (const Refused *x = std::get_if<Refused>(&p)) {
        r.value.refused = true;
        r.value.refusal = *x;
        r.value.aboutThisComputer = x->hasDevice && x->device == id_;
    } else {
        r.value.planPacks = std::get<Plan>(p).packs.size();
    }
    return r;
}

// ---- the cleanup run (cleaner.h): the sync runner's call

namespace {
std::string readSmall(const fs::path &p) {
    Bytes raw;
    if (!readWhole(p, raw) || raw.size() > 64) return std::string();
    return std::string(raw.begin(), raw.end());
}
}  // namespace

uint64_t Device::readIntentCounter() const {
    const std::string t = readSmall(state_ / "intent-counter");
    if (t.empty() || t.size() > 19 || t.find_first_not_of("0123456789") != std::string::npos) return 0;   // (the bucket and trash/ say the rest)
    return std::stoull(t);
}

bool Device::writeIntentCounter(uint64_t n) {
    std::error_code ec;
    fs::create_directories(state_, ec);
    const std::string t = std::to_string(n);
    return writeAtomic(state_ / "intent-counter", Bytes(t.begin(), t.end())).ok();
}

// A hash of what the next run would read first: every journal key, every pack key, every policy key, each with its LastModified. Lists only
// (a page per 1000 keys and one more to end each listing).
Status Device::cleanupIdleFingerprint(Fingerprint &fp) {
    Bytes all;
    for (const char *prefix : {"journal/", "packs/", "policy/"}) {
        all.insert(all.end(), prefix, prefix + std::strlen(prefix));
        std::string cursor;
        for (;;) {
            if (pause_.load()) return Status::error(Status::Paused, "stopped");   // (a stop or a task waiting: after each page)
            auto l = store_->listTimed(prefix, cursor, 1000);
            if (!l.ok()) return l.status;
            if (l.value.empty()) break;
            for (const ListedObject &o : l.value) {
                all.insert(all.end(), o.key.begin(), o.key.end());
                put64(all, uint64_t(o.modified));
            }
            cursor = l.value.back().key;
        }
        all.push_back(0);
    }
    fp = fingerprint(all.data(), all.size());
    return Status::good();
}

bool Device::cleanupIdleMarked(const Fingerprint &fp) {
    Bytes raw;
    if (!readWhole(state_ / "cleanup-idle", raw) || raw.size() != 8 + 8 + 32 + 32 || !checksumOk(raw) || std::memcmp(raw.data(), kCleanIdleMagic, 8) != 0)
        return false;
    int64_t at = 0;
    for (int i = 0; i < 8; ++i) at |= int64_t(raw[8 + size_t(i)]) << (8 * i);
    const int64_t now = clockMs() / 1000;
    if (now < at || now - at > kCleanupIdleMaxSeconds) return false;
    return std::memcmp(raw.data() + 16, fp.data(), 32) == 0;
}

void Device::cleanupIdleMark(const Fingerprint &fp) {
    Bytes o(kCleanIdleMagic, kCleanIdleMagic + 8);
    put64(o, uint64_t(clockMs() / 1000));
    o.insert(o.end(), fp.begin(), fp.end());
    std::error_code ec;
    fs::create_directories(state_, ec);
    (void)writeAtomic(state_ / "cleanup-idle", withChecksum(std::move(o)));
}

PackIndexCache *Device::packCache() {
    if (!packCache_) packCache_.reset(new PackIndexCache((state_ / "cache" / "clean-packs").string()));
    return packCache_.get();
}

// state/cleanup-last: the last real run on this computer, so the report is the same after a restart.
void Device::loadCleanupLast() {
    if (cleanupLastLoaded_) return;
    cleanupLastLoaded_ = true;
    Bytes raw;
    if (!readWhole(state_ / "cleanup-last", raw) || raw.size() < 8 + 9 * 8 + 32 || !checksumOk(raw) || std::memcmp(raw.data(), kCleanLastMagic, 8) != 0) return;
    size_t at = 8;
    auto u64 = [&] {
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= uint64_t(raw[at + size_t(i)]) << (8 * i);
        at += 8;
        return v;
    };
    CleanupReport c;
    c.lastRunAt = int64_t(u64());
    c.lastCheckedAt = int64_t(u64());
    const uint64_t outcome = u64();
    c.lastMoved = size_t(u64());
    c.lastEmptied = size_t(u64());
    c.lastPruned = size_t(u64());
    c.lastRestored = size_t(u64());
    c.lastUnchanged = u64() != 0;
    const uint64_t why = u64();
    if (outcome > uint64_t(CleanupReport::LastRun::Failed)) return;
    c.lastOutcome = static_cast<CleanupReport::LastRun>(outcome);
    c.lastPolicyWait = c.lastOutcome == CleanupReport::LastRun::PolicyWait;
    c.lastRefused = c.lastOutcome == CleanupReport::LastRun::Refused;
    if (c.lastRefused) c.lastRefusal.why = static_cast<Why>(why);
    if (raw.size() > 8 + 9 * 8 + 32) {   // (a file from before the sentence was kept ends here)
        if (raw.size() < 8 + 9 * 8 + 8 + 32) return;
        const uint64_t n = u64();
        if (n > kMaxReasonBytes || at + n + 32 != raw.size()) return;
        if (c.lastRefused) c.lastRefusal.reason.assign(raw.begin() + long(at), raw.begin() + long(at + n));
    }
    cleanupLast_ = c;
}

void Device::saveCleanupLast() {
    const CleanupReport &c = cleanupLast_;
    Bytes o(kCleanLastMagic, kCleanLastMagic + 8);
    put64(o, uint64_t(c.lastRunAt));
    put64(o, uint64_t(c.lastCheckedAt));
    put64(o, uint64_t(c.lastOutcome));
    put64(o, c.lastMoved);
    put64(o, c.lastEmptied);
    put64(o, c.lastPruned);
    put64(o, c.lastRestored);
    put64(o, c.lastUnchanged ? 1 : 0);
    put64(o, uint64_t(c.lastRefusal.why));
    const std::string reason = c.lastOutcome == CleanupReport::LastRun::Refused ? c.lastRefusal.reason.substr(0, kMaxReasonBytes) : std::string();
    put64(o, reason.size());   // the refusal's own sentence, so the report says it after a restart too
    o.insert(o.end(), reason.begin(), reason.end());
    std::error_code ec;
    fs::create_directories(state_, ec);
    (void)writeAtomic(state_ / "cleanup-last", withChecksum(std::move(o)));
}

Status Device::runCleanup() {
    if (!opened_ || !drive_ || !gcSeen_ || !policyKnown_) return Status::good();
    (void)probeListIfNeeded();
    // The setting in effect, from the last read of policy/ and this computer's clock (the plan itself uses the service's time): Forever, or a
    // policy that cannot be read, and nothing is done and nothing asked.
    if (retentionState(policyEntries_, clockMs() / 1000, policyUnreadable_).effectiveDays == kForeverDays) return Status::good();
    // Until the bucket test has shown list-after-write, every plan is refused (ListNotProven; the person's check says so): nothing is read.
    const bool proven = listProven_.load();
    if (!proven || pause_.load()) return Status::good();
    const int64_t mono = monoNowMs();
    if (cleanupAtMs_ >= 0 && mono >= cleanupAtMs_ && mono - cleanupAtMs_ < kCleanupEveryMs) return Status::good();
    loadCleanupLast();
    const int64_t before = cleanupAtMs_;
    cleanupAtMs_ = mono;
    // A stop or a waiting task sets the pause flag while this runs; it was clear when this began, and the runner keeps its own record of
    // what the person asked, so it is left clear (the next walk is not a wasted Paused).
    struct ClearPause {
        std::atomic<bool> &p;
        ~ClearPause() { p = false; }
    } clearPause{pause_};
    CleanupReport last;
    last.lastRunAt = clockMs() / 1000;
    last.lastCheckedAt = last.lastRunAt;
    using LR = CleanupReport::LastRun;
    auto stopped = [&] {
        cleanupAtMs_ = before;   // not finished: the next cycle goes on
        return Status::good();
    };
    auto failed = [&](const Status &s) {
        if (s.code == Status::Paused || pause_.load()) return stopped();
        // 1 minute, then 2, 4, 8 ... up to the 6 hours between runs
        ++cleanupRetries_;
        int64_t wait = kCleanupRetryMs;
        for (int i = 1; i < cleanupRetries_ && wait < kCleanupEveryMs; ++i) wait *= 2;
        cleanupAtMs_ = mono - kCleanupEveryMs + std::min(wait, kCleanupEveryMs);
        last.lastOutcome = LR::Failed;
        cleanupLast_ = last;
        saveCleanupLast();
        return s;
    };

    Fingerprint fp{};
    if (Status s = cleanupIdleFingerprint(fp); !s.ok()) return failed(s);
    if (cleanupIdleMarked(fp)) {
        cleanupRetries_ = 0;
        cleanupLast_.lastUnchanged = true;   // (a look, not a run: the last run's numbers stay)
        cleanupLast_.lastCheckedAt = last.lastCheckedAt;
        saveCleanupLast();
        return Status::good();
    }
    if (pause_.load()) return stopped();

    PackIndexCache *cache = packCache();
    if (!cleaner_ || cleanerProven_ != proven) {
        cleanerProven_ = proven;
        CleanerConfig cc;
        cc.listAfterWriteProven = proven;
        cc.store = store_.get();
        cc.crypto = crypto();
        cc.self = id_;
        cc.localClock = [this] { return clockMs() / 1000; };
        cc.settleOwn = [this] {
            if (!settleGcPending(nullptr).ok()) return false;
            return gcPending_.empty() && unannounced_.empty();
        };
        cc.readIntentCounter = [this] { return readIntentCounter(); };
        cc.writeIntentCounter = [this](uint64_t n) { return writeIntentCounter(n); };
        cc.packCache = cache;
        auto stop = [this] { return pause_.load(); };
        cc.stop = stop;
        cc.hooks.stopAfterIntent = cc.hooks.stopAfterCopy = cc.hooks.stopAfterVerify = cc.hooks.stopAfterRemove = stop;
        cc.hooks.stopAfterLook = cc.hooks.stopAfterRecheck = stop;
        cleaner_.reset(new Cleaner(std::move(cc)));
    }
    const CleanerReport cr = cleaner_->run();
    using CO = CleanerReport::Outcome;
    last.lastMoved = cr.removed;
    last.lastPruned = cr.pruned;
    last.lastPolicyWait = cr.outcome == CO::PolicyWait;
    last.lastRefused = cr.outcome == CO::Refused && cr.isRefused;
    last.lastRefusal = cr.refused;
    last.lastOutcome = last.lastPolicyWait ? LR::PolicyWait : last.lastRefused ? LR::Refused
                       : (cr.outcome == CO::Waiting || cr.outcome == CO::NotSettled) ? LR::Waiting : LR::Done;
    if (cr.outcome == CO::Stopped || pause_.load()) return stopped();   // (not a run that ended: the numbers wait for the one that does)
    if (cr.outcome == CO::Failed) return failed(cr.status);

    SweepConfig sc;
    sc.store = store_.get();
    sc.crypto = crypto();
    sc.self = id_;
    sc.localClock = [this] { return clockMs() / 1000; };
    sc.listAfterWriteProven = proven;
    sc.seenPath = (state_ / "trash-seen").string();
    sc.packCache = cache;
    sc.stop = [this] { return pause_.load(); };
    Sweeper sweeper(std::move(sc));
    const SweepReport sr = sweeper.run();
    last.lastEmptied = sr.removed;
    last.lastRestored = sr.restored;
    if (sr.outcome == SweepReport::Outcome::Refused && sr.isRefused && !last.lastRefused) {
        last.lastRefused = true;
        last.lastRefusal = sr.refused;
        last.lastOutcome = LR::Refused;
    }
    if (sr.stopped || pause_.load()) return stopped();
    if (sr.outcome == SweepReport::Outcome::Failed) return failed(sr.status);
    cleanupRetries_ = 0;
    cleanupLast_ = last;
    saveCleanupLast();
    if (cr.outcome == CO::Idle && sr.outcome == SweepReport::Outcome::Idle) cleanupIdleMark(fp);
    return Status::good();
}

Status Device::retireComputer(const DeviceId &other) {
    if (other == id_) return Status::error(Status::BadArgument, "this computer cannot retire itself");
    JournalReader reader(*store_, crypto());
    // The last batch that can be read: the readable ones before a damaged one or a gap.
    auto got = reader.readAfter(other, 0);
    if (!got.ok() && got.status.code != Status::Corrupt) return got.status;
    auto now = store_->serviceTime();
    if (!now.ok()) return now.status;
    return jd::retireComputer(*store_, crypto(), other, got.value.size(), now.value);
}

Status Device::setRetention(uint64_t days, uint64_t seenDays, bool *changedElsewhere) {
    if (changedElsewhere) *changedElsewhere = false;
    if (days == 0) return Status::error(Status::BadArgument, "a retention of zero days");
    auto now = retention();
    if (!now.ok()) return now.status;
    // The person chose against what the window showed: if the drive's setting is another one now, the choice was made on a
    // wrong picture (a shorter one would have skipped its question), so nothing is written.
    if (now.value.chosenDays != seenDays) {
        if (changedElsewhere) *changedElsewhere = true;
        return Status::error(Status::BadArgument, "the setting was changed on another computer");
    }
    if (now.value.chosenDays == days) return Status::good();
    return writePolicy(*store_, crypto(), id_, days).status;
}

Status Device::undoRetention(const DeviceId &newestDevice, uint64_t newestNumber, bool *changedElsewhere) {
    if (changedElsewhere) *changedElsewhere = false;
    auto now = retention();
    if (!now.ok()) return now.status;
    if (now.value.newestDevice != newestDevice || now.value.newestNumber != newestNumber) {
        if (changedElsewhere) *changedElsewhere = true;
        return Status::error(Status::BadArgument, "the setting was changed on another computer");
    }
    if (!now.value.canUndo) return Status::error(Status::BadArgument, "no shorter setting is waiting");
    return writePolicy(*store_, crypto(), id_, now.value.previousDays).status;
}

Status Device::refreshInner(bool findNew, bool ownToo, bool roster) {
    JournalReader reader(*store_, crypto(), &probeMemory_);
    if (findNew) {
        auto devs = reader.devices();
        if (!devs.ok()) return devs.status;
        for (const DeviceId &d : devs.value) {
            probation_.erase(d);  // its journal is there: no longer a name on trust
            if (readSeq_.emplace(d, 0).second && d != id_) ++devicesFound_;
        }
    }
    if (roster) {
        readRoster();
        for (const auto &p : probation_) readSeq_.emplace(p.first, 0);
    }
    // Each known computer is asked for its next batch by name: one small request when there is none.
    JournalReader strict(*store_, crypto());  // no memory: a refused batch is checked with a list every time
    std::set<std::string> retired;            // this computer's own given-up ids are not another computer (read once, only if a rename could be followed)
    bool retiredRead = false;
    const auto ofOthers = [&](const DeviceId &d) {
        if (d == id_) return false;
        if (!retiredRead) {
            retired = retiredIds();
            retiredRead = true;
        }
        return retired.count(toHex(d)) == 0;
    };
    for (auto &known : readSeq_) {
        const DeviceId &d = known.first;
        if (d == id_ && !ownToo) continue;
        uint64_t &seq = known.second;
        JournalReader *rd = &reader;
        // Where "403" has been taken to mean "not there", the searches double as a check that it still does:
        // a batch that a list shows and a get refuses is an error, not "nothing new".
        bool verify = findNew && probeMemory_.forbiddenMeansMissing && !probation_.count(d);
        for (bool again = true; again;) {
            again = false;
            for (;;) {
                std::string damagedKey;
                auto got = rd->readAfter(d, seq, 256, &damagedKey);
                const size_t n = got.value.size();
                for (Batch &b : got.value) {
                    const uint64_t batchSeq = b.sequence;
                    seq = std::max(seq, b.sequence);
                    writer_->observe(b.lamport);
                    if (d != id_) ++batchesReadOfOthers_;
                    noteUnsaved(b);
                    noteAnnounced(b);
                    noteFreed(b);
                    if (d == id_) {
                        forgetAnnounced(b);
                        if (b.sequence > snap_.lastSequence) {  // written after the snapshot was saved
                            fold(snap_, b, true);
                            dirty_ = true;
                            for (const Change &c : b.changes)
                                if (c.kind == Change::Put && !c.base.none()) keepCandidates_.push_back({c.path, c.base});
                        }
                    }
                    if (addToDrive(std::move(b)) && options_.folderChoice && !firstReadOf_.count(d) && ofOthers(d)) refreshNew_.push_back({d, batchSeq});
                }
                if (!got.ok()) {
                    if (damagedKey.empty()) return got.status;  // the store failed
                    // One damaged object stops the reading of this device only: its
                    // later batches wait, as for a gap, and the others go on.
                    damaged_[d] = damagedKey;
                    break;
                }
                damaged_.erase(d);
                if (n < 256) break;
            }
            if (verify && !damaged_.count(d)) {
                verify = false;
                auto l = store_->list(journalPrefix(d), seq == 0 ? std::string() : journalKey(d, seq), 1);
                if (!l.ok()) return l.status;
                if (!l.value.empty() && l.value[0] == journalKey(d, seq + 1)) {
                    rd = &strict;  // there: read it for real (it may only have arrived a moment ago)
                    again = true;
                }
            }
        }
    }
    return Status::good();
}

// True if this computer still has something under the old folder of a followed rename that the rename did not carry (it is not at the new
// folder on the drive): a file on the disk, an entry of the index, or one the sweep freed. Then the old rule stays beside the new one.
bool Device::heldBeyondRename(const RenamePair &p, const State &state) {
    const std::string under = p.from + "/";
    const auto carried = [&](const std::string &path) { return state.files.count(p.to + "/" + path.substr(under.size())) != 0; };
    const auto scan = [&](const std::map<std::string, Entry> &entries) {
        for (auto it = entries.lower_bound(under); it != entries.end() && it->first.compare(0, under.size(), under) == 0; ++it)
            if (!carried(it->first)) return true;
        return false;
    };
    if (scan(snap_.files) || scan(sweptEntries_)) return true;
    std::error_code ec;
    if (!fs::is_directory(folder_ / fs::u8path(p.from), ec)) return false;
    size_t seen = 0;
    for (fs::recursive_directory_iterator it(folder_ / fs::u8path(p.from), fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_directory(ec)) continue;
        if (++seen > kRenameHeldScan) return true;  // (a folder this big is not worth finding out: keeping the rule loses nothing)
        std::string rel = it->path().lexically_relative(folder_).generic_u8string();
        if (!carried(rel)) return true;
    }
    return bool(ec);
}

// Design 7, "Own renames" (R7-5; plan C1-C3, C6): a rename this computer made itself never turns a kept folder off, and follows the person's rules.
// O is the topmost folder that is no longer there and held the gone files (`goneFiles`, and the entries the unsure sweep took this walk), N the topmost
// folder of a put or an unreadable name that had no drive file before; a pair needs one name at the same relative path. The rule moves as another
// computer's rename moves it (withRenameFollowed: the rules at and below O, C4's keep and off) when the evidence is strong (at least half of O's files
// came back at N with the same bytes or unreadable, and N holds nothing else), and on weaker evidence only where O is kept and N would be off. Nothing is
// written for a pair that renameBlocked (N has a rule of its own: it follows its place, C2) or that was written before (N then has a rule: a crash
// between this write and the Delete runs the walk again). C3: O's rule stays beside N's when the drive or this computer holds files under O that
// the rename did not carry. Written before any Delete or Put of this walk; no Delete or Put is changed by it.
Status Device::ownRenameRule(const std::vector<std::string> &goneFiles, const std::vector<Change> &puts, const std::set<std::string> &skippedNames,
                             const std::unordered_set<std::string> &dirs, const State &drive) {
    if (!options_.folderChoice || !oo() || policyLost_) return Status::good();
    if (puts.empty() && skippedNames.empty()) return Status::good();
    std::map<std::string, const Recipe *> gone;  // path -> the recipe this computer had for it
    for (const std::string &p : goneFiles) {
        auto at = snap_.files.find(p);
        if (at != snap_.files.end()) gone.emplace(p, &at->second.recipe);
    }
    for (const auto &kv : sweptEntries_)
        if (!snap_.files.count(kv.first)) gone.emplace(kv.first, &kv.second.recipe);
    if (gone.empty()) return Status::good();
    const auto parentOf = [](const std::string &p) { const size_t at = p.rfind('/'); return at == std::string::npos ? std::string() : p.substr(0, at); };
    const auto isUnder = [](const std::string &p, const std::string &f) { return p.size() > f.size() && p.compare(0, f.size(), f) == 0 && p[f.size()] == '/'; };
    // O of a gone file: the topmost folder above it that is not on the disk now ("" if its own folder is).
    std::map<std::string, std::string> topOf;
    const auto topGone = [&](const std::string &file) {
        const std::string parent = parentOf(file);
        auto hit = topOf.find(parent);
        if (hit != topOf.end()) return hit->second;
        std::string top;
        for (std::string f = parent; !f.empty() && !dirs.count(f); f = parentOf(f)) top = f;
        topOf.emplace(parent, top);
        return top;
    };
    std::map<std::string, std::map<std::string, const Recipe *>> goneByO;  // O -> relative path -> recipe
    std::unordered_map<std::string, std::vector<std::string>> osOfRel;      // relative path -> the Os that lost it
    for (const auto &kv : gone) {
        const std::string o = topGone(kv.first);
        if (o.empty()) continue;
        const std::string rel = kv.first.substr(o.size() + 1);
        goneByO[o].emplace(rel, kv.second);
        osOfRel[rel].push_back(o);
    }
    if (goneByO.empty()) return Status::good();
    // N of a name: the topmost folder above it under which the drive has no file ("" if every folder above it has one).
    const auto topNew = [&](const std::string &file) {
        std::string f;
        for (size_t at = file.find('/'); at != std::string::npos; at = file.find('/', at + 1)) {
            f = file.substr(0, at);
            auto it = drive.files.lower_bound(f + "/");
            if (it == drive.files.end() || it->first.compare(0, f.size() + 1, f + "/") != 0) return f;
        }
        return std::string();
    };
    struct Arrival { std::string rel; const Recipe *recipe; };  // a put (its recipe) or an unreadable name (none)
    // The folder N of a pair may be the new folder itself or any folder below it down to the name's parent (Docs moved to Archive/Docs: the topmost
    // new folder is Archive, the pair is at Archive/Docs): each of them gets the name, with its path relative to that folder.
    std::map<std::string, std::vector<Arrival>> arrivals;  // candidate N -> what came
    const auto arrive = [&](const std::string &path, const Recipe *recipe) {
        const std::string top = topNew(path);
        if (top.empty()) return;
        for (size_t at = top.size(); at != std::string::npos; at = path.find('/', at + 1)) arrivals[path.substr(0, at)].push_back({path.substr(at + 1), recipe});
    };
    for (const Change &c : puts) arrive(c.path, &c.recipe);
    for (const std::string &p : skippedNames) arrive(p, nullptr);
    if (arrivals.empty()) return Status::good();
    // A file the Leave Out list keeps out of the walk is no put and no unreadable name, yet it is a stranger under N.
    const auto leftOutUnder = [&](const std::string &n) {
        std::error_code ec;
        size_t seen = 0;
        for (fs::recursive_directory_iterator it(folder_ / fs::u8path(n), fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
            if (it->is_directory(ec)) continue;
            if (++seen > kRenameHeldScan) return true;
            if (leaveOut()->matchesPath(it->path().lexically_relative(folder_).generic_u8string())) return true;
        }
        return bool(ec);
    };
    std::set<std::string> pairedO, pairedN;
    FolderPolicy next = policy_;
    size_t pairs = 0;
    for (const auto &an : arrivals) {  // (shorter folders first: the topmost match of an O is its pair)
        const std::string &n = an.first;
        bool insidePair = false;
        for (const std::string &q : pairedN) insidePair = insidePair || isUnder(n, q);
        if (insidePair) continue;
        size_t entriesUnder = 0;  // names of this computer's own record already under N: nothing of O's
        for (auto it = snap_.files.lower_bound(n + "/"); it != snap_.files.end() && isUnder(it->first, n); ++it) ++entriesUnder;
        std::set<std::string> os;
        for (const Arrival &a : an.second) {
            auto at = osOfRel.find(a.rel);
            if (at != osOfRel.end()) os.insert(at->second.begin(), at->second.end());
        }
        for (const std::string &o : os) {
            if (o == n || isUnder(n, o) || isUnder(o, n) || pairedO.count(o)) continue;
            if (++pairs > kOwnRenameMaxPairs) break;
            const auto &lost = goneByO[o];
            size_t byPath = 0, byRecipe = 0;
            for (const Arrival &a : an.second) {
                auto g = lost.find(a.rel);
                if (g == lost.end()) continue;
                ++byPath;
                if (a.recipe && sameRecipe(*a.recipe, *g->second)) ++byRecipe;  // (a name that could not be read matches by path only)
            }
            if (byPath == 0) continue;
            const bool strong = byRecipe > 0 && 2 * byRecipe >= lost.size() && byPath == an.second.size() && entriesUnder == 0 && !leftOutUnder(n);
            const bool keepFollows = next.ruleFor(o, true) == FolderRule::Keep && next.ruleFor(n, true) == FolderRule::Off;
            if (!strong && !keepFollows) continue;
            bool keepOld = false;  // C3: the drive, or this computer, still has something under O that the rename did not carry
            for (auto it = drive.files.lower_bound(o + "/"); !keepOld && it != drive.files.end() && isUnder(it->first, o); ++it) keepOld = !gone.count(it->first);
            for (auto it = snap_.files.lower_bound(o + "/"); !keepOld && it != snap_.files.end() && isUnder(it->first, o); ++it) keepOld = !gone.count(it->first);
            next = next.withRenameFollowed(o, n, keepOld);
            pairedO.insert(o);
            pairedN.insert(n);
        }
    }
    if (next == policy_ || !next.valid()) return Status::good();
    if (Status st = writeFolderPolicy(next); !st.ok()) return st;
    if (hooks.afterOwnRulePair) hooks.afterOwnRulePair();
    return Status::good();
}

Status Device::followRenames(bool firstRead) {
    if (refreshNew_.empty()) return Status::good();
    if (firstRead || !options_.folderChoice || !oo() || policyLost_) {
        refreshNew_.clear();
        return Status::good();
    }
    std::set<std::pair<DeviceId, uint64_t>> wanted(refreshNew_.begin(), refreshNew_.end());
    std::set<DeviceId> devices;
    for (const auto &w : wanted) devices.insert(w.first);
    std::vector<std::shared_ptr<const Batch>> fresh, earlier;
    const auto &all = drive_->batches();
    for (size_t i = all.size(), seen = 0; i > 0 && seen < kRenamePairScanBatches; --i, ++seen) {
        const auto &b = all[i - 1];
        if (wanted.count({b->device, b->sequence})) fresh.push_back(b);
        else if (devices.count(b->device)) earlier.push_back(b);
    }
    const State &state = currentState();
    const std::vector<RenamePair> pairs = findRenamePairs(fresh, earlier, state, *drive_, false);
    FolderPolicy next = policy_;
    for (const RenamePair &p : pairs) {
        // C3: the old folder's rules stay if the drive still has files under it (pairing says none do; this is the lead's rule, kept in case)
        auto at = state.files.lower_bound(p.from + "/");
        const bool keepOld = at != state.files.end() && at->first.size() > p.from.size() && at->first.compare(0, p.from.size() + 1, p.from + "/") == 0;
        next = next.withRenameFollowed(p.from, p.to, keepOld || heldBeyondRename(p, state));  // C4 in it; a pair seen before changes nothing
    }
    if (next != policy_ && next.valid()) {
        if (Status st = writeFolderPolicy(next); !st.ok()) return st;
        if (hooks.afterRulePair) hooks.afterRulePair();
    }
    refreshNew_.clear();
    return Status::good();
}

std::vector<std::string> Device::damagedKeys() const {
    std::vector<std::string> keys;
    for (const auto &kv : damaged_) keys.push_back(kv.second);
    return keys;
}

// The only ways the in-memory drive state changes (drive_ and stateStale_ are touched nowhere else), so that the
// generation the History page watches cannot miss one.
bool Device::addToDrive(Batch b) {
    const bool added = drive_->addBatch(std::move(b));
    if (added) markDriveChanged();
    return added;
}

void Device::resetDrive() {
    drive_.reset(new DriveState);
    markDriveChanged();
}

void Device::markDriveChanged() {
    stateStale_ = true;
    driveGeneration_.fetch_add(1);
}

const State &Device::currentState() {
    if (stateStale_) {
        state_cache_ = drive_->state();
        stateStale_ = false;
    }
    return state_cache_;
}

Result<PublishSummary> Device::publish(const std::set<std::string> &leaveOut) {
    Result<PublishSummary> r;
    const uint64_t req0 = store_->requests, put0 = store_->bytesPut, resc0 = store_->rescues();
    killed_ = false;
    rosterJoinTried_ = false;
    bool rebuilt = false;
    Status st;
    beginProgress(1);
    for (int attempt = 0; attempt < 2; ++attempt) {
        r.value = PublishSummary();
        ownDiverged_ = false;
        st = opened_ ? Status::good() : open();
        if (st.ok()) st = ensurePolicyFresh();
        if (st.ok()) st = publishInner(r.value, leaveOut);
        // After any failure the next call starts again from the disk and the
        // journal: a request that failed may still have done its work.
        if (!st.ok()) opened_ = false;
        // This computer's journal and its cache disagree: once more, reading everything from the bucket.
        if (!ownDiverged_ || attempt == 1) break;
        rebuilt = true;
    }
    if (!killed_) {
        saveBadList();
        savePackIndex();
    }
    if (st.ok()) maybeWriteCheckpoint(r.value.checkpointsWritten, r.value.checkpointsTooLarge);
    r.value.cacheRebuilt = rebuilt;
    r.value.storeRequests = store_->requests - req0;
    r.value.rescues = store_->rescues() - resc0;
    r.value.damagedJournalKeys = damagedKeys();
    r.value.bytesUploaded = store_->bytesPut - put0;
    pause_ = false;
    progress_.phase = 0;
    progress_.setCurrentFile(std::string());
    if (st.ok() && r.value.batchesWritten > 0) schedule_.localChange(clockMs());
    r.status = st;
    return r;
}

Result<PollSummary> Device::poll(bool findNewDevices) {
    Result<PollSummary> r;
    const uint64_t req0 = store_->requests;
    const uint64_t batches0 = batchesReadOfOthers_, devices0 = devicesFound_;
    const bool justOpened = !opened_;
    // A start reads the whole drive, and looks for computers: that is its poll.
    Status st = opened_ ? Status::good() : open();
    if (st.ok() && !justOpened) st = refresh(findNewDevices, false);
    if (!st.ok()) opened_ = false;
    r.value.listed = findNewDevices || justOpened;
    r.value.newBatches = batchesReadOfOthers_ - batches0;
    r.value.newDevices = devicesFound_ - devices0;
    r.value.somethingNew = st.ok() && (r.value.newBatches > 0 || r.value.newDevices > 0);
    const int64_t now = clockMs();
    if (st.ok()) {
        schedule_.polled(now, r.value.somethingNew, r.value.listed);
        r.value.nextPollAtMs = schedule_.nextPollAtMs();
        r.value.nextPollFindsDevices = schedule_.findDevicesDue(r.value.nextPollAtMs);
    } else {
        r.value.nextPollAtMs = now + kPollActiveMs;  // try again soon
    }
    // What was found is in the drive's state; the next pull applies it without asking again.
    if (st.ok() && r.value.somethingNew) pollFound_ = true;
    r.value.storeRequests = store_->requests - req0;
    r.value.damagedJournalKeys = damagedKeys();
    r.status = st;
    return r;
}

Result<SyncSummary> Device::sync() {
    Result<SyncSummary> r;
    auto p = publish();
    r.value.published = p.value;
    if (!p.ok()) { r.status = p.status; return r; }
    auto g = pull();
    r.value.pulled = g.value;
    r.status = g.status;
    return r;
}

Result<VerifySummary> Device::verify() {
    Result<VerifySummary> r;
    const uint64_t req0 = store_->requests;
    // A check of the drive trusts nothing local: every journal is read again, and the pack index is rebuilt below.
    cacheSuspect_ = true;
    opened_ = false;
    Status st = open();
    if (st.ok()) st = verifyInner(r.value);
    if (st.ok()) st = verifyCheckpoint(r.value);
    if (!st.ok()) opened_ = false;
    saveBadList();
    savePackIndex();
    r.value.storeRequests = store_->requests - req0;
    r.status = st;
    return r;
}

Status Device::verifyCheckpoint(VerifySummary &sum) {
    std::vector<std::string> names;
    if (!listCheckpoints(names)) return io("cannot list the checkpoints");
    if (names.empty()) return Status::good();
    const std::string &key = names.back();
    ++sum.checkpointsChecked;
    auto mismatch = [&](uint64_t &counter, const std::string &what) {
        ++counter;
        ++sum.checkpointMismatches;
        sum.checkpointDetail = what + " (checkpoint " + key + ", on " + name_ + ", " + std::to_string(names.size()) + " listed)";
    };
    auto got = store_->getRange(key, 0, checkpointByteLimit() + 1);
    if (got.status.code == Status::NotFound) { mismatch(sum.checkpointGone, "the newest listed checkpoint is not found"); return Status::good(); }
    if (!got.ok()) return got.status;
    auto cp = decodeCheckpoint(got.value, key, crypto(), nullptr, options_.checkpointMaxBytes, options_.checkpointMaxChanges);
    if (!cp.ok()) { mismatch(sum.checkpointUndecodable, "the checkpoint does not decode: " + cp.status.message); return Status::good(); }
    std::map<std::pair<DeviceId, uint64_t>, const Batch *> mine;
    for (const auto &b : drive_->batches()) mine[{b->device, b->sequence}] = b.get();
    for (const Batch &b : cp.value.batches) {
        auto it = mine.find({b.device, b.sequence});
        if (it == mine.end()) {  // the checkpoint is ahead of what the journals hold
            mismatch(sum.checkpointAhead, "the checkpoint holds batch " + std::to_string(b.sequence) + " of " + b.deviceName + " that the journals here lack");
            return Status::good();
        }
        auto x = encodeBatch(b), y = encodeBatch(*it->second);
        if (!x.ok() || !y.ok() || x.value != y.value) {
            mismatch(sum.checkpointDiffers, "batch " + std::to_string(b.sequence) + " of " + b.deviceName + " differs from the journal's");
            return Status::good();
        }
    }
    return Status::good();
}

Status Device::verifyInner(VerifySummary &sum) {
    // Look at the bucket as it is now, not as it was at open().
    if (Status st = index_.rebuild(*store_, nullptr, crypto()); !st.ok()) return st;
    pendingPacks_.clear();
    pendingSet_.clear();
    // The pieces this device's files need, grouped by the pack that should hold them.
    struct Want {
        Fingerprint fp;
        uint64_t offset;
        uint32_t length;
    };
    std::map<std::string, std::vector<Want>> byPack;
    std::unordered_set<Fingerprint, FingerprintHash> seen;
    for (const auto &kv : snap_.files)
        for (const RecipePiece &p : kv.second.recipe.pieces) {
            if (!seen.insert(p.fp).second) continue;
            for (const PieceLocation &l : index_.locations(p.fp))
                if (!index_.isBad(p.fp, l.packKey)) byPack[l.packKey].push_back({p.fp, l.offset, l.length});
        }
    for (const auto &pk : byPack) {  // one whole pack in memory at a time
        // Online-only: a pack of which the files here want under half is read piece by piece, not whole (the rest of it may be pieces of files
        // held back, which nothing here asks for).
        uint64_t wantedBytes = 0;
        for (const Want &w : pk.second) wantedBytes += w.length;
        const uint64_t packSize = index_.packSizeEstimate(pk.first, crypto() != nullptr);
        if (oo() && packSize != 0 && wantedBytes * kWholePackShare < packSize) {
            ++sum.packsRead;
            for (const Want &w : pk.second) {
                auto one = store_->getRange(pk.first, w.offset, w.length);
                if (!one.ok() && one.status.code != Status::NotFound && one.status.code != Status::Corrupt) return one.status;
                ++sum.piecesChecked;
                Bytes scratch;
                const uint8_t *plain = nullptr;
                size_t plainSize = 0;
                const bool good = one.ok() && one.value.size() == w.length && openPiece(crypto(), one.value.data(), w.length, w.fp, scratch, &plain, &plainSize).ok();
                if (!good && index_.markBad(w.fp, pk.first)) ++sum.piecesBad;
            }
            continue;
        }
        auto got = readWholePack(*store_, pk.first);
        ++sum.packsRead;
        if (!got.ok() && got.status.code != Status::NotFound && got.status.code != Status::Corrupt) return got.status;
        Bytes scratch;
        for (const Want &w : pk.second) {
            ++sum.piecesChecked;
            const uint8_t *plain = nullptr;
            size_t plainSize = 0;
            const bool good = got.ok() && w.offset <= got.value.size() && w.length <= got.value.size() - w.offset &&
                              openPiece(crypto(), got.value.data() + w.offset, w.length, w.fp, scratch, &plain, &plainSize).ok();
            if (!good && index_.markBad(w.fp, pk.first)) ++sum.piecesBad;
        }
    }
    // A file with a piece that has no good copy left is read again and stored again.
    FileStore fstore(*store_, index_, options_.packTarget, crypto(), cuttingPool());
    fstore.recordReuse(gcSeen_);
    guardNames(fstore);
    for (const auto &kv : snap_.files) {
        bool missing = false;
        for (const RecipePiece &p : kv.second.recipe.pieces) missing = missing || !index_.contains(p.fp);
        if (!missing) continue;
        const fs::path file = folder_ / fs::u8path(kv.first);
        const FileFacts facts = fileFacts(file);
        if (!unchangedOnDisk(file, facts, kv.second)) { ++sum.unrepaired; continue; }  // edited since: publish's business
        Result<Recipe> stored = fstore.storeFile(file);
        if (!stored.ok()) {
            if (stored.status.code == Status::IoError && !fs::is_regular_file(file)) { ++sum.unrepaired; continue; }
            return stored.status;
        }
        if (!sameRecipe(stored.value, kv.second.recipe)) { ++sum.unrepaired; continue; }  // changed while it was read
        ++sum.filesRestored;
    }
    if (Status s = fstore.flush(); !s.ok()) return s;
    bool hit = false;
    return guardReused(fstore, true, hit);   // (a hit marks the pieces bad: the next pass stores them again)
}

// The bad list lives in the state folder: what is wrong is in the bucket, so a
// restart must not forget it.
void Device::loadBadList() {
    std::set<std::pair<std::string, Fingerprint>> bad;
    Bytes raw;
    if (readWhole(state_ / "badpieces", raw)) {
        std::string text(raw.begin(), raw.end());
        size_t at = 0;
        while (at < text.size()) {
            size_t end = text.find('\n', at);
            if (end == std::string::npos) end = text.size();
            const std::string line = text.substr(at, end - at);
            at = end + 1;
            const size_t sp = line.find(' ');
            if (sp == std::string::npos || line.size() != sp + 1 + 64) continue;
            Fingerprint fp;
            bool ok = true;
            for (size_t i = 0; i < 32 && ok; ++i) {
                auto nib = [&](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : (ok = false, 0); };
                fp[i] = uint8_t(nib(line[sp + 1 + 2 * i]) * 16 + nib(line[sp + 2 + 2 * i]));
            }
            if (ok) bad.insert({line.substr(0, sp), fp});
        }
    }
    index_.setBadList(std::move(bad));
    index_.badSaved();
}

void Device::saveBadList() {
    if (!index_.badChanged()) return;
    std::string text;
    for (const auto &b : index_.badList()) text += b.first + " " + toHex(b.second) + "\n";
    if (writeAtomic(state_ / "badpieces", Bytes(text.begin(), text.end())).ok()) index_.badSaved();
}

Result<PullSummary> Device::pull() {
    Result<PullSummary> r;
    const uint64_t req0 = store_->requests, got0 = store_->bytesGot, resc0 = store_->rescues();
    const bool justOpened = !opened_;
    beginProgress(2);
    Status st = opened_ ? Status::good() : open();
    // A folder that is empty where files are recorded takes nothing from the drive: the disk is probably away, and what a pull put
    // there would land on the wrong disk (docs/design.md). The runner asks too, but the engine does not rely on it.
    bool heldNow = false;
    if (st.ok()) {
        uint64_t files = 0;
        heldNow = emptyNow(files);
        r.value.held = heldNow;
        r.value.heldFiles = files;
        if (heldNow) r.value.refused = "the folder is empty where files are recorded; nothing is pulled until the person answers";
    }
    // After a poll that found something, the journals were just read: pull applies that, without asking again.
    const bool polled = heldNow ? false : pollFound_;
    if (!heldNow) pollFound_ = false;
    if (st.ok() && !heldNow && !justOpened && !polled) st = refresh(true, false);
    if (st.ok() && !heldNow) st = pullInner(r.value);
    if (st.ok() && !heldNow) (void)ownRemovedPaths();  // a restore's record goes when a path it lists was brought back
    if (!st.ok()) opened_ = false;
    saveBadList();
    savePackIndex();
    if (st.ok()) maybeWriteCheckpoint(r.value.checkpointsWritten, r.value.checkpointsTooLarge);
    r.value.storeRequests = store_->requests - req0;
    r.value.rescues = store_->rescues() - resc0;
    r.value.damagedJournalKeys = damagedKeys();
    r.value.bytesDownloaded = store_->bytesGot - got0;
    pause_ = false;
    progress_.phase = 0;
    progress_.setCurrentFile(std::string());
    r.status = st;
    return r;
}

Result<PullSummary> Device::hydrate(const std::vector<std::string> &paths) {
    Result<PullSummary> r;
    if (!opened_) {
        if (Status st = open(); !st.ok()) {
            r.status = st;
            return r;
        }
    }
    if (!oo()) {
        r.status = Status::good();
        r.value.refused = "online-only files are not in use on this computer";
        return r;
    }
    const std::shared_ptr<const LeaveOutList> left = leaveOut();
    hydrateWant_.clear();
    for (const std::string &p : paths) {
        if (!left->empty() && left->matchesPath(p)) r.value.hydrateLeftOut.push_back(p);
        else hydrateWant_.insert(p);
    }
    std::vector<std::string> leftOutAsked = std::move(r.value.hydrateLeftOut);
    r = pull();
    hydrateWant_.clear();
    r.value.hydrateLeftOut = std::move(leftOutAsked);
    return r;
}

// What a record that the disk no longer shows leads to. Agrees: the drive no longer has the file either (the disk and the drive
// agree: this is what a pull that was stopped after a delete leaves). Stale: no scan has seen this file since the record was made
// from the journal, or the drive has since replaced the version, so it is no deletion by a person (the record is erased, nothing
// is journaled; the next pull puts the file back if the drive has it). Journal: a Delete. A Delete names the version it replaces:
// it is journaled only if the drive knows that version and it is a current put head (at whatever path it was put: a conflict
// copy's version belongs to the original path).
Device::GoneFate Device::goneFate(const std::string &path, const State &drive) const {
    auto it = snap_.files.find(path);
    if (it == snap_.files.end() || !drive.files.count(path)) return GoneFate::Agrees;
    if (it->second.unverified) return GoneFate::Stale;
    std::string versionPath;
    if (drive_->pathOf(it->second.version, versionPath))
        for (const HeadRef &h : drive_->heads(versionPath))
            if (h.kind == Change::Put && h.version == it->second.version) return GoneFate::Journal;
    return GoneFate::Stale;
}

// How many files a Delete All would delete: the recorded files that are not on the disk, for which a walk would journal a Delete,
// counted the same way (a file there now, made while held, is not one of them).
uint64_t Device::wouldDeleteCount(const State &drive, const std::set<std::string> &leaveOut, const std::vector<std::string> &unlistable) const {
    uint64_t n = 0;
    for (const auto &kv : snap_.files) {
        if (leaveOut.count(kv.first) || parked_.count(kv.first) || goneFate(kv.first, drive) != GoneFate::Journal) continue;
        bool blocked = false;  // under a folder that could not be listed: not known to be gone
        for (const std::string &u : unlistable)
            blocked = blocked || (kv.first.size() > u.size() && kv.first.compare(0, u.size(), u) == 0 && kv.first[u.size()] == '/');
        if (blocked) continue;
        const FileFacts f = fileFacts(folder_ / fs::u8path(kv.first));
        if (f.kind == FileFacts::Missing || f.kind == FileFacts::Folder) ++n;  // (a file that is there is not one a Delete All deletes)
    }
    return n;
}

// The first file under the folder. Every regular file counts, whatever its name (a left-out file or one the path rules refuse
// proves the disk is there); only the program's own `.jd-` names do not, and folders may be there and hold none. A listing that
// fails, or a name the system will not describe, is not "no file": -1.
int Device::firstFile(std::string &found, std::vector<std::string> *unlistable) {
    std::vector<std::string> pending{std::string()};
    bool unknown = false;
    while (!pending.empty()) {
        const std::string rel = std::move(pending.back());
        pending.pop_back();
        std::error_code ec;
        fs::directory_iterator it(rel.empty() ? folder_ : folder_ / fs::u8path(rel), ec), end;
        if (ec) {
            if (rel.empty()) return -1;
            if (unlistable) unlistable->push_back(rel);
            else unknown = true;
            continue;
        }
        for (; it != end; it.increment(ec)) {
            const std::string name = it->path().filename().u8string();
            const std::string childRel = rel.empty() ? name : rel + "/" + name;
            if (ignoredName(name)) continue;
            const FileFacts facts = fileFacts(it->path());
            if (facts.kind == FileFacts::Folder) pending.push_back(childRel);
            else if (facts.kind == FileFacts::File) { found = childRel; return 1; }
            else if (facts.kind == FileFacts::Unknown) unknown = true;
        }
        if (ec) {
            if (rel.empty() || !unlistable) unknown = true;
            else unlistable->push_back(rel);  // the names after the break are unseen: nothing under it counts as gone
        }
    }
    return unknown ? -1 : 0;
}

// Does the file at a recorded path look like the recorded one? The snapshot's own stamp for that path decides: the size equals the
// recorded size, the modification time (to the millisecond, as recorded: no rounding) and the executable flag equal the recorded ones,
// and the change time and identity agree with what was recorded (trusted(): the same file that was looked at then). Anything less is
// settled by reading the file and comparing its bytes with the recorded version (its recipe), so a file of the same size that was
// made since is not the recorded file, and a copy of the recorded file made elsewhere (other times, another identity, a file system
// with coarse times) is. A different file that merely takes a recorded name does not count, and neither does an empty file whose
// stamp differs: the same (no) bytes prove nothing.
bool Device::looksRecorded(const std::string &path, const Entry &e, const FileFacts &f) {
    if (f.kind != FileFacts::File || f.size != e.recipe.size) return false;
    if (f.mtimeMs == e.mtimeMs && (!hasExecutableFlag() || f.executable == e.executable) && trusted(e, f)) return true;
    if (e.recipe.size == 0) return false;  // an empty file has no bytes to compare: only its own stamp says it is the recorded one
    const std::array<int64_t, 4> key = {int64_t(f.size), f.mtimeMs, f.changeNs, int64_t(f.inode)};
    auto known = notBack_.find(path);
    if (known != notBack_.end() && known->second == key) return false;
    Result<Recipe> cut = cutRecipe(folder_ / fs::u8path(path), crypto());
    if (!cut.ok()) return false;  // not readable now: tried again at the next look
    if (sameRecipe(cut.value, e.recipe)) return true;
    notBack_[path] = key;
    return false;
}

// 1: a path recorded when the hold began is a file again, and looks like the recorded file; 0: none is; -1: not known.
int Device::recordedPresent(std::vector<std::string> *unlistable) {
    std::string first;
    const int any = firstFile(first, unlistable);
    if (any <= 0) return any;
    // A hold whose frozen snapshot is missing or damaged has nothing to judge by: the live snapshot holds files put since the hold began,
    // and they would look recorded. Nothing is "back" then; the hold ends by Delete All, or when a Delete All would delete nothing.
    if (held_ && !frozenKnown_) return 0;
    bool unknown = false;
    const std::map<std::string, Entry> &recorded = held_ ? frozen_ : snap_.files;
    for (const auto &kv : recorded) {
        const FileFacts f = fileFacts(folder_ / fs::u8path(kv.first));
        if (f.kind == FileFacts::Unknown) unknown = true;
        else if (looksRecorded(kv.first, kv.second, f)) return 1;
    }
    return unknown ? -1 : 0;
}

// The person's choice, as one file in the state folder that only a publish reads: "JDDELETEALL2", the hold it answers, the count
// shown, the time. A record of another format (or the count alone) names no hold and lets nothing out.
Device::DeleteAllRecord Device::readDeleteAll() const {
    DeleteAllRecord r;
    Bytes raw;
    if (!readWhole(state_ / "delete-all", raw)) return r;
    const std::string t(raw.begin(), raw.end());
    char tag[16] = {0};
    unsigned long long hold = 0, shown = 0;
    long long at = 0;
    r.present = true;  // (a record of another format names no hold: hold 0, and the publish drops it)
    unsigned kept = 0;
    const int got = std::sscanf(t.c_str(), "%15s %llu %llu %lld %u", tag, &hold, &shown, &at, &kept);
    if (got < 4 || std::string(tag) != "JDDELETEALL2") return r;
    r.kept = got == 5 ? kept : 0;
    r.hold = hold;
    r.shown = shown;
    r.atMs = at;
    return r;
}

void Device::dropDeleteAll() {
    std::error_code ec;
    fs::remove(state_ / "delete-all", ec);
    syncFolder(state_);
}

// The walks in a row that may keep a click or a restore's record that a broken listing kept from being carried out; the next one lets it go.
static constexpr uint32_t kMaxKeptWalks = 3;
static constexpr int64_t kClickMaxAgeMs = 24LL * 3600 * 1000;

void Device::keepDeleteAll(const DeleteAllRecord &r) {
    const std::string t = "JDDELETEALL2 " + std::to_string(r.hold) + " " + std::to_string(r.shown) + " " + std::to_string(r.atMs) + " " + std::to_string(r.kept + 1) + "\n";
    (void)writeAtomic(state_ / "delete-all", Bytes(t.begin(), t.end()));  // (not written: the count stays, and the click stays with it)
}

bool Device::clickCovers(const DeleteAllRecord &r, const State &drive, const std::set<std::string> &leaveOut, const std::vector<std::string> &unlistable) const {
    const int64_t now = clockMs();
    if (now > r.atMs && now - r.atMs > kClickMaxAgeMs) return false;
    uint64_t n = 0;
    for (const auto &kv : snap_.files) {
        if (leaveOut.count(kv.first) || parked_.count(kv.first) || goneFate(kv.first, drive) != GoneFate::Journal) continue;
        bool blocked = false;
        for (const std::string &u : unlistable)
            blocked = blocked || (kv.first.size() > u.size() && kv.first.compare(0, u.size(), u) == 0 && kv.first[u.size()] == '/');
        if (blocked) continue;
        const FileFacts f = fileFacts(folder_ / fs::u8path(kv.first));
        if (f.kind != FileFacts::Missing && f.kind != FileFacts::Folder) continue;
        ++n;
        if (frozenKnown_) {  // a file recorded after the click, or made again with other bytes, was never shown
            auto was = frozen_.find(kv.first);
            if (was == frozen_.end() || !sameRecipe(was->second.recipe, kv.second.recipe)) return false;
        }
    }
    return n <= r.shown;
}

bool Device::deleteAllRecorded() const { return readDeleteAll().present; }

Status Device::recordDeleteAll(uint64_t shown, uint64_t holdId) {
    // Only an answer to the hold that is on: a click on a notice that is gone, or on another hold's, does nothing.
    if (!held_ || (holdId != 0 && holdId != holdId_)) return Status::good();
    const std::string t = "JDDELETEALL2 " + std::to_string(holdId_) + " " + std::to_string(shown) + " " + std::to_string(clockMs()) + "\n";
    return writeAtomic(state_ / "delete-all", Bytes(t.begin(), t.end()));
}

// A restore to an earlier moment that takes out the files that did not exist then is the person's own act. Before it removes the
// first file it writes down which files it may remove (the record is not finished); when it has ended it writes the record again,
// finished, with those of the paths that are gone. Only a finished record means anything: a record found at a start or at a publish
// that is not finished (the restore was stopped) is dropped, because the files may be gone for another reason, and a restore never
// leaves the folder holding nothing unless every recorded file was in its list. A finished record lets out the Deletes of its paths
// when the folder holds no file, and of no other path; the publish that journals them removes it.
Status Device::recordOwnRemoval(const std::vector<std::string> &paths) {
    std::string t = "JDOWNREMOVAL1 0 " + std::to_string(clockMs()) + "\n";
    for (const std::string &p : paths) t += p + "\n";
    return writeAtomic(state_ / "own-removal", Bytes(t.begin(), t.end()));
}

void Device::finishOwnRemoval(const std::vector<std::string> &paths) {
    std::vector<std::string> gone;
    for (const std::string &p : paths)
        if (fileFacts(folder_ / fs::u8path(p)).kind == FileFacts::Missing) gone.push_back(p);
    if (gone.empty()) {
        dropOwnRemoval();  // nothing was removed: nothing to answer for
        return;
    }
    std::string t = "JDOWNREMOVAL1 1 " + std::to_string(clockMs()) + "\n";
    for (const std::string &p : gone) t += p + "\n";
    (void)writeAtomic(state_ / "own-removal", Bytes(t.begin(), t.end()));  // (not written: unfinished stays, and nothing is let out)
}

Device::OwnRemoval Device::readOwnRemoval() const {
    OwnRemoval r;
    Bytes raw;
    if (!readWhole(state_ / "own-removal", raw)) return r;
    const std::string t(raw.begin(), raw.end());
    size_t eol = t.find('\n');
    if (eol == std::string::npos) return r;
    char tag[16] = {0};
    int finished = 0;
    long long at = 0;
    unsigned kept = 0;
    const int got = std::sscanf(t.substr(0, eol).c_str(), "%15s %d %lld %u", tag, &finished, &at, &kept);
    if (got < 3 || std::string(tag) != "JDOWNREMOVAL1") return r;
    r.present = true;
    r.finished = finished == 1;
    r.atMs = at;
    r.kept = got == 4 ? kept : 0;
    for (size_t from = eol + 1; from < t.size();) {
        size_t end = t.find('\n', from);
        if (end == std::string::npos) end = t.size();
        if (end > from) r.paths.push_back(t.substr(from, end - from));
        from = end + 1;
    }
    return r;
}

void Device::keepOwnRemoval(const OwnRemoval &r) {
    std::string t = "JDOWNREMOVAL1 1 " + std::to_string(r.atMs) + " " + std::to_string(r.kept + 1) + "\n";
    for (const std::string &p : r.paths) t += p + "\n";
    (void)writeAtomic(state_ / "own-removal", Bytes(t.begin(), t.end()));
}

void Device::dropOwnRemoval() {
    std::error_code ec;
    fs::remove(state_ / "own-removal", ec);
    syncFolder(state_);
}

std::set<std::string> Device::ownRemovedPaths() {
    std::set<std::string> out;
    OwnRemoval r = readOwnRemoval();
    if (r.present && !r.finished) {  // a restore that was stopped: no answer to anything
        stoppedRestore_ = true;
        dropOwnRemoval();
        return out;
    }
    if (!r.present) return out;
    for (const std::string &p : r.paths) {
        const FileFacts::Kind k = fileFacts(folder_ / fs::u8path(p)).kind;
        if (k == FileFacts::Missing || k == FileFacts::Folder) {
            // A folder where a removed file stood is not the file back: a restore stopped after its removals may have made it for
            // the files it puts next (sim seed 34410). Any real file inside it is still found by the empty-folder check.
            out.insert(p);
        } else {  // a listed path is there again (a pull, or the person): the restore's removals are over, and it answers nothing
            dropOwnRemoval();
            return std::set<std::string>();
        }
    }
    if (out.empty()) dropOwnRemoval();
    return out;
}

bool Device::ownCovers(const std::set<std::string> &own, const State &drive, const std::set<std::string> &leaveOut, const std::vector<std::string> &unlistable) const {
    if (own.empty()) return false;
    for (const auto &kv : snap_.files) {
        if (leaveOut.count(kv.first) || parked_.count(kv.first) || goneFate(kv.first, drive) != GoneFate::Journal) continue;
        bool blocked = false;
        for (const std::string &u : unlistable)
            blocked = blocked || (kv.first.size() > u.size() && kv.first.compare(0, u.size(), u) == 0 && kv.first[u.size()] == '/');
        if (blocked || own.count(kv.first)) continue;
        const FileFacts f = fileFacts(folder_ / fs::u8path(kv.first));
        if (f.kind == FileFacts::Missing || f.kind == FileFacts::Folder) return false;
    }
    return true;
}

// The hold is one small file in the state folder ("JDHOLD2", its number, when it began, the count shown), written when the hold begins and
// removed when it ends, so a restart does not forget it. Read when the device is made; a hold that nothing is recorded for any more
// (the snapshot was saved and the stop came before the removal) is ended by open().
Status Device::refreshHeld() {
    const int64_t now = clockMs();
    const int64_t every = options_.heldReadMs > 0 ? options_.heldReadMs : kPollActiveMs;
    if (heldReadMs_ != 0 && now - heldReadMs_ >= 0 && now - heldReadMs_ < every) return Status::good();
    Status st = refresh(true, false, false);
    if (st.ok()) heldReadMs_ = now;
    return st;
}

Status Device::beginHold(uint64_t files) {
    held_ = true;
    {
        const DeviceId r = randomDeviceId();
        std::memcpy(&holdId_, r.data(), sizeof holdId_);
        if (holdId_ == 0) holdId_ = 1;
    }
    heldSinceMs_ = clockMs();
    heldReadMs_ = heldSinceMs_;  // (the walk that began the hold had just read the drive)
    if (readOwnRemoval().present) dropOwnRemoval();  // a restore's record that did not cover this emptying answers nothing, ever
    heldFiles_ = files;
    frozen_ = snap_.files;
    frozenKnown_ = true;
    notBack_.clear();
    holdStoppedRestore_ = stoppedRestore_;
    stoppedRestore_ = false;
    if (holdStoppedRestore_) (void)writeAtomic(state_ / "hold-restore", Bytes{'1'});  // (the notice says a little less if this is lost)
    Snapshot only;  // (the files are all that is kept: written before the hold, so a hold is never without them)
    only.files = frozen_;
    if (Status st = writeAtomic(state_ / "hold-snapshot", encodeSnapshot(only, false)); !st.ok()) return st;
    const std::string t = "JDHOLD2 " + std::to_string(holdId_) + " " + std::to_string(heldSinceMs_) + " " + std::to_string(files) + "\n";
    return writeAtomic(state_ / "hold", Bytes(t.begin(), t.end()));
}

void Device::endHold() {
    if (!held_) return;
    held_ = false;
    heldSinceMs_ = 0;
    holdId_ = 0;
    std::error_code ec;
    fs::remove(state_ / "delete-all", ec);  // a click answers the hold it was made for: it goes with it, in the same step
    fs::remove(state_ / "hold", ec);
    fs::remove(state_ / "hold-snapshot", ec);
    fs::remove(state_ / "hold-restore", ec);
    syncFolder(state_);
    holdStoppedRestore_ = false;
    frozen_.clear();
    frozenKnown_ = false;
    notBack_.clear();
}

void Device::loadHold() {
    Bytes raw;
    if (!readWhole(state_ / "hold", raw)) return;
    const std::string t(raw.begin(), raw.end());
    char tag[16] = {0};
    unsigned long long id = 0, files = 0;
    long long at = 0;
    if (std::sscanf(t.c_str(), "%15s %llu %lld %llu", tag, &id, &at, &files) != 4 || std::string(tag) != "JDHOLD2" || id == 0) return;
    held_ = true;
    holdId_ = id;
    heldSinceMs_ = at;
    heldFiles_ = files;
    holdStoppedRestore_ = fs::exists(state_ / "hold-restore");
    Bytes frozenRaw;
    Snapshot only;
    if (readWhole(state_ / "hold-snapshot", frozenRaw) && decodeSnapshot(frozenRaw, only)) {
        frozen_ = std::move(only.files);
        frozenKnown_ = true;
    }  // (without it the snapshot's own files are what is judged against)
}

bool Device::emptyNow(uint64_t &wouldDelete) {
    wouldDelete = heldFiles_;
    if (!opened_) return held_;  // (the next publish opens the device and looks: the snapshot is not loaded yet)
    wouldDelete = 0;
    if (snap_.files.empty()) {
        endHold();
        return false;
    }
    if (held_) {
        std::vector<std::string> unlistable;
        const int present = recordedPresent(&unlistable);
        if (present == 1) {
            endHold();
            return false;
        }
        (void)refreshHeld();  // (a drive that cannot be read now keeps the count of the last look)
        const uint64_t n = wouldDeleteCount(currentState(), unsureFreed(), unlistable);  // (a freed file is not one a Delete All deletes)
        if (n == 0) {  // a Delete All would delete nothing (another computer took the files off the drive): nothing is in question
            endHold();
            return false;
        }
        wouldDelete = heldFiles_ = n;
        return true;  // (no recorded file is there, or not known: still held)
    }
    std::string found;
    std::vector<std::string> unlistable;
    if (firstFile(found, &unlistable) != 0) return false;
    // While the unsure marker stands the next walk sweeps what is missing, it does not delete it: nothing is in question (design 8, C5).
    if (unsureActive()) {
        if (unsureMark_ == UnsureMark::First) return false;
        for (const std::string &p : unsurePaths_) {
            if (p.empty()) return false;
            unlistable.push_back(p);
        }
    }
    wouldDelete = wouldDeleteCount(currentState(), unsureFreed(), unlistable);
    if (wouldDelete == 0) return false;
    // A restore's own removals, waiting for their publish, are the person's act: no hold, when they are all there is to delete.
    if (ownCovers(ownRemovedPaths(), currentState(), {}, unlistable)) {
        wouldDelete = 0;
        return false;
    }
    beginHold(wouldDelete);
    return true;
}

Status Device::publishInner(PublishSummary &sum, const std::set<std::string> &leaveOut) {
    // Left out for now: symbolic links and special files (skipped), and the
    // rules that differ between systems (letter case, Unicode forms of a name).
    FileStore fstore(*store_, index_, options_.packTarget, crypto(), cuttingPool());
    if (options_.packAhead > 0) fstore.setPackAhead(size_t(options_.packAhead));
    fstore.recordReuse(gcSeen_);
    guardNames(fstore);
    // The names this computer leaves out are not looked at: not uploaded, and not noticed when they go. What the snapshot
    // knew of them is dropped, so nothing about them can look like a delete; the drive keeps its copy.
    const std::shared_ptr<const LeaveOutList> left = this->leaveOut();
    forgetLeftOut(*left);
    std::unordered_set<std::string> seenFiles, seenOther, dirs, leaves;
    std::vector<std::string> blocked;
    std::vector<std::string> unlistable;  // the part of `blocked` that is a subfolder the system would not list
    std::set<std::string> doubtSkipped;  // what this walk could not decide (held back, left out, unreadable, changed while read)
    std::set<std::string> skippedNames;  // of those: the names it looked at and could not read or read whole (the own-rename rule counts them as there)
    std::set<std::string> unsureNow;     // of those: files whose old version the drive could not be asked about (held, nothing published)
    std::set<std::string> awaitNow;      // of those: files the drive deleted whose bytes are gone from it: they wait for the person's choice
    std::map<std::string, AwaitInfo> awaitInfoNow;
    std::vector<Change> puts;
    std::map<std::string, std::pair<FileFacts, int64_t>> putFacts;  // what the system said when each put was read
    bool pausedScan = false;
    size_t filesFound = 0;  // files the walk found (of any name it looks at), whether or not it stored them

    // The empty-folder guard (docs/design.md, "An empty folder is not a deletion"). A hold that is on ends here only when a path the
    // snapshot records is a file again; until then nothing is walked, stored, or journaled, whatever else has appeared. A Delete All
    // the person chose is in force while the folder still holds no recorded file.
    DeleteAllRecord answer = readDeleteAll();
    std::set<std::string> own = ownRemovedPaths();  // (a restore that was stopped is dropped here)
    if (unsureActive()) sweepUnsureFreed(leaveOut, own);  // before any hold is judged (design 8, C5)
    if (snap_.files.empty()) {  // nothing is recorded: nothing to hold, nothing to delete
        endHold();
        if (answer.present) { dropDeleteAll(); answer = DeleteAllRecord(); }
        if (!own.empty()) { dropOwnRemoval(); own.clear(); }
    }
    // A click answers the hold it was made for; a record of a hold that is over, or another one, or of none, lets nothing out.
    if (answer.present && !(held_ && answer.hold == holdId_)) { dropDeleteAll(); answer = DeleteAllRecord(); }
    if (held_ && !own.empty()) {  // (a restore into a held folder is refused: a record found now answers nothing, and goes)
        dropOwnRemoval();
        own.clear();
    }
    bool deleteAllInForce = false;
    // While the folder is held (docs/design.md, "An empty folder is not a deletion") only Deletes, and everything that writes into
    // the folder, are held: a new file and a new version of a file are walked, stored, and journaled as in any walk, so the person's
    // work reaches the drive and its History. What the walk below does not do while held: journal a Delete or a folder record; erase
    // a record of a file or folder it did not see; tell a scanner that a file is gone; make a conflict or kept copy; shrink the doubt
    // marker (it settles only the paths it put); end the hold or use a Delete All. The snapshot and the journal change only for the
    // files it put.
    bool heldWalk = false;
    std::vector<std::string> heldUnlistable;
    if (held_) {
        if (Status s = refreshHeld(); !s.ok()) return s;
        std::vector<std::string> unlistable;
        const int present = recordedPresent(&unlistable);
        if (present == 1) {
            endHold();  // (takes the click with it)
            answer = DeleteAllRecord();
        } else {
            const uint64_t n = wouldDeleteCount(currentState(), leaveOut, unlistable);
            if (n == 0) {  // a Delete All would delete nothing: nothing is in question (the walk below is an ordinary one)
                endHold();
                answer = DeleteAllRecord();
            } else if (answer.present && present == 0) {
                if (answer.kept > 0 && !clickCovers(answer, currentState(), leaveOut, unlistable)) {
                    // A click kept from an earlier walk answers only what it was shown, and for a day: files recorded since (or
                    // made again with other bytes), or an old click, are asked about again. Nothing is deleted by it.
                    dropDeleteAll();
                    answer = DeleteAllRecord();
                    heldWalk = true;
                    heldUnlistable = unlistable;
                } else {
                    deleteAllInForce = true;
                }
            } else {  // (a listing that fails is not "a recorded file is back")
                heldWalk = true;  // walked and uploaded as usual; nothing that is a Delete, and nothing that writes into the folder
                heldUnlistable = unlistable;
            }
        }
    }

    // A Free the journal lost, found at open (design 8.1): written before anything is walked (the entries are already gone from the snapshot, so
    // neither the walk nor the empty-folder guard above saw them). Not while the folder is held (flushSweepFree looks at held_).
    if (!heldWalk)
        if (Status s = flushSweepFree(); !s.ok()) return s;

    // What the drive held when this device last read it. A file that differs
    // from the snapshot but is exactly the drive's current version of its
    // path was put there by a pull that was stopped before it saved: it is
    // adopted, and nothing is journaled for it.
    {
    const State &known0 = currentState();
    std::vector<std::string> pending{std::string()};  // folders still to read, as relative paths
    while (!pending.empty()) {
        const std::string rel = std::move(pending.back());
        pending.pop_back();
        const fs::path dirPath = rel.empty() ? folder_ : folder_ / fs::u8path(rel);
        std::error_code ec;
        fs::directory_iterator it(dirPath, ec), end;
        if (ec) {
            if (rel.empty()) return io("cannot read the folder " + folder_.string());
            ++sum.skipped;
            blocked.push_back(rel);  // not looked into, so nothing under it counts as gone
            unlistable.push_back(rel);
            continue;
        }
        size_t children = 0, listed = 0;
        // Read in name order: the order of a listing is the file system's own, and a listing that breaks off must
        // leave the same names unseen wherever the folder is kept.
        std::vector<fs::path> entries;
        for (; it != end; it.increment(ec)) entries.push_back(it->path());
        std::sort(entries.begin(), entries.end());
        for (const fs::path &entry : entries) {
            if (pause_.load()) { pausedScan = true; break; }  // between files: nothing is half done
            if (hooks.breakListing && hooks.breakListing(rel, listed++)) {
                ec = std::make_error_code(std::errc::io_error);
                break;
            }
            const std::string name = entry.filename().u8string();
            const std::string childRel = rel.empty() ? name : rel + "/" + name;
            if (ignoredName(name)) { ++sum.skipped; continue; }
            if (!left->empty() && left->matches(name)) {
                ++children;  // the folder holds something: it is not an empty folder, and is never recorded as one
                ++sum.skippedLeftOut;
                doubtSkipped.insert(childRel);
                doubtSkipped.insert(childRel + "/");  // (a left-out folder: everything under it)
                continue;
            }
            if (const PathFault fault = pathFault(childRel); fault != PathFault::None) {
                ++sum.skipped;
                ++sum.skippedInvalidName;
                if (fault == PathFault::TooLong) ++sum.skippedTooLong;
                if (fault == PathFault::SystemName) ++sum.skippedSystemName;
                continue;
            }
            const FileFacts facts = fileFacts(entry);
            if (facts.kind == FileFacts::Folder) {
                if (observer.walked) observer.walked(childRel, facts);
                ++children;
                dirs.insert(childRel);
                pending.push_back(childRel);
                continue;
            }
            if (facts.kind == FileFacts::Missing) continue;  // gone since the listing
            if (facts.kind == FileFacts::Unknown) {
                // The system would not say what it is (it may be a folder with files under it):
                // not a delete of anything, now or under it. The next round looks again.
                ++sum.skipped;
                seenOther.insert(childRel);
                blocked.push_back(childRel);
                continue;
            }
            if (facts.kind != FileFacts::File) {
                ++sum.skipped;
                seenOther.insert(childRel);
                continue;
            }
            ++children;
            ++filesFound;
            if (!leaveOut.empty() && leaveOut.count(childRel)) {
                seenOther.insert(childRel);  // held back by the caller: not looked at, not gone
                doubtSkipped.insert(childRel);
                continue;
            }
            if (observer.walked) observer.walked(childRel, facts);
            ++sum.filesScanned;
            seenFiles.insert(childRel);
            auto known = snap_.files.find(childRel);
            auto onDrive = known0.files.find(childRel);
            // A system with no executable flag reports false for every file. An edit there
            // must not clear the flag for everyone, so the flag already recorded is carried on.
            const bool exec = hasExecutableFlag() ? facts.executable
                              : known != snap_.files.end() ? known->second.executable
                              : onDrive != known0.files.end() ? onDrive->second.executable
                                                              : false;
            const int64_t looked = clockMs();
            if (known != snap_.files.end() && known->second.recipe.size == facts.size &&
                known->second.mtimeMs == facts.mtimeMs && known->second.executable == exec) {
                // Same size and time. That is taken to be the same file only if the file's
                // change time and identity agree too and it was not modified within a couple
                // of seconds of the record; otherwise it is read again, for comparison only.
                if (trusted(known->second, facts)) { known->second.unverified = false; continue; }
                ++sum.filesRechecked;
                Result<Recipe> cut = cutRecipe(entry, crypto());
                if (!cut.ok()) { ++sum.skipped; countWhy(sum, entry); doubtSkipped.insert(childRel); skippedNames.insert(childRel); continue; }  // not readable now; try again next round
                if (sameRecipe(cut.value, known->second.recipe)) {
                    const FileFacts after = fileFacts(entry);
                    if (after.kind != FileFacts::File || after.size != facts.size || after.mtimeMs != facts.mtimeMs ||
                        after.changeNs != facts.changeNs || after.inode != facts.inode) {
                        ++sum.skipped;  // it moved while we read; the next round takes it
                        ++sum.skippedChangedWhileReading;
                        doubtSkipped.insert(childRel); skippedNames.insert(childRel);
                        continue;
                    }
                    stamp(known->second, after, looked);
                    dirty_ = true;
                    continue;
                }
                // It differs: stored below like any change.
            }
            if (whyUnreadable(entry) != ReadFault::None) {
                ++sum.skipped;  // not readable now; try again next round
                countWhy(sum, entry);
                doubtSkipped.insert(childRel); skippedNames.insert(childRel);
                continue;
            }
            progress_.setCurrentFile(childRel);
            Result<Recipe> stored = fstore.storeFile(entry);
            if (!stored.ok()) {
                progress_.setCurrentFile(std::string());
                if (whyUnreadable(entry) != ReadFault::None) {
                    ++sum.skipped;  // it went away or was locked while we read
                    countWhy(sum, entry);
                    doubtSkipped.insert(childRel); skippedNames.insert(childRel);
                    continue;
                }
                return stored.status;  // the store failed
            }
            ++sum.filesStored;
            ++progress_.filesDone;
            progress_.bytesDone += facts.size;
            if (hooks.afterStore) hooks.afterStore(childRel);
            progress_.setCurrentFile(std::string());
            // Never journal a recipe for bytes that were not read from one
            // consistent file: if it moved while we read, the next round takes it.
            const FileFacts again = fileFacts(entry);
            if (again.kind != FileFacts::File || again.size != facts.size || again.mtimeMs != facts.mtimeMs ||
                again.changeNs != facts.changeNs || again.inode != facts.inode || stored.value.size != facts.size) {
                ++sum.skipped;
                ++sum.skippedChangedWhileReading;
                doubtSkipped.insert(childRel); skippedNames.insert(childRel);
                continue;
            }
            auto drive = onDrive;
            if (drive != known0.files.end() && sameRecipe(drive->second.recipe(), stored.value) &&
                drive->second.executable == exec &&
                !(known != snap_.files.end() && known->second.version == drive->second.version)) {
                Entry e;
                e.mtimeMs = facts.mtimeMs;
                e.executable = exec;
                e.version = drive->second.version;
                e.recipe = std::move(stored.value);
                e.conflictCopy = drive->second.conflictCopy;
                stamp(e, again, looked);
                snap_.files[childRel] = std::move(e);
                dirty_ = true;
                ++sum.adopted;
                continue;
            }
            if (known != snap_.files.end() && sameRecipe(known->second.recipe, stored.value) &&
                known->second.executable == exec) {
                known->second.mtimeMs = facts.mtimeMs;  // touched, not changed
                stamp(known->second, again, looked);
                dirty_ = true;
                continue;
            }
            Change c;
            c.kind = Change::Put;
            c.path = childRel;
            if (known != snap_.files.end()) c.base = known->second.version;
            c.recipe = std::move(stored.value);
            c.mtimeMs = facts.mtimeMs;
            c.executable = exec;
            putFacts[childRel] = {again, looked};
            puts.push_back(std::move(c));
        }
        if (pausedScan) break;
        if (ec) {
            // The listing broke off: names after the break were never seen, so
            // nothing under this folder counts as gone.
            ++sum.skipped;
            blocked.push_back(rel);
            continue;
        }
        if (children == 0 && !rel.empty()) leaves.insert(rel);
    }
    }

    sum.peakPacksHeld = fstore.peakPacksHeld();
    if (pausedScan) {
        // Nothing is journaled: the next call looks at the folder again. What was cut so far is
        // sent first, so a pack that is full or half full is never sent twice.
        sum.paused = true;
        Status flushed = fstore.flush();
        if (flushed.ok()) {
            bool hit = false;
            flushed = guardReused(fstore, true, hit);   // (nothing is journaled here: a hit marks the pieces bad, the next walk stores them)
        }
        sum.peakPacksHeld = fstore.peakPacksHeld();
        return flushed;
    }
    // A walk that found no file, where the snapshot records files a Delete All would delete: the disk may be away and an empty
    // folder left in its place. Nothing is journaled and nothing from this walk is kept (no scanner is told the files are gone, no
    // doubt marker shrinks, no seen state is saved). A listing that failed (`blocked`) is not "no file", except a subfolder the
    // system would not list (`unlistable`): it is no evidence of files, and the files recorded under it are not counted as gone.
    auto isBlocked = [&](const std::string &path) {
        for (const std::string &b : blocked)
            if (b.empty() || (path.compare(0, b.size(), b) == 0 && (path.size() == b.size() || path[b.size()] == '/'))) return true;  // "" is the top folder: all of it
        return false;
    };
    // The unsure sweep (design 8): while the marker stands, a recorded file that is not there and not blocked is swept (its entry is erased and
    // its path goes in a Free batch at the end of the walk), never deleted. Before the guard below, so that a folder whose files were all freed
    // is not taken for an emptied disk (the entries are already gone). Not in a held walk, and not against a Delete All or a restore's removal.
    if (!heldWalk && !deleteAllInForce && unsureActive()) {
        for (auto it = snap_.files.begin(); it != snap_.files.end();) {
            const std::string &p = it->first;
            if (seenFiles.count(p) || seenOther.count(p) || leaveOut.count(p) || isBlocked(p) || parked_.count(p) || own.count(p) || !unsureCovers(p)) { ++it; continue; }
            it = sweepEntry(it);
        }
    }
    bool driveRead = false;  // the drive was read for the guard: the read below is not made again
    std::string anyFile;  // (a left-out name or one the path rules refuse is a file too: the walk did not count it)
    std::vector<std::string> unlistableNow;
    if (!heldWalk && filesFound == 0 && blocked.size() == unlistable.size() && !deleteAllInForce && !snap_.files.empty() && firstFile(anyFile, &unlistableNow) == 0) {
        if (Status s = refresh(true, false, false); !s.ok()) return s;
        driveRead = true;
        const uint64_t n = wouldDeleteCount(currentState(), leaveOut, unlistableNow);
        if (n > 0 && !ownCovers(own, currentState(), leaveOut, unlistableNow)) {
            sum.held = true;
            sum.heldFiles = n;
            Status begun = beginHold(n);
            sum.holdId = holdId_;
            return begun;
        }
    }
    // A folder record whose folder this scan saw is verified again (the folder's own listing is how it was seen).
    for (auto it = snap_.unverifiedFolders.begin(); it != snap_.unverifiedFolders.end();) {
        if (dirs.count(*it)) { it = snap_.unverifiedFolders.erase(it); dirty_ = true; }
        else ++it;
    }
    // What the snapshot has and the disk no longer shows may be gone.
    std::vector<std::string> goneFiles, goneFolders, newLeaves;
    for (const auto &kv : snap_.files)
        if (!seenFiles.count(kv.first) && !seenOther.count(kv.first) && !leaveOut.count(kv.first) && !isBlocked(kv.first) && !parked_.count(kv.first)) goneFiles.push_back(kv.first);
    for (const std::string &f : snap_.folders)
        if (!dirs.count(f) && !isBlocked(f)) goneFolders.push_back(f);
    for (const std::string &f : leaves)
        if (!snap_.folders.count(f)) newLeaves.push_back(f);
    if (heldWalk) {  // nothing is said about what is not there, and no folder record is made or retracted
        goneFiles.clear();
        goneFolders.clear();
        newLeaves.clear();
    }
    if (observer.walked) {
        const FileFacts none;  // kind Missing
        for (const std::string &f : goneFiles) observer.walked(f, none);
        for (const std::string &f : goneFolders) observer.walked(f, none);
    }
    // Only now is the drive read again: a round with nothing to say makes no request.
    if (!driveRead && (!puts.empty() || !goneFiles.empty() || !goneFolders.empty() || !newLeaves.empty()))
        if (Status s = refresh(true, false, false); !s.ok()) return s;  // the whole drive, new computers too: a keep needs it (no roster: this runs beside uploads)
    const State &drive = currentState();

    // Design 7, own renames: a folder this computer renamed itself keeps its rule. The policy is written before anything is journaled.
    if (!heldWalk)
        if (Status s = ownRenameRule(goneFiles, puts, skippedNames, dirs, drive); !s.ok()) return s;

    // A put at a path whose record is in doubt (nothing says a person wrote these bytes, because the snapshot was lost, the
    // identity retired, or a pull's record cannot be read) is decided from what the drive holds, never from dates:
    //   1. the bytes (and flag) are the drive's file at that name: nothing is put; the record becomes that version;
    //   2. the bytes are an older version of this path whose pieces are safe in the bucket: follow the drive, quietly: the
    //      record becomes that version, nothing is journaled, and the pull brings the head (or removes the file);
    //   3. otherwise the bytes are ones the drive has never seen. If the drive shows another file at the name, and this put
    //      is not an edit of that file (or a journal is damaged, so the drive's record may be cut), the bytes are moved
    //      to "name (kept copy N)" and journaled there, in this same batch, and the drive's file keeps the name; else the
    //      bytes are put at their name as any new or edited file is.
    // Nothing here journals a Delete, and a person's bytes are always left in a visible file.
    if (doubtOn_ && !puts.empty()) {
        std::vector<Change> rest, toKeep;
        std::map<VersionId, Availability> held;  // the versions of one path whose pieces the bucket has (asked once per path)
        std::string heldFor;
        bool heldAsked = false;  // the page for heldFor could be had
        PackAsk packThere;  // packs asked about in this walk: 1 is in the bucket, 0 is not (or a cleaner has it), -1 could not be told
        std::vector<std::string> keepNow;
        std::set<std::string> keepForCutView;
        // Is the drive's record cut by a damaged journal that is not this computer's own old one? (A retired identity's lost part
        // is what the retire already set right: its entries went back to the last version the drive can read.)
        const bool anyDamaged = !damaged_.empty();
        bool cutView = false;
        if (anyDamaged) {
            const std::set<std::string> retired = retiredIds();
            for (const auto &kv : damaged_) cutView = cutView || retired.count(toHex(kv.first)) == 0;
        }
        for (Change &c : puts) {
            const auto pf = putFacts.find(c.path);
            if (!doubtful(c.path) || pf == putFacts.end()) { rest.push_back(std::move(c)); continue; }
            auto setRecord = [&](const VersionId &v, const Recipe &r, bool vx, bool copyOf) {
                Entry e;
                e.mtimeMs = pf->second.first.mtimeMs;
                e.executable = hasExecutableFlag() ? pf->second.first.executable : vx;
                e.version = v;
                e.recipe = r;
                e.conflictCopy = copyOf;
                stamp(e, pf->second.first, pf->second.second);
                snap_.files[c.path] = std::move(e);
                dirty_ = true;
                ++sum.adopted;
                // (Not settled here: the record is in memory until the snapshot is saved, and nothing is journaled. A stop after a flush of
                // the doubt file that names this path, and before that save, would leave a file with no record that no doubt covers, and the
                // next walk would put it as a new file. The walk's end drops the path from the doubt, after the save.)
            };
            const auto shown = drive.files.find(c.path);
            // Is the path's newest event, in the order the state uses, a Delete of a file? Then no visible file stands at the name, and
            // the executable flag is no evidence of anything: bytes alone say whether the file is a version the drive deleted. On a
            // system with no executable flag the flag says nothing at all (it is false for every file here).
            const std::vector<VersionRef> refs = drive_->versionRefs(c.path);
            bool deletedHead = false;
            if (kComebackRules && shown == drive.files.end())
                for (auto r = refs.rbegin(); r != refs.rend(); ++r) {
                    if (r->kind == Change::Folder) continue;
                    deletedHead = r->kind == Change::Delete && !r->change().base.none();
                    break;
                }
            const bool flagFree = kComebackRules && !hasExecutableFlag();
            auto sameFlag = [&](bool a, bool b) { return a == b || flagFree || deletedHead; };
            if (shown != drive.files.end() && sameRecipe(shown->second.recipe(), c.recipe) && (shown->second.executable == c.executable || flagFree)) {
                setRecord(shown->second.version, shown->second.recipe(), shown->second.executable, shown->second.conflictCopy);
                continue;
            }
            // An older version of this path with these bytes and flag whose pieces the bucket still has.
            const VersionRef *older = nullptr;
            bool equalFound = false;  // some Put of this path has these bytes (and flag, unless the newest event is a Delete)
            for (const VersionRef &v : refs)
                if (v.kind == Change::Put && sameRecipe(v.change().recipe, c.recipe) && sameFlag(v.change().executable, c.executable)) { equalFound = true; break; }
            // The person said "keep as copies" for this file: it is not asked about again, it becomes a kept copy below.
            const bool chosenKeep = kComebackRules && deletedHead && equalFound && keepChosen_.count(c.path) != 0;
            bool unsure = false;  // some equal version could not be asked about: nothing is known, nothing is published
            for (const VersionRef &v : refs)
                if (!chosenKeep && v.kind == Change::Put && sameRecipe(v.change().recipe, c.recipe) && sameFlag(v.change().executable, c.executable)) {
                    if (heldFor != c.path) {
                        heldFor = c.path;
                        held.clear();
                        heldAsked = true;
                        HistoryOptions ho;
                        ho.packsExist = ho.searchPacks = true;
                        History asking(*this, ho);
                        auto page = asking.versions(c.path, 0, size_t(1) << 20, &packThere);
                        heldAsked = page.ok();
                        if (page.ok()) for (const VersionInfo &vi : page.value.items) held[vi.id] = vi.available;
                    }
                    if (!heldAsked) {  // a page that could not be had says nothing about the versions: not "none are there"
                        if (kComebackRules) unsure = true;
                        continue;
                    }
                    auto at = held.find(v.version);
                    if (at != held.end() && at->second == Availability::Yes) {
                        if (!kComebackRules) { older = &v; break; }
                        // "Yes" rests on this computer's index and on one question to the bucket per pack; here every pack is asked
                        // about again, and a pack this computer wrote and no batch names yet (this walk's own) is no safe copy.
                        const int safe = piecesInAnnouncedPacks(v.change().recipe, packThere);
                        if (safe > 0) { older = &v; break; }
                        if (safe < 0) unsure = true;
                        continue;
                    }
                    if (kComebackRules && (at == held.end() || at->second == Availability::Unknown)) unsure = true;
                }
            if (older) {
                setRecord(older->version, older->change().recipe, older->change().executable, false);
                continue;
            }
            // Another computer already kept these bytes under a kept-copy name of this path (a visible file of the drive): follow the drive, as
            // for bytes that are safe in the bucket. No second copy is made and nobody is asked.
            if (kComebackRules && deletedHead && equalFound) {
                // The kept copy counts only if its own pieces are in the bucket (the same test as for an older version above): a kept copy
                // whose pieces are lost is no copy, and following it would leave nowhere a copy of the bytes.
                const int stands = keptCopyStands(drive, *drive_, c.path, c.recipe, [&](const std::string &keptPath, const VersionId &kv) {
                    HistoryOptions ho;
                    ho.packsExist = ho.searchPacks = true;
                    History asking(*this, ho);
                    auto page = asking.versions(keptPath, 0, size_t(1) << 20, &packThere);
                    if (!page.ok()) return -1;
                    for (const VersionInfo &vi : page.value.items) {
                        if (!(vi.id == kv)) continue;
                        if (vi.available == Availability::Unknown) return -1;
                        if (vi.available != Availability::Yes) return 0;
                        return piecesInAnnouncedPacks(c.recipe, packThere);
                    }
                    return -1;
                });
                if (stands > 0) {
                    const VersionRef *deleted = nullptr;
                    for (const VersionRef &v : refs)
                        if (v.kind == Change::Put && sameRecipe(v.change().recipe, c.recipe) && sameFlag(v.change().executable, c.executable)) deleted = &v;
                    setRecord(deleted->version, deleted->change().recipe, deleted->change().executable, false);
                    continue;
                }
                if (stands < 0) unsure = true;
            }
            if (unsure) {  // the drive could not say whether those bytes are safe in it: nothing is put or removed; the next walk asks again
                doubtSkipped.insert(c.path);
                unsureNow.insert(c.path);
                ++sum.skipped;
                ++sum.heldUnsure;
                continue;
            }
            // The drive deleted these bytes, and no safe copy of them is in the bucket: this computer holds the only copy. Nothing is
            // published and nothing is removed; the person is asked (Observer::awaitingChoice): delete it here too, or keep it as a copy.
            if (kComebackRules && deletedHead && equalFound && !chosenKeep) {
                doubtSkipped.insert(c.path);
                awaitNow.insert(c.path);
                awaitInfoNow[c.path] = AwaitInfo{c.recipe, pf->second.first.size, pf->second.first.mtimeMs};
                ++sum.skipped;
                ++sum.awaitingChoice;
                continue;
            }

            // Bytes the drive has never seen.
            const bool sameBytes = shown != drive.files.end() && sameRecipe(shown->second.recipe(), c.recipe);  // (only the flag differs)
            // The drive's file is not what this put was made from, or a journal that is not this computer's old one is damaged; or
            // the drive shows nothing at the name but its records know the name (a delete, a history, an entry) and a journal is
            // damaged, so the delete or a newer file may be behind the damage.
            bool keep = false, forCut = false;
            if (shown != drive.files.end()) {
                keep = (!sameBytes && c.base != shown->second.version) || cutView;  // (the same bytes with another flag are put, unless the record may be cut)
                forCut = keep && (c.base == shown->second.version || sameBytes);
            } else if (anyDamaged && (!refs.empty() || snap_.files.count(c.path))) {
                keep = forCut = true;
            }
            // The same bytes as the drive's file at the name, with another flag, and nothing says a person changed the flag (the record is in
            // doubt): this computer's flag is as likely a stale one as a chmod, and putting it would revert another computer's change. The
            // drive's flag is adopted, here as well; nothing is put.
            if (kComebackRules && shown != drive.files.end() && sameBytes && !keep && hasExecutableFlag() && shown->second.executable != c.executable) {
                const fs::path disk = folder_ / fs::u8path(c.path);
                if (setExecutable(disk, shown->second.executable)) {
                    const FileFacts after = fileFacts(disk);
                    if (after.kind == FileFacts::File && after.size == pf->second.first.size && after.mtimeMs == pf->second.first.mtimeMs) {
                        pf->second.first = after;
                        setRecord(shown->second.version, shown->second.recipe(), shown->second.executable, shown->second.conflictCopy);
                        continue;
                    }
                }
                doubtSkipped.insert(c.path);  // the flag could not be set, or the file changed meanwhile: not put on a stale flag; the next walk decides
                ++sum.skipped;
                continue;
            }
            if (chosenKeep) {  // (the file is a person's now: the same bytes the drive deleted, kept beside the deleted name)
                keep = true;
                forCut = false;
                if (keptCopyBase(c.path).empty()) {  // no name to keep it under: it stays, held, and is not put
                    doubtSkipped.insert(c.path);
                    ++sum.skipped;
                    continue;
                }
            }
            if (keep && heldWalk) {  // a kept copy writes into the folder: not while held. The file stays as it is, in doubt, not put.
                doubtSkipped.insert(c.path);
                ++sum.skipped;
                continue;
            }
            if (keep && !keptCopyBase(c.path).empty()) {
                keepNow.push_back(c.path);
                if (forCut) keepForCutView.insert(c.path);
                toKeep.push_back(std::move(c));
                continue;
            }
            rest.push_back(std::move(c));
        }
        if (!toKeep.empty()) {
            // The entries of the names about to be moved are flagged and saved first: a stop or a failure after the rename and
            // before the snapshot must leave no verified entry for a name whose file is gone, which a later walk would
            // journal as a Delete that nobody made.
            bool flagged = false;
            for (const std::string &p : keepNow) {
                auto it = snap_.files.find(p);
                if (it == snap_.files.end()) continue;
                it->second.unverified = true;
                if (!savedUnverifiedFiles_.count(p)) flagged = true;  // (also an entry flagged in memory that no save holds)
            }
            if (flagged) {
                if (Status s = saveSnapshot(); !s.ok()) return s;
                dirty_ = false;
            }
            for (Change &c : toKeep) {
                const auto pf = putFacts.find(c.path);
                fs::path made;
                const fs::path disk = folder_ / fs::u8path(c.path);
                const fs::path base = folder_ / fs::u8path(keptCopyBase(c.path));
                const std::function<bool(const fs::path &)> taken = [&](const fs::path &t) {
                    const std::string rel = fs::relative(t, folder_).generic_u8string();
                    return snap_.files.count(rel) != 0 || drive.files.count(rel) != 0 || seenFiles.count(rel) != 0;
                };
                if (!keepBeside(disk, base, &made, taken)) {
                    // No name, or the system refused: the stale bytes must not go out over the drive's file. The file stays as it
                    // is, its path stays in doubt, and the next walk tries again.
                    doubtSkipped.insert(c.path);
                    ++sum.skipped;
                    continue;
                }
                // The file stands at a visible name of its own and is journaled there in this very batch (a new file with the same
                // bytes). The old name is the drive's: its record is dropped, and the next pull brings the drive's file.
                snap_.files.erase(c.path);
                dirty_ = true;
                ++sum.keptCopies;
                const std::string keptRel = fs::relative(made, folder_).generic_u8string();
                if (observer.kept) observer.kept(c.path, keptRel, keepForCutView.count(c.path) != 0);
                const FileFacts nowFacts = fileFacts(made);
                Change k;
                k.kind = Change::Put;
                k.path = keptRel;
                k.recipe = c.recipe;
                k.mtimeMs = c.mtimeMs;
                k.executable = c.executable;
                putFacts[keptRel] = {nowFacts.kind == FileFacts::File ? nowFacts : pf->second.first, pf->second.second};
                seenFiles.insert(keptRel);
                rest.push_back(std::move(k));
            }
        }
        puts = std::move(rest);
    }

    std::vector<Change> fileDeletes, folderDeletes, folders;
    for (const std::string &path : goneFiles) {
        auto it = snap_.files.find(path);
        if (goneFate(path, drive) != GoneFate::Journal) {
            snap_.files.erase(it);
            dirty_ = true;
            continue;
        }
        Change c;
        c.kind = Change::Delete;
        c.path = path;
        c.base = it->second.version;
        fileDeletes.push_back(std::move(c));
    }
    for (const std::string &f : goneFolders) {
        if (!drive.folders.count(f)) {
            snap_.dropFolder(f);
            dirty_ = true;
            continue;
        }
        // A record made from the journal, or flagged by a pull's removal, that no scan has seen the folder for may be stale: it
        // is no deletion by a person. Nothing is journaled and the record stays flagged; the next pull makes the folder again
        // (the drive has it), and the scan that sees it makes the record verified, so a later deletion by a person counts.
        if (snap_.unverifiedFolders.count(f)) continue;
        // A folder Delete retracts the folder's explicit record, so it is journaled only while the drive's newest folder event
        // at the path (a folder record or a delete, by the key that resolves them) is a folder record. A record the drive
        // has already retracted, or never had (a folder held only by files), is stale: dropped, nothing journaled.
        bool recordCurrent = false;
        for (const VersionRef &v : drive_->versionRefs(f))
            if (v.kind != Change::Put) recordCurrent = v.kind == Change::Folder;
        if (!recordCurrent) {
            snap_.dropFolder(f);
            dirty_ = true;
            continue;
        }
        Change c;
        c.kind = Change::Delete;
        c.path = f;
        folderDeletes.push_back(std::move(c));
    }
    // Folders the drive has something under, as it is now and as it will be
    // once this round's deletes are in.
    std::unordered_set<std::string> driveParents, afterParents;
    if (!newLeaves.empty()) {
        std::unordered_set<std::string> deleted;
        for (const Change &c : fileDeletes) deleted.insert(c.path);
        for (const Change &c : folderDeletes) deleted.insert(c.path);
        for (const auto &kv : drive.files)
            for (const std::string &a : ancestorsOf(kv.first)) {
                driveParents.insert(a);
                if (!deleted.count(kv.first)) afterParents.insert(a);
            }
        for (const std::string &f : drive.folders)
            for (const std::string &a : ancestorsOf(f)) {
                driveParents.insert(a);
                if (!deleted.count(f)) afterParents.insert(a);
            }
    }
    std::unordered_set<std::string> knownDirs(snap_.dirs.begin(), snap_.dirs.end());
    if (!newLeaves.empty()) {
        for (const auto &kv : snap_.files)
            for (const std::string &a : ancestorsOf(kv.first)) knownDirs.insert(a);
        for (const std::string &f : snap_.folders) {
            knownDirs.insert(f);
            for (const std::string &a : ancestorsOf(f)) knownDirs.insert(a);
        }
    }
    for (const std::string &f : newLeaves) {
        if (drive.folders.count(f)) {
            // The drive has it. With nothing under it, its record is in the
            // journal already (a pull made this folder). With files under it
            // that stay, a pull made the folder to put them in. If what is
            // under it is going by this round's deletes, the record is needed.
            if (!driveParents.count(f)) {
                snap_.addFolder(f, false);
                dirty_ = true;
                continue;
            }
            if (afterParents.count(f)) continue;
        } else {
            // The drive does not have it. If this device knew it as part of
            // the drive, it is what a stopped pull left after removing what
            // was in it (a pull removes it next time): not a new folder.
            if (knownDirs.count(f)) continue;
        }
        Change c;
        c.kind = Change::Folder;
        c.path = f;
        folders.push_back(std::move(c));
    }
    const size_t fileDeleteCount = fileDeletes.size();
    auto byPath = [](const Change &a, const Change &b) { return a.path < b.path; };
    for (auto *v : {&fileDeletes, &folderDeletes, &folders, &puts}) std::sort(v->begin(), v->end(), byPath);

    // A put or delete at a path that has conflict copies first keeps each copy (a put
    // at the copy's path with the copy's own bytes, based on the copy's
    // version). Without that, the losing version would still be a head, and
    // being older it would take this path back from the edit that is newer.
    // The keeps and the put go in one batch.
    std::unordered_set<std::string> changedPaths;
    for (const Change &c : fileDeletes) changedPaths.insert(c.path);
    for (const Change &c : puts) changedPaths.insert(c.path);
    std::map<std::string, std::vector<const FileEntry *>> copiesOf;
    if (!puts.empty() || !fileDeletes.empty())
        for (const auto &kv : drive.files)
            if (kv.second.conflictCopy) copiesOf[kv.second.conflictOf].push_back(&kv.second);
    std::set<std::string> keptNotHeld;  // copies this device has not fetched yet
    // Deletes come before the folder records and puts at the same path (a
    // file replaced by a folder), so the latest word on a path is the right one.
    std::vector<std::vector<Change>> units;
    // The keeps for the copies of `path`, to go in the same batch just before
    // the user's put or delete of it. A delete needs them as much as a put:
    // without them the losing version would take the main path back and the
    // copy file would vanish, when the user meant only to remove the main file.
    auto keepsFor = [&](const std::string &path, std::vector<Change> &unit) {
        auto copies = copiesOf.find(path);
        if (copies == copiesOf.end()) return;
        for (const FileEntry *fe : copies->second) {
            if (changedPaths.count(fe->path)) continue;  // the user's own change settles it
            auto held = snap_.files.find(fe->path);
            const bool have = held != snap_.files.end() && held->second.conflictCopy && held->second.version == fe->version;
            Change k;
            k.kind = Change::Put;
            k.path = fe->path;
            k.base = fe->version;
            k.recipe = fe->recipe();
            k.mtimeMs = have ? held->second.mtimeMs : fe->mtimeMs;
            k.executable = have ? held->second.executable : fe->executable;
            if (!have) keptNotHeld.insert(fe->path);
            unit.push_back(std::move(k));
            ++sum.keepsJournaled;
        }
    };
    // Deletes come before the folder records and puts at the same path (a
    // file replaced by a folder), so the latest word on a path is the right one.
    for (Change &c : fileDeletes) {
        std::vector<Change> unit;
        keepsFor(c.path, unit);
        unit.push_back(std::move(c));
        units.push_back(std::move(unit));
    }
    for (auto *v : {&folderDeletes, &folders})
        for (Change &c : *v) units.push_back({std::move(c)});
    for (Change &c : puts) {
        std::vector<Change> unit;
        keepsFor(c.path, unit);
        unit.push_back(std::move(c));
        units.push_back(std::move(unit));
    }

    // What each put and delete names (docs/format.md, "Heads") is chosen now, from the drive as it stands, for every unit
    // before any of them is written: each batch added below changes the heads, and the units of one publish must all see
    // the same drive. A keep is never chosen for (it is not the last change of its unit); a restore or re-create of a
    // deleted path takes a delete as its base but is still reported as new.
    std::set<std::string> recreated;
    for (std::vector<Change> &unit : units) {
        Change &c = unit.back();
        const bool noBase = c.base.none();
        chooseNames(*drive_, drive, c);
        if (noBase && !c.base.none()) recreated.insert(c.path);
    }

    // The order matters, and there is no other: (1) the pieces, (2) the
    // journal, (3) the snapshot. A batch must never name a piece that is not
    // stored, and the snapshot must never be ahead of the journal.
    if (Status s = fstore.flush(); !s.ok()) return s;
    sum.peakPacksHeld = fstore.peakPacksHeld();
    sum.packSlotWait = fstore.slotWaitSeconds();
    sum.packFlushWait = fstore.flushWaitSeconds();
    // The before-check (R6): the packs the reused pieces came from are written down, then looked at; a hit writes no batch.
    if (hooks.stopBeforeGuard && hooks.stopBeforeGuard()) {
        killed_ = true;
        return io("stopped before the guard (test)");
    }
    GapState gap;
    {
        bool hit = false;
        if (Status s = guardReused(fstore, !units.empty(), hit); !s.ok()) return s;
        if (hit) {
            ++sum.skipped;
            sum.guardHit = true;
            return Status::good();
        }
        if (!gcPending_.empty()) {   // (a pack was reused: the service's time is noted, for the gap rule)
            const Result<int64_t> t = store_->serviceTime();
            if (t.ok()) gap.svc = t.value;
            gap.localMs = monoNowMs();
        }
    }
    if (hooks.stopAfterPacks && hooks.stopAfterPacks()) {
        killed_ = true;
        return io("stopped after the packs (test)");
    }
    // The newest batch the cache holds is checked once against the bucket before this computer writes after it.
    if (!units.empty() && !ownVerified_) {
        bool same = true;
        if (Status s = verifyOwnJournal(same); !s.ok()) return s;
        if (!same) {
            ownDiverged_ = cacheSuspect_ = dropSnapshot_ = true;
            return io("this computer's journal differs from its local cache");
        }
    }
    // The last look before a Delete goes out: the disk may have gone away during the walk (its files then read as gone one by one).
    // The folder is listed again; a folder that holds no file now discards everything this walk decided, and the hold begins.
    if (fileDeleteCount > 0 && !deleteAllInForce) {
        std::string found;
        std::vector<std::string> unlistableLast;
        const int any = firstFile(found, &unlistableLast);
        if (any < 0) {
            // Not known: nothing goes out. A root that cannot be listed is a failure; a name or a listing the system will not
            // describe is skipped, and the pass is tried again.
            std::error_code lec;
            fs::directory_iterator rootIt(folder_, lec);
            if (lec) return io("cannot read the folder " + folder_.string());
            ++sum.skipped;
            return Status::good();
        }
        if (any == 0 && !ownCovers(own, drive, leaveOut, unlistableLast)) {
            sum.held = true;
            sum.heldFiles = wouldDeleteCount(drive, leaveOut, unlistableLast);  // (all that is recorded: a file seen before the loss counts too)
            Status begun = beginHold(sum.heldFiles);
            sum.holdId = holdId_;
            return begun;
        }
    }
    // A long walk may have slept for days since policy/ was read at its start. With no policy seen, reuse was recorded for nothing and
    // the batches below would name pieces unguarded: read again just before the first append. A policy now: nothing is appended (the
    // packs uploaded stay, harmless) and the next walk records its reuse under the guard. A failed read fails the walk as at its start.
    if (!units.empty() && !gcSeen_ && policyReadAwakeMs_ >= 0 && monoNowMs() - policyReadAwakeMs_ > kPolicyRefreshAwakeMs) {
        if (Status s = seePolicy(); !s.ok()) return s;
        if (gcSeen_) {
            ++sum.skipped;
            sum.guardHit = true;
            return Status::good();
        }
    }
    bool gapHit = false;
    for (size_t at = 0; at < units.size();) {
        std::vector<Change> chunk;
        size_t ids = 0;  // replaced versions named in the chunk so far
        while (at < units.size()) {
            size_t unitIds = 0;
            for (const Change &c : units[at]) unitIds += c.replaces.size();
            if (!chunk.empty() && (chunk.size() + units[at].size() > options_.changesPerBatch || ids + unitIds > options_.maxReplacesPerBatch)) break;
            ids += unitIds;
            for (Change &c : units[at]) chunk.push_back(std::move(c));
            ++at;
        }
        {   // the gap rule: a long wait since the last look redoes it; a pack held now stops the rest of the walk (what stands is healed below)
            bool trips = false;
            if (Status s = gapCheck(gap, trips); !s.ok()) return s;
            if (trips) {
                gapHit = true;
                break;
            }
        }
        joinRoster();  // just before the first batch of a computer the roster lacks (never fails the publish)
        const size_t announce = std::min(unannounced_.size(), kMaxAnnouncedPacks);
        auto w = writer_->append(std::move(chunk), clockMs(), std::vector<Fingerprint>(unannounced_.begin(), unannounced_.begin() + std::ptrdiff_t(announce)));
        if (!w.ok()) {
            // A batch of this computer's stands where its next one goes: another program used this identity, or
            // this one's idea of its journal is out of date. Read it all again, then write.
            if (w.status.code == Status::Exists) ownDiverged_ = cacheSuspect_ = true;
            return w.status;
        }
        forgetAnnounced(w.value);
        noteUnsaved(w.value);
        fold(snap_, w.value);
        for (const Change &c : w.value.changes) {
            if (c.kind != Change::Put) continue;
            if (keptNotHeld.count(c.path)) { snap_.files.erase(c.path); continue; }  // not on the disk
            auto pf = putFacts.find(c.path);
            if (pf != putFacts.end()) stamp(snap_.files[c.path], pf->second.first, pf->second.second);
            doubtSettled(c.path);  // put by this program: no longer in doubt
        }
        if (doubtOn_) (void)flushDoubt();
        dirty_ = true;
        addToDrive(w.value);
        readSeq_[id_] = std::max(readSeq_[id_], w.value.sequence);
        if (hooks.stopBeforeCacheWrite && hooks.stopBeforeCacheWrite()) {
            killed_ = true;
            return io("stopped before the cache write (test)");
        }
        saveCache();
        if (unannouncedDirty_) saveUnannounced();
        ++sum.batchesWritten;
        if (observer.published)
            for (const Change &c : w.value.changes) {
                if (!changedPaths.count(c.path)) continue;
                if (c.kind == Change::Put) observer.published(c.path, c.base.none() || recreated.count(c.path) ? Note::Added : Note::Changed);
                else if (c.kind == Change::Delete && !c.base.none()) observer.published(c.path, Note::Deleted);
            }
        for (const Change &c : w.value.changes) {
            if (c.kind == Change::Put) ++sum.putsJournaled;
            else if (c.kind == Change::Delete && !c.base.none()) ++sum.deletesJournaled;
            else ++sum.foldersJournaled;  // a folder record, or a folder's removal (a delete with no base)
        }
        if (hooks.stopAfterBatch && hooks.stopAfterBatch(size_t(sum.batchesWritten)))
            return io("stopped after a batch (test)");
    }
    if (hooks.stopAfterAppend && hooks.stopAfterAppend()) {
        killed_ = true;
        return io("stopped after the append (test)");
    }
    if (gapHit && sum.batchesWritten == 0) {   // nothing stands: as a before-check hit
        bool hit = false;
        if (Status s = runGcGuard(hit); !s.ok()) return s;
        ++sum.skipped;
        sum.guardHit = true;
        return Status::good();
    }
    if (Status s = settleGcPending(&sum); !s.ok()) return s;
    if (gapHit) {   // the walk is not finished: no "walk finished" step runs (as when an append fails); the runner walks again
        ++sum.skipped;
        sum.guardHit = true;
        return Status::good();
    }
    if (hooks.stopBeforeSnapshot && hooks.stopBeforeSnapshot()) return io("stopped before the snapshot (test)");
    // A computer that started with no snapshot gets one now (empty or not): otherwise the next start finds none again, writes the
    // doubt marker, and this walk removes it, at every start.
    if (snapshotLost_) dirty_ = true;
    if (dirty_) {
        if (Status s = saveSnapshot(); !s.ok()) return s;
        dirty_ = false;
        snapshotLost_ = false;
    }
    if (heldWalk) {
        // Nothing here ended the hold, used a click, or shrank the doubt: only what was put is settled. The count is what a Delete All
        // would delete now (a name the person made again, with other bytes, is no longer gone).
        const uint64_t n = wouldDeleteCount(currentState(), leaveOut, heldUnlistable);
        if (n == 0) {
            endHold();  // nothing is in question any more
            return Status::good();
        }
        sum.held = true;
        sum.heldFiles = heldFiles_ = n;
        sum.holdId = holdId_;
        return Status::good();
    }
    // A click, or a restore's own removal, covers recorded files this walk could not account for (a listing broke off under them:
    // they are not seen and not known to be gone). It has not been carried out yet: the Delete All record and the hold stay, so the
    // next walk carries it out (a file made again meanwhile is seen then, and ends the hold with the click). A folder the system
    // would not list at all (`unlistable`) is no such case: its files are not in the count, and the hold ends as it always did.
    uint64_t unmetClick = 0;
    bool unmetOwn = false;
    if (answer.present || !own.empty()) {
        for (const auto &kv : snap_.files) {
            if (seenFiles.count(kv.first) || seenOther.count(kv.first) || leaveOut.count(kv.first) || parked_.count(kv.first) || !isBlocked(kv.first)) continue;
            if (goneFate(kv.first, currentState()) != GoneFate::Journal) continue;
            bool noList = false;
            for (const std::string &u : unlistable)
                noList = noList || (kv.first.size() > u.size() && kv.first.compare(0, u.size(), u) == 0 && kv.first[u.size()] == '/');
            if (noList) continue;
            const FileFacts f = fileFacts(folder_ / fs::u8path(kv.first));
            if (f.kind != FileFacts::Missing && f.kind != FileFacts::Folder) continue;
            if (answer.present) ++unmetClick;
            if (own.count(kv.first)) unmetOwn = true;
        }
    }
    if (unmetClick > 0 && deleteAllInForce && held_) {
        // Kept for the next walk, but not for ever: a listing that always breaks off lets the click go after a few walks (the hold
        // stays, and the person is asked again, with the report saying a folder could not be read).
        if (answer.kept >= kMaxKeptWalks) dropDeleteAll();
        else keepDeleteAll(answer);
        sum.held = true;
        sum.heldFiles = heldFiles_ = unmetClick;
        sum.holdId = holdId_;
        sum.heldNotRead = true;
        return Status::good();
    }
    // The walk reached its end: a hold is over, and the person's Delete All (carried out, or not needed) has done its work. The
    // snapshot is saved first: a stop in between leaves a record that a later publish finds nothing to delete for.
    if (answer.present || !own.empty()) {
        if (hooks.stopBeforeDeleteAllRemoval && hooks.stopBeforeDeleteAllRemoval()) {
            killed_ = true;
            return io("stopped before the Delete All record was removed (test)");
        }
        if (answer.present) dropDeleteAll();
        if (!own.empty()) {
            const OwnRemoval rec = readOwnRemoval();
            if (unmetOwn && rec.present && rec.kept < kMaxKeptWalks) keepOwnRemoval(rec);  // (a record that is let go leaves the next walk to ask)
            else dropOwnRemoval();
        }
    }
    endHold();
    if (oo() && !sweepFree_.empty()) {  // the unsure sweep's Free batch, then the snapshot (both inside), then the marker
        if (Status s = flushSweepFree(); !s.ok()) return s;
        if (hooks.afterSweepBatch) hooks.afterSweepBatch();
    }
    if (unsureActive()) {
        if (sweepFree_.empty()) {
            if (Status s = advanceUnsureMark(blocked); !s.ok()) return s;
        }
    }
    stoppedRestore_ = false;  // (the folder was not emptied: the stopped restore is not why anything is asked)
    finishUnsureReport(unsureNow);
    finishChoiceReport(std::move(awaitNow), std::move(awaitInfoNow), doubtSkipped);
    // The walk finished (it was not paused) and what it decided is saved: what is still in doubt is only what it could not
    // decide, so the doubt shrinks to that. Worst case: a path that is held back, left out, blocked, or unreadable at every walk
    // stays in doubt until a walk reads it (and a list that breaks, or past the limit of names, keeps all of it).
    if (doubtOn_) {
        std::set<std::string> still;
        bool all = false;
        for (const std::string &p : doubtSkipped) {
            if (doubtful(p)) still.insert(p);
            if (!doubtAll_ && !p.empty() && p.back() == '/')  // a folder skipped as a whole: what was in doubt under it stays so
                for (auto at = doubtSet_.lower_bound(p); at != doubtSet_.end() && at->compare(0, p.size(), p) == 0; ++at) still.insert(*at);
        }
        for (const std::string &b : blocked) {  // a folder that would not list, or a file the system would not describe
            if (b.empty()) { all = true; continue; }
            still.insert(b);
            still.insert(b + "/");
        }
        for (const std::string &p : still)
            if (p.find('\n') != std::string::npos) all = true;
        if (still.size() > doubtLimit()) all = true;
        doubtDone_.clear();
        doubtAll_ = all;
        doubtSet_ = all ? std::set<std::string>() : std::move(still);
        doubtOn_ = all || !doubtSet_.empty();
        (void)flushDoubt();  // a marker that stays larger than the memory is the safe side
    }
    return Status::good();
}


namespace {

bool emptyFolder(const fs::path &p) {
    std::error_code ec;
    fs::directory_iterator it(p, ec);
    return !ec && it == fs::directory_iterator();
}

}  // namespace

Status Device::pullInner(PullSummary &sum) {
    const State &drive = currentState();
    // Names on this computer's list are not brought here, and nothing here is removed, replaced, or recorded because of them.
    const std::shared_ptr<const LeaveOutList> left = leaveOut();
    forgetLeftOut(*left);
    const bool anyLeftOut = !left->empty();
    auto leftOut = [&](const std::string &path) { return anyLeftOut && left->matchesPath(path); };
    // Online-only files (design 4.4), only while the feature has been started here (oo()): a drive file this computer has no record of is not
    // brought when its folder is off, or when the policy is lost; the one rule decides the pieces the pull asks for as well. A file that has a
    // record (resident, so kept current), and the person's own conflict copy, are brought as always.
    const bool online = oo();
    OffFolders offFolders(policy_, policyLost_);
    auto heldBack = [&](const std::string &path, const FileEntry &fe, bool hasRecord) {
        if (!online || hasRecord) return false;
        if (!hydrateWant_.empty() && hydrateWant_.count(path)) return false;  // asked for by hydrate(): today's download
        if (policyLost_) return true;
        if (!offFolders.off(path)) return false;
        return !(fe.conflictCopy && fe.version.device == id_);
    };
    std::set<std::string> keptFolders;  // folders a delete by another computer did not remove, because they hold left-out files
    std::set<std::string> waiting;  // paths left alone, counted once each
    std::set<std::string> busy;     // of those, the ones another program holds open (a later pull tries them again)
    // The drive paths this disk holds under another spelling (asked of the disk, never of a table); a folder is listed once a pull.
    NameClashFinder clashes(
        [&](const std::string &folder, std::vector<std::string> &names) {
            std::error_code ec;
            for (fs::directory_iterator it(folder.empty() ? folder_ : folder_ / fs::u8path(folder), ec), end; !ec && it != end; it.increment(ec))
                names.push_back(it->path().filename().u8string());
            return !ec;
        },
        [&](const std::string &rel) {
            std::error_code ec;
            return fs::exists(fs::symlink_status(folder_ / fs::u8path(rel), ec)) && !ec;
        },
        [&](const std::string &folder, const std::string &entry, const std::string &rel) {
            std::error_code ec;
            const bool same = fs::equivalent((folder.empty() ? folder_ : folder_ / fs::u8path(folder)) / fs::u8path(entry), folder_ / fs::u8path(rel), ec);
            return same && !ec;
        },
        kNameClashListMax);
    auto noteNameClash = [&](const std::string &rel) { clashes.note(rel); };
    size_t sinceSave = 0;
    auto diskPath = [&](const std::string &rel) { return folder_ / fs::u8path(rel); };
    auto stopped = [&](const std::string &path) { return hooks.afterDiskChange && hooks.afterDiskChange(path); };
    using Clock = std::chrono::steady_clock;
    auto secondsSince = [](Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); };
    auto applied = [&]() -> Status {
        dirty_ = true;
        if (++sinceSave >= options_.saveEvery) {
            sinceSave = 0;
            const auto from = Clock::now();
            Status st = saveSnapshot();
            sum.times.save += secondsSince(from);
            if (!st.ok()) return st;
            dirty_ = false;
        }
        return Status::good();
    };
    // On any failure the progress so far is saved (the disk has moved on),
    // except when a test stops the program as if it had been killed.
    auto finish = [&](Status st, bool killed) {
        sum.waiting = waiting.size();
        sum.busyTotal = busy.size();
        sum.busy.assign(busy.begin(), busy.end());
        if (sum.busy.size() > kBusyListMax) sum.busy.resize(kBusyListMax);
        sum.nameClashTotal = clashes.total();
        sum.nameClashes.clear();
        for (const auto &kv : clashes.detail()) sum.nameClashes.push_back({kv.first, kv.second});
        if (!st.ok() && !killed && dirty_ && saveSnapshot().ok()) dirty_ = false;
        if (!killed && doubtOn_) (void)flushDoubt();  // the paths this pull placed are no longer in doubt
        return st;
    };
    const Status kStopped = io("stopped during a pull (test)");
    // Where a file goes while it is moved aside (empty: the path is too long for that). A long name goes into a folder of its own.
    auto asideName = [&](const fs::path &dest) {
        const fs::path q = asidePath(dest, toHex(id_).substr(0, 8), ++tmpCounter_, kMaxPathBytes);
        if (q.empty() || !asideMakeRoom(q)) return fs::path();
        return q;
    };
    // Waiting for a file another program holds open. `once` makes one try and says in `hold` what stopped it; it is called again
    // (kBusyPauseMs later, at most kBusyTries tries in all) while another program holds the file or the system refuses access,
    // which for a file being deleted is the same for a moment. The waiting of one pull is limited to kBusyBudgetMs in all, so
    // that a program holding hundreds of files cannot keep the pull for minutes: after that each file gets one try and no wait.
    // Nothing waits once a pause or stop was asked for. `hold` is what the last try said.
    int waitsLeft = kBusyBudgetMs / kBusyPauseMs;
    auto untilFree = [&](const std::string &path, Hold &hold, const std::function<void(Hold &)> &once, bool waitOnRefused = true) {
        for (int tries = 1;; ++tries) {
            hold = Hold::None;
            if (hooks.moveAsideBusy && hooks.moveAsideBusy(path)) hold = Hold::Open;
            else once(hold);
            if (hold == Hold::None || (hold == Hold::Refused && !waitOnRefused) || tries >= kBusyTries || waitsLeft <= 0 || pause_.load()) return;
            --waitsLeft;
            if (hooks.busyPause) hooks.busyPause(kBusyPauseMs);
            else std::this_thread::sleep_for(std::chrono::milliseconds(kBusyPauseMs));
        }
    };
    // A move that refuses to replace, waited for as above. `hold` is Open if another program still held the file at the end
    // (the result is Failed, and nothing was changed).
    auto movedWhenFree = [&](const std::string &path, const fs::path &from, const fs::path &to, Hold &hold) {
        MoveResult r = MoveResult::Failed;
        untilFree(path, hold, [&](Hold &h) { r = renameNoReplaceOnce(from, to, h); });
        return r;
    };
    // Left alone because another program holds it; counted as waiting, and listed so that the caller tries again later.
    auto leftBusy = [&](const std::string &path) {
        waiting.insert(path);
        busy.insert(path);
    };
    // (fs::remove, with a way for a test to make it refuse as a held file does)
    auto removed = [&](const std::string &path, const fs::path &file, std::error_code &ec) {
        if (hooks.removeFails && (ec = hooks.removeFails(path))) return false;
        const bool gone = fs::remove(file, ec) && !ec;
        if (gone) asideDropRoom(file);  // (a file moved aside in its own folder: the folder goes with it)
        return gone;
    };
    // The moved-aside file `q` goes back to `dest`. If something took the name in the meantime,
    // it is kept under a visible name beside it: it may be the only copy of the user's change. If it cannot go back
    // (another program holds the name), it stays under its hidden name, the path is parked (no publish takes it for deleted),
    // and every pull tries again first. True: it is back (or kept beside).
    auto putBack = [&](const std::string &path, const fs::path &q, const fs::path &dest) {
        Hold hold = Hold::None;
        MoveResult m = movedWhenFree(path, q, dest, hold);
        if (m == MoveResult::NotSupported && fileFacts(dest).kind == FileFacts::Missing) {
            std::error_code ec;
            fs::rename(q, dest, ec);
            m = ec ? MoveResult::Failed : MoveResult::Moved;
            hold = holdOf(ec);
        }
        if (m == MoveResult::Exists && keepBeside(q, dest)) {
            ++sum.keptAside;
            m = MoveResult::Moved;
        }
        if (m == MoveResult::Moved) {
            parked_.erase(path);
            asideDropRoom(q);
            return true;
        }
        parked_[path] = q;
        if (m == MoveResult::Exists && hold != Hold::Open) {  // the name is taken and no visible name could be made for the file
            ++sum.failed;
            if (sum.failures.size() < 100)
                sum.failures.push_back({path, "A file of yours was moved out of the way and could not be given a name next to this one, "
                                              "so it is still saved under a hidden name. Give this file a shorter name, and it will be tried again."});
        }
        if (hold == Hold::Open) leftBusy(path);
        else waiting.insert(path);  // (not held: the folder is gone, or access is refused; kept and tried again, nothing raised)
        return false;
    };
    // Is the file moved to `q` still what the check before the move saw (`before`) and what the
    // snapshot says? The move changes its change time, so that is not compared; size, time, identity,
    // and flag are. If the check before could not trust the file (it was read to compare), it is read again.
    auto stillTheSame = [&](const fs::path &q, const FileFacts &before, const Entry &e) {
        const FileFacts now = fileFacts(q);
        if (now.kind != FileFacts::File || now.size != before.size || now.mtimeMs != before.mtimeMs ||
            now.inode != before.inode || (hasExecutableFlag() && now.executable != before.executable))
            return false;
        if (trusted(e, before)) return true;
        ++sum.rechecked;
        Result<Recipe> cut = cutRecipe(q, crypto());
        return cut.ok() && sameRecipe(cut.value, e.recipe);
    };

    // Folders of the drive that have nothing under them: their record is explicit.
    std::unordered_set<std::string> parents;
    for (const auto &kv : drive.files)
        for (const std::string &a : ancestorsOf(kv.first)) parents.insert(a);
    for (const std::string &f : drive.folders)
        for (const std::string &a : ancestorsOf(f)) parents.insert(a);

    // Folders this device knows of that may have to go. Worked out before
    // anything is deleted, so a stopped pull's leftovers are still found.
    std::set<std::string> candidates(snap_.dirs);
    candidates.insert(snap_.folders.begin(), snap_.folders.end());
    for (const auto &kv : snap_.files)
        for (const std::string &a : ancestorsOf(kv.first)) candidates.insert(a);

    // 0. The user's files an earlier pull could not put back: again, before anything else is done to those names.
    for (const auto &kv : std::map<std::string, fs::path>(parked_)) {
        if (fileFacts(kv.second).kind != FileFacts::File) {  // (the file is not there any more: nothing to keep)
            parked_.erase(kv.first);
            asideDropRoom(kv.second);
        }
        else putBack(kv.first, kv.second, diskPath(kv.first));
    }

    // 1. Files the drive no longer has.
    std::vector<std::string> gone;
    for (const auto &kv : snap_.files)
        if (!drive.files.count(kv.first)) gone.push_back(kv.first);
    // Made safe against a stop between a file's removal and its entry's erase: every entry about to go is flagged and saved
    // first, so a record that outlives its file is never taken for a person's deletion. Entries not removed are cleared again.
    // The save is made only if some record is not already flagged in the snapshot on the disk: a survivor that stays (a held
    // file, an edited one, a folder that cannot go) was saved flagged by an earlier pull, and is not saved again by each one.
    std::set<std::string> flagged, flaggedFolders;
    // Clears the flag on the entries this step flagged and did not remove; called on every way out of the loop. (A flag the
    // snapshot on the disk still has is left there: it is harmless, a scan clears it, and a later pull needs no new save.)
    auto unflag = [&]() {
        for (const std::string &path : flagged) {
            auto e = snap_.files.find(path);
            if (e != snap_.files.end() && e->second.unverified) {
                e->second.unverified = false;
                if (!savedUnverifiedFiles_.count(path)) dirty_ = true;
            }
        }
        flagged.clear();
    };
    // The same for the folder records step 2 may remove: a folder of the drive's that is gone from it and is on the disk (it
    // may hold files that step 1 removes, so it need not be empty yet). (Called where the folder loop ends without a stop; a
    // stopped or failed pull leaves them flagged until a scan sees the folder.)
    auto unflagFolders = [&]() {
        for (const std::string &f : flaggedFolders)
            if (snap_.folders.count(f) && snap_.unverifiedFolders.erase(f) && !savedUnverifiedFolders_.count(f)) dirty_ = true;
        flaggedFolders.clear();
    };
    bool needSave = false;  // a record step 1 or 2 may remove is not flagged in the snapshot on the disk yet
    for (const std::string &path : gone) {
        if (parked_.count(path)) continue;  // the user's file, not touched by this step
        Entry &e = snap_.files.at(path);
        if (!e.unverified) { e.unverified = true; flagged.insert(path); }
        if (!savedUnverifiedFiles_.count(path)) needSave = true;
    }
    for (const std::string &f : snap_.folders) {
        if (drive.folders.count(f) && !drive.files.count(f)) continue;
        if (fileFacts(diskPath(f)).kind != FileFacts::Folder) continue;
        if (!snap_.unverifiedFolders.count(f)) flaggedFolders.insert(f);
        if (!savedUnverifiedFolders_.count(f)) needSave = true;
    }
    for (const std::string &f : flaggedFolders) snap_.unverifiedFolders.insert(f);
    if (needSave) {
        const auto from = Clock::now();
        Status st = saveSnapshot();
        sum.times.save += secondsSince(from);
        if (!st.ok()) {
            unflag();
            unflagFolders();
            return finish(st, false);
        }
        dirty_ = false;
    }
    for (const std::string &path : gone) {
        if (pause_.load()) {  // between files: the waiting for a held file is not made longer by the files after it
            sum.paused = true;
            break;
        }
        if (parked_.count(path)) continue;  // the user's file, not back yet: not gone
        auto it = snap_.files.find(path);
        const FileFacts f = fileFacts(diskPath(path));
        if (f.kind == FileFacts::Missing) {  // gone on both sides
            snap_.files.erase(it);
            dirty_ = true;
            continue;
        }
        if (!unchangedOnDisk(diskPath(path), f, it->second, &sum.rechecked)) {
            waiting.insert(path);
            continue;
        }
        for (const std::string &a : ancestorsOf(path)) snap_.dirs.insert(a);
        std::error_code ec;
        if (hooks.afterLastCheck) hooks.afterLastCheck(path);
        // Moved aside first, then looked at again, so an edit in the instant since the last look is seen.
        const fs::path dest = diskPath(path), q = asideName(dest);
        if (q.empty()) {  // no room for a second name (the path is too long): the file stays, and a later pull tries again
            waiting.insert(path);
            continue;
        }
        Hold hold = Hold::None;
        const MoveResult mv = movedWhenFree(path, dest, q, hold);
        if (mv != MoveResult::Moved) asideDropRoom(q);
        if (mv == MoveResult::Moved) {
            if (hooks.afterQuarantine && hooks.afterQuarantine(path)) return finish(kStopped, true);
            if (!stillTheSame(q, f, it->second)) {
                putBack(path, q, dest);
                waiting.insert(path);
                continue;
            }
            if (!removed(path, q, ec)) {
                const bool held = holdOf(ec) == Hold::Open;
                putBack(path, q, dest);
                if (held) leftBusy(path);
                else waiting.insert(path);
                continue;
            }
        } else if (mv != MoveResult::NotSupported || !removed(path, dest, ec)) {
            if (hold == Hold::Open || (mv == MoveResult::NotSupported && holdOf(ec) == Hold::Open)) leftBusy(path);
            else waiting.insert(path);
            continue;
        }
        if (stopped(path)) return finish(kStopped, true);
        snap_.files.erase(it);
        ++sum.deleted;
        if (observer.applied) observer.applied(path, Note::Deleted, std::string(), std::string(), 0, 0);
        if (Status st = applied(); !st.ok()) {
            unflag();
            return finish(st, false);
        }
    }
    unflag();

    // True if everything in the folder is a name on the list (or a folder kept for holding some).
    auto holdsOnlyLeftOut = [&](const std::string &folder, const std::set<std::string> &kept) {
        std::error_code ec;
        fs::directory_iterator it(diskPath(folder), ec), end;
        if (ec) return false;
        for (; it != end; it.increment(ec)) {
            const std::string name = it->path().filename().u8string();
            if (left->matches(name) || kept.count(folder + "/" + name)) continue;
            return false;
        }
        return !ec;
    };

    // 2. Folders the drive no longer has, deepest first, only if empty.
    for (auto it = candidates.rbegin(); it != candidates.rend(); ++it) {
        const std::string &f = *it;
        if (drive.folders.count(f) && !drive.files.count(f)) continue;
        const FileFacts facts = fileFacts(diskPath(f));
        if (facts.kind == FileFacts::Missing) {
            if (snap_.folders.erase(f) + snap_.dirs.erase(f) != 0) dirty_ = true;
            snap_.unverifiedFolders.erase(f);
            continue;
        }
        if (facts.kind != FileFacts::Folder) continue;
        if (!emptyFolder(diskPath(f))) {
            if (anyLeftOut && holdsOnlyLeftOut(f, keptFolders)) {  // not waiting for anything: it stays, with what it holds
                keptFolders.insert(f);
                ++sum.foldersKept;
                continue;
            }
            waiting.insert(f);
            continue;
        }
        std::error_code ec;
        if (!removed(f, diskPath(f), ec)) {
            if (holdOf(ec) == Hold::Open) leftBusy(f);  // (not waiting for anything else: it is looked at again by a later pull)
            continue;
        }
        if (stopped(f)) return finish(kStopped, true);
        snap_.dropFolder(f);
        snap_.dirs.erase(f);
        ++sum.foldersRemoved;
        if (Status st = applied(); !st.ok()) return finish(st, false);
    }
    unflagFolders();

    // Makes the folders above a path and the folder itself. False if a file
    // (or anything else) is in the way.
    auto makeFolders = [&](const std::string &rel, bool includeSelf) {
        std::vector<std::string> chain = ancestorsOf(rel);
        if (includeSelf) chain.push_back(rel);
        for (const std::string &f : chain) {
            const FileFacts facts = fileFacts(diskPath(f));
            if (facts.kind == FileFacts::Folder) continue;
            if (facts.kind != FileFacts::Missing) {
                noteNameClash(f);   // (a clash only if the thing in the way is the same place under another spelling)
                return false;
            }
            std::error_code ec;
            if (!fs::create_directory(diskPath(f), ec) || ec) return false;
            snap_.dirs.insert(f);
            dirty_ = true;
            ++sum.foldersMade;
        }
        return true;
    };

    // 3. Folders of the drive that have nothing under them, parents first.
    for (const std::string &f : drive.folders) {
        if (parents.count(f) || drive.files.count(f)) continue;
        if (leftOut(f)) { ++sum.leftOut; continue; }
        if (!makeFolders(f, true)) {
            waiting.insert(f);
            continue;
        }
        snap_.addFolder(f, false);  // the folder was just made (or is there): seen
        dirty_ = true;
        if (stopped(f)) return finish(kStopped, true);
        if (Status st = applied(); !st.ok()) return finish(st, false);
    }

    // 4. Files, parents before children. They are restored a group at a time
    // (as many as one snapshot save covers): all to temporary names, then ONE
    // call makes the whole group durable, then each is checked once more and
    // renamed, then the snapshot is saved. Durable before the rename is what
    // keeps a power cut from leaving an empty file that publish would journal
    // as the user's edit; doing it once per group instead of once per file is
    // what makes thousands of small files fast.
    FileStore fstore(*store_, index_, options_.packTarget, crypto(), transferPool());
    fstore.setPause(&pause_, &pauseWake_);
    if (hooks.pieceOpened || hooks.connectionsChanged) {
        FileStore::Probe probe;
        probe.opened = hooks.pieceOpened;
        probe.connectionsChanged = hooks.connectionsChanged;
        fstore.setProbe(probe);
    }
    FileStore::RestoreOptions streamOptions = fetchSettings();
    bool indexRefreshed = false;
    bool retriedAfterFailure = false;
    struct Pending {
        std::string path;
        const FileEntry *fe;
        fs::path dest, tmp;
        const Recipe *old = nullptr;  // the recipe of the version on disk at `dest`, which this device's record says is unchanged
    };
    // Every file this pull restores, in order, and the announced packs they find their pieces in (with the
    // number of the first file that names each). One restore covers them all; its finished files come back in
    // groups (as many as one snapshot save covers) while the fetches go on: each group is made durable by ONE
    // call, then each file is checked once more and renamed, then the snapshot is saved. Durable before the
    // rename is what keeps a power cut from leaving an empty file that publish would journal as the user's
    // edit; doing it once per group instead of once per file is what makes thousands of small files fast.
    std::vector<Pending> everything;
    std::vector<std::pair<std::string, size_t>> hintAt;
    std::set<std::string> hintSeen;
    std::vector<Pending> work;  // the files that fit on the disk
    std::set<std::string> inPlace;  // paths of `work` already in place: the first one that is not is the file in flight
    size_t firstNotInPlace = 0;
    Status groupStatus;
    bool groupKilled = false;
    double callbackSeconds = 0;
    // A group of finished files (numbers in `work`): durable, then renamed, then saved. True: the pull must end now, with groupStatus.
    auto runGroup = [&](const std::vector<size_t> &part) -> bool {
        if (part.empty()) return false;
        std::error_code ec;
        ++sum.times.groups;
        std::vector<Pending> ready;
        for (size_t i : part) ready.push_back(work[i]);
        std::vector<fs::path> toSync;
        std::vector<Pending> synced;
        for (const Pending &w : ready) {
            if (!setModifiedTime(w.tmp, w.fe->mtimeMs) || !setExecutable(w.tmp, w.fe->executable)) {
                ++sum.failed;
                fs::remove(w.tmp, ec);
                continue;
            }
            synced.push_back(w);
            toSync.push_back(w.tmp);
        }
        if (hooks.stopAfterGroupRestored && hooks.stopAfterGroupRestored()) {
            groupStatus = kStopped;
            groupKilled = true;
            return true;
        }
        // (restoreMany() already made the big files durable as they were written)
        const auto syncFrom = Clock::now();
        const bool durable = !synced.empty() && !(hooks.failGroupSync && hooks.failGroupSync()) && syncFiles(toSync);
        sum.times.groupSync += secondsSince(syncFrom);
        if (!synced.empty() && !durable) {
            // Nothing is renamed: a file not known to be on stable storage must not take a name.
            for (const Pending &w : synced) fs::remove(w.tmp, ec);
            groupStatus = io("cannot make the restored files durable");
            return true;
        }
        // Written down before any of them takes its name: what each file is (version, size, time, identity), so that a stop
        // between the rename and the snapshot leaves the next start knowing what this pull placed. A write that fails stops
        // the group before it renames anything, like a failed sync.
        if (!synced.empty()) {
            // With oo(): the same facts go into the index of the reserved folder (the data folder: a rewind of the state folder cannot rewind
            // it), flushed before the first rename, so that a path a person freed and this pull brings back is never taken for a freed one
            // (the start-up reconcile skips a path whose newest line is H), and a file placed with no snapshot behind it is found again.
            if (online) {
                std::vector<SpareLine> hl;
                for (const Pending &w : synced) {
                    const FileFacts tf = fileFacts(w.tmp);
                    SpareLine l;
                    l.kind = 'H';
                    l.atMs = clockMs();
                    l.path = w.path;
                    l.version = w.fe->version;
                    l.size = tf.size;
                    l.mtimeMs = tf.mtimeMs;
                    hl.push_back(std::move(l));
                }
                if (Status hs = appendFreedIndex(folder_, id_, hl); !hs.ok()) {
                    for (const Pending &w : synced) fs::remove(w.tmp, ec);
                    groupStatus = hs;
                    return true;
                }
                if (hooks.afterHLine && hooks.afterHLine()) {
                    groupStatus = kStopped;
                    groupKilled = true;
                    return true;
                }
            }
            const size_t before = placing_.size();
            for (const Pending &w : synced) {
                const FileFacts tf = fileFacts(w.tmp);
                placing_.push_back({w.path, w.fe->version, tf.size, tf.mtimeMs, tf.inode, tf.executable});
            }
            placingOpen_ = true;
            if (Status ws = writePlacing(); !ws.ok()) {
                placing_.resize(before);
                placingOpen_ = false;
                for (const Pending &w : synced) fs::remove(w.tmp, ec);
                groupStatus = ws;
                return true;
            }
        }
        if (hooks.stopAfterGroupDurable && hooks.stopAfterGroupDurable()) {
            groupStatus = kStopped;
            groupKilled = true;
            return true;
        }
        const auto renameFrom = Clock::now();
        const double saved0 = sum.times.save;
        std::set<fs::path> parentsToSync;
        size_t renamed = 0;
        std::set<std::string> placedHere;
        for (const Pending &w : synced) {
            const std::string &path = w.path;
            const FileEntry &fe = *w.fe;
            if (hooks.beforeRename) hooks.beforeRename(path);
            // Look again: the user may have changed it while the pieces came in. A change in the
            // instant after this look is caught below, when the file is moved aside and looked at once more.
            auto h = snap_.files.find(path);
            const FileFacts f = fileFacts(w.dest);
            const bool safe = h == snap_.files.end() ? f.kind == FileFacts::Missing
                                                     : unchangedOnDisk(w.dest, f, h->second, &sum.rechecked);
            if (!safe) {
                waiting.insert(path);
                fs::remove(w.tmp, ec);
                noteNameClash(path);
                continue;
            }
            if (hooks.afterLastCheck) hooks.afterLastCheck(path);
            // The name is never given away by a plain rename: a file there is first moved aside
            // and looked at again, and the new file takes the name only if it is free.
            fs::path q;
            if (h == snap_.files.end()) {
                Hold hold = Hold::None;
                MoveResult in = movedWhenFree(path, w.tmp, w.dest, hold);
                if (in == MoveResult::NotSupported) {
                    fs::rename(w.tmp, w.dest, ec);
                    in = ec ? MoveResult::Failed : MoveResult::Moved;
                    hold = holdOf(ec);
                }
                if (in != MoveResult::Moved) {  // a file appeared in the instant since the look, or a program holds the new file
                    fs::remove(w.tmp, ec);
                    if (hold == Hold::Open) leftBusy(path);
                    else waiting.insert(path);
                    continue;
                }
            } else {
                q = asideName(w.dest);
                if (q.empty()) {  // no room for a second name (the path is too long): the file stays, the fetched copy is dropped
                    fs::remove(w.tmp, ec);
                    waiting.insert(path);
                    continue;
                }
                Hold hold = Hold::None;
                const MoveResult mv = movedWhenFree(path, w.dest, q, hold);
                if (mv != MoveResult::Moved) asideDropRoom(q);
                if (mv == MoveResult::Exists || mv == MoveResult::Failed) {
                    // Another program holds the file: it stays as it is, the fetched copy is dropped, and a later pull tries again.
                    fs::remove(w.tmp, ec);
                    if (hold == Hold::Open) leftBusy(path);
                    else waiting.insert(path);
                    continue;
                }
                if (mv == MoveResult::NotSupported) {  // no such call here: one last look was all there was
                    q.clear();
                    fs::rename(w.tmp, w.dest, ec);
                    if (ec) {
                        const bool held = holdOf(ec) == Hold::Open;
                        fs::remove(w.tmp, ec);
                        if (held) leftBusy(path);
                        else waiting.insert(path);
                        continue;
                    }
                } else {
                    if (hooks.afterQuarantine && hooks.afterQuarantine(path)) {
                        groupStatus = kStopped;
                        groupKilled = true;
                        return true;
                    }
                    if (!stillTheSame(q, f, h->second)) {
                        fs::remove(w.tmp, ec);
                        putBack(path, q, w.dest);
                        waiting.insert(path);
                        continue;
                    }
                    Hold inHold = Hold::None;
                    const MoveResult in = movedWhenFree(path, w.tmp, w.dest, inHold);
                    if (in != MoveResult::Moved) {
                        // A file took the name in the instant between: it stays. What was moved aside is
                        // what was last synced, which the bucket has, so it can go.
                        fs::remove(w.tmp, ec);
                        if (in == MoveResult::Exists) removeAside(q, ec);
                        else putBack(path, q, w.dest);
                        if (inHold == Hold::Open) leftBusy(path);
                        else waiting.insert(path);
                        continue;
                    }
                }
            }
            parentsToSync.insert(w.dest.parent_path());
            if (stopped(path)) {
                groupStatus = kStopped;
                groupKilled = true;
                return true;
            }
            if (!q.empty()) removeAside(q, ec);
            const FileFacts now = fileFacts(w.dest);
            Entry e;
            e.mtimeMs = now.mtimeMs;
            e.executable = hasExecutableFlag() ? now.executable : fe.executable;
            e.version = fe.version;
            e.recipe = fe.recipe();
            e.conflictCopy = fe.conflictCopy;
            stamp(e, now, clockMs());
            snap_.files[path] = std::move(e);
            doubtSettled(path);
            ++sum.fetched;
            if (!hydrateWant_.empty() && hydrateWant_.count(path)) ++sum.hydrated;
            placedHere.insert(path);
            ++progress_.filesDone;
            progress_.bytesDone += fe.recipe().size;
            inPlace.insert(path);
            while (firstNotInPlace < work.size() && inPlace.count(work[firstNotInPlace].path)) ++firstNotInPlace;
            progress_.setCurrentFile(firstNotInPlace < work.size() ? work[firstNotInPlace].path : std::string());
            if (observer.applied)
                observer.applied(path, w.old ? Note::Changed : Note::Added, fe.batch ? fe.batch->deviceName : std::string(), fe.conflictCopy ? fe.conflictOf : std::string(), now.size, now.mtimeMs);
            ++renamed;
        }
        placingOpen_ = false;  // every entry of the group is made: the next save covers the record
        // A path of the group that took no name (it waited, a name clashed, a program held it): its H line says "placed no more". (Best effort:
        // an H line left alone is judged by its facts at the next start.)
        if (online && placedHere.size() < synced.size()) {
            std::vector<SpareLine> cl;
            for (const Pending &w : synced)
                if (!placedHere.count(w.path)) {
                    SpareLine l;
                    l.kind = 'C';
                    l.atMs = clockMs();
                    l.path = w.path;
                    cl.push_back(std::move(l));
                }
            (void)appendFreedIndex(folder_, id_, cl);
        }
        // The renames are made durable before the snapshot may say they happened.
        for (const fs::path &d : parentsToSync) syncFolder(d);
        for (size_t i = 0; i < renamed; ++i)
            if (Status s2 = applied(); !s2.ok()) {
                groupStatus = s2;
                return true;
            }
        sum.times.rename += secondsSince(renameFrom) - (sum.times.save - saved0);
        return false;
    };
    // Which batches have the larger part of their data wanted by this pull: their announced packs are fetched
    // whole, with no separate read of an index (restoreMany() takes the index from the pack itself). The batch's
    // own size is the sizes of its files, the wanted part the sizes of those of them that this pull restores.
    // A batch's own data is the pieces it stored first (a piece already stored by an earlier batch is not stored
    // again), so its size is the bytes of those, and the part this pull wants is the bytes of those among the
    // pieces of the files it restores: an old batch whose pieces the newest versions still use is wanted, though
    // none of its own versions is.
    std::unordered_set<Fingerprint, FingerprintHash> wantedPieces;
    for (const auto &kv : drive.files) {
        auto have = snap_.files.find(kv.first);
        if (heldBack(kv.first, kv.second, have != snap_.files.end())) continue;
        if (have == snap_.files.end() || have->second.version != kv.second.version)
            for (const RecipePiece &p : kv.second.recipe().pieces) wantedPieces.insert(p.fp);
    }
    std::map<const Batch *, std::pair<uint64_t, uint64_t>> batchBytes;  // (stored, wanted)
    bool batchBytesKnown = false, batchBytesCapped = false;
    // Over kBatchEstimateMaxPieces distinct pieces in the history there is no set of them: the batches are judged
    // by the sizes of the versions this pull restores against the sizes of all their versions, as before.
    const uint64_t estimateMax = options_.batchEstimateMaxPieces ? options_.batchEstimateMaxPieces : kBatchEstimateMaxPieces;
    std::map<const Batch *, uint64_t> wantedVersionBytes;
    // (also when the policy turns any folder off, though no file is held back just now: a pack may hold pieces of an older version of a file there)
    bool anyHeldBack = online && (policyLost_ || policy_.defaultRule == FolderRule::Off);
    if (online && !anyHeldBack)
        for (const auto &r : policy_.byFolder) anyHeldBack = anyHeldBack || r.second == FolderRule::Off;
    for (const auto &kv : drive.files) {
        auto have = snap_.files.find(kv.first);
        if (heldBack(kv.first, kv.second, have != snap_.files.end())) {
            anyHeldBack = true;
            continue;
        }
        if (have == snap_.files.end() || have->second.version != kv.second.version) wantedVersionBytes[kv.second.batch.get()] += kv.second.recipe().size;
    }
    streamOptions.wantedOnly = anyHeldBack;  // (the same predicate: a request takes in the bytes of held-back files only where most of it is wanted)
    std::map<const Batch *, bool> wholeBatch;
    auto wholeLikely = [&](const Batch *b) {
        if (!batchBytesKnown) {
            batchBytesKnown = true;
            std::unordered_set<Fingerprint, FingerprintHash> seen;
            std::vector<const Batch *> inOrder;  // oldest first, as the drive's clock has it
            for (const auto &bp : drive_->batches()) inOrder.push_back(bp.get());
            std::stable_sort(inOrder.begin(), inOrder.end(), [](const Batch *x, const Batch *y) { return x->lamport < y->lamport; });
            for (const Batch *bp : inOrder) {
                for (const Change &c : bp->changes) {
                    if (c.kind != Change::Put) continue;
                    for (const RecipePiece &p : c.recipe.pieces) {
                        if (!seen.insert(p.fp).second) continue;
                        if (seen.size() > estimateMax) {
                            batchBytesCapped = true;
                            break;
                        }
                        batchBytes[bp].first += p.length;
                        if (wantedPieces.count(p.fp)) batchBytes[bp].second += p.length;
                    }
                    if (batchBytesCapped) break;
                }
                if (batchBytesCapped) break;
            }
            if (batchBytesCapped) {
                batchBytes.clear();
                if (hooks.batchEstimateCapped) hooks.batchEstimateCapped();
            }
        }
        auto it = wholeBatch.find(b);
        if (it != wholeBatch.end()) return it->second;
        if (batchBytesCapped) {
            uint64_t total = 0;
            for (const Change &c : b->changes)
                if (c.kind == Change::Put) total += c.recipe.size;
            return wholeBatch[b] = !b->packs.empty() && total != 0 && wantedVersionBytes[b] * kWholePackShare >= total;
        }
        const auto bb = batchBytes[b];
        return wholeBatch[b] = !b->packs.empty() && bb.first != 0 && bb.second * kWholePackShare >= bb.first;
    };
    // Whether a pack is one the restore is sure to fetch whole: it is announced by a batch most of whose data this
    // pull wants. (Its owners are found once, when first asked.)
    std::map<std::string, const Batch *> packOwner;
    bool ownersKnown = false;
    const std::function<bool(const std::string &)> wholeKey = [&](const std::string &key) {
        if (!ownersKnown) {
            ownersKnown = true;
            for (const auto &b : drive_->batches())
                for (const Fingerprint &n : b->packs) packOwner[packKeyOfName(n)] = b.get();
        }
        auto it = packOwner.find(key);
        // Online-only: the estimate is of a batch's plain bytes, not of what its pack holds (a piece an earlier pack of this computer stored is not
        // stored again, a batch may announce several packs), so with a file held back no pack is fetched whole on it: its index (a small read)
        // says which pieces it holds, and the plan reads those, whole only when at least half the pack is wanted.
        return it != packOwner.end() && !anyHeldBack && wholeLikely(it->second);
    };
    for (const auto &kv : drive.files) {
        if (pause_.load()) {  // between files: what is finished is in place, and the group below is run
            sum.paused = true;
            break;
        }
        const std::string &path = kv.first;
        const FileEntry &fe = kv.second;
        auto have = snap_.files.find(path);
        // A record made from the journal (or flagged by a removal) whose file is not on the disk holds nothing: it is dropped,
        // and the path is fetched as if this computer had no record of it.
        // (Not for a path that is parked or left out: its file is somewhere else on purpose, and its record stays.)
        if (have != snap_.files.end() && have->second.unverified && !parked_.count(path) && fileFacts(diskPath(path)).kind == FileFacts::Missing &&
            !leftOut(path)) {
            snap_.files.erase(have);
            dirty_ = true;
            have = snap_.files.end();
        }
        if (have != snap_.files.end() && have->second.version == fe.version) {
            if (have->second.conflictCopy != fe.conflictCopy) { have->second.conflictCopy = fe.conflictCopy; dirty_ = true; }
            continue;
        }
        if (leftOut(path)) { ++sum.leftOut; continue; }
        if (parked_.count(path)) continue;  // the user's file, not back yet (it is in `busy`)
        if (heldBack(path, fe, have != snap_.files.end())) {  // online-only: no look at the disk, nothing fetched
            ++(policyLost_ ? sum.policyHeld : sum.onlineOnly);
            continue;
        }
        const fs::path dest = diskPath(path);
        // Safe to replace: the very file this device synced, or nothing at all
        // when this device has no record of the path.
        auto safe = [&](const FileFacts &f) {
            auto h = snap_.files.find(path);
            if (h == snap_.files.end()) return f.kind == FileFacts::Missing;
            return unchangedOnDisk(dest, f, h->second, &sum.rechecked);
        };
        FileFacts f = fileFacts(dest);
        if (!safe(f)) {
            waiting.insert(path);
            noteNameClash(path);
            // A folder of that name that holds only left-out files can never be emptied by this computer: say so.
            if (f.kind == FileFacts::Folder && anyLeftOut && sum.blockedByLeftOut.size() < 100 && holdsOnlyLeftOut(path, keptFolders))
                sum.blockedByLeftOut.push_back(path);
            continue;
        }
        // The same bytes under a new version (a copy that was kept): only the record changes.
        if (have != snap_.files.end() && sameRecipe(have->second.recipe, fe.recipe()) &&
            (have->second.executable == fe.executable || !hasExecutableFlag())) {
            have->second.executable = fe.executable;
            have->second.version = fe.version;
            have->second.unverified = false;  // the file is here and was just looked at
            have->second.baseRecorded = false;
            have->second.base = VersionId();
            have->second.conflictCopy = fe.conflictCopy;
            doubtSettled(path);
            ++sum.adopted;
            if (Status st = applied(); !st.ok()) return finish(st, false);
            continue;
        }
        // A file another program holds open cannot be replaced, so nothing of it is fetched: the open that a replace makes is made
        // here first (and closed at once), and what is held is left for a later pull. (A hold that starts after this look is
        // found when the file is moved aside, as before.)
        if (f.kind == FileFacts::File) {
            Hold hold = Hold::None;
            untilFree(path, hold, [&](Hold &h) { h = hooks.probeHold ? hooks.probeHold(path) : holdOnFile(dest); }, false);
            if (hold == Hold::Open) {
                leftBusy(path);
                continue;
            }
        }
        // The packs the batches announced, read as the files need them; the list of packs/ only when a
        // piece is in none of them (a batch that did not announce its pack, or an announcing journal gone).
        std::set<std::string> mine;
        if (Status st = findPieces(fe, &mine, &wholeKey); !st.ok()) return finish(st, false);
        bool inIndex = true;
        for (const RecipePiece &p : fe.recipe().pieces) inIndex = inIndex && index_.contains(p.fp);
        if (!inIndex && mine.empty() && !indexRefreshed) {
            if (Status st = index_.addNewPacks(*store_, nullptr, crypto()); !st.ok()) return finish(st, false);
            pendingPacks_.clear();
            pendingSet_.clear();
            indexRefreshed = true;
        }
        if (!makeFolders(path, false)) {
            waiting.insert(path);
            continue;
        }
        for (const std::string &k : mine)
            if (hintSeen.insert(k).second) hintAt.push_back({k, everything.size()});
        everything.push_back({path, &fe, dest, dest.parent_path() / (".jd-" + toHex(id_).substr(0, 8) + "-" + std::to_string(++tmpCounter_)),
                              have != snap_.files.end() && f.kind == FileFacts::File ? &have->second.recipe : nullptr});
    }

    // Is there room? A small journal object can describe a huge file (one stored piece repeated), so the sizes a
    // pull is about to write are checked against the disk first; what does not fit waits.
    std::vector<size_t> rankOf(everything.size() + 1, 0);
    if (!everything.empty() && !sum.paused) {
        const FreeSpace space = hooks.freeSpace ? hooks.freeSpace(folder_) : freeSpace(folder_);
        uint64_t room = space.available;
        const uint64_t reserve = options_.reserveBytes ? options_.reserveBytes : std::max<uint64_t>(uint64_t(1) << 30, space.total / 20);
        for (size_t i = 0; i < everything.size(); ++i) {
            rankOf[i] = work.size();
            const uint64_t need = everything[i].fe->recipe().size;
            if (space.known && (room < reserve || need > room - reserve)) {
                ++sum.noRoom;
                continue;
            }
            room -= std::min(room, need);
            work.push_back(everything[i]);
        }
    }
    for (const Pending &w : work) {
        ++progress_.filesTotal;
        progress_.bytesTotal += w.fe->recipe().size;
    }
    if (!work.empty()) progress_.setCurrentFile(work[0].path);
    std::vector<FileStore::Hint> hints;
    for (const auto &h : hintAt) hints.push_back({h.first, rankOf[h.second]});
    auto dropAll = [&]() {
        std::error_code ec;
        for (const Pending &w : work) fs::remove(w.tmp, ec);
    };
    // One restore of the files `which` (numbers in `work`), the finished ones going to runGroup() as they come.
    bool ended = false;
    // What each file's restore has written and checked into its temporary file so far in this pull: a later call
    // for the same file (a piece located only after the first one) does not fetch it again.
    std::vector<std::vector<char>> keptPieces(work.size());
    auto restoreSome = [&](const std::vector<size_t> &which, const std::vector<FileStore::Hint> &with) {
        std::vector<FileStore::RestoreJob> jobs;
        for (size_t i : which) jobs.push_back({&work[i].fe->recipe(), work[i].tmp, work[i].old, work[i].old ? work[i].dest : fs::path(), &keptPieces[i]});
        const auto restoreFrom = Clock::now();
        const double called0 = callbackSeconds;
        const FileStore::Stats before = fstore.stats();
        std::vector<Status> got = fstore.restoreStream(jobs, with, streamOptions, [&](const std::vector<size_t> &part) {
            std::vector<size_t> numbers;
            for (size_t k : part) numbers.push_back(which[k]);
            const auto from = Clock::now();
            const bool end = runGroup(numbers);
            callbackSeconds += secondsSince(from);
            if (end) ended = true;
            return !end;
        });
        sum.times.restore += secondsSince(restoreFrom) - (callbackSeconds - called0);
        sum.times.wait += fstore.stats().wait - before.wait;
        sum.times.write += fstore.stats().write - before.write;
        sum.times.sync += fstore.stats().sync - before.sync;
        sum.reusedPieces += fstore.stats().reusedPieces - before.reusedPieces;
        sum.reusedBytes += fstore.stats().reusedBytes - before.reusedBytes;
        sum.reuseFailed += fstore.stats().reuseFailed - before.reuseFailed;
        return got;
    };
    std::vector<size_t> all(work.size());
    for (size_t i = 0; i < all.size(); ++i) all[i] = i;
    std::vector<Status> got = restoreSome(all, hints);
    if (ended) {
        if (!groupKilled) dropAll();
        return finish(groupStatus, groupKilled);
    }
    if (!hints.empty()) {
        // A piece in none of the packs read whole (an old piece, stored in the pack of an earlier batch):
        // look for it as the file loop did, and try those files again, each time asking only for the pieces
        // that are not yet written (a file keeps what it has). A file whose pieces are all located is tried once.
        std::vector<char> triedLocated(got.size(), 0);
        for (int round = 0; round < 64; ++round) {
            std::vector<size_t> which;
            std::vector<FileStore::Hint> more;
            for (size_t i = 0; i < got.size(); ++i) {
                if (got[i].code != Status::NotFound || triedLocated[i]) continue;
                std::set<std::string> found;
                if (Status st = findPieces(*work[i].fe, &found, &wholeKey); !st.ok()) {
                    dropAll();
                    groupStatus = st;
                    return finish(groupStatus, false);
                }
                bool every = true;
                for (const RecipePiece &p : work[i].fe->recipe().pieces) every = every && index_.contains(p.fp);
                std::vector<std::string> fresh;
                for (const std::string &k : found)
                    if (hintSeen.insert(k).second) fresh.push_back(k);
                if (!every && fresh.empty()) continue;  // nothing new to look in
                which.push_back(i);
                if (every) triedLocated[i] = 1;
                for (const std::string &k : fresh) more.push_back({k, which.size() - 1});
            }
            if (which.empty()) break;
            std::vector<Status> second = restoreSome(which, more);
            for (size_t k = 0; k < which.size(); ++k) got[which[k]] = second[k];
            if (ended) {
                if (!groupKilled) dropAll();
                return finish(groupStatus, groupKilled);
            }
        }
    }
    // A piece that failed its check may have been stored again by another computer, in a pack this
    // one has not listed yet: look once more at the packs, and try the failed files again.
    if (!retriedAfterFailure) {
        std::vector<size_t> again;
        for (size_t i = 0; i < got.size(); ++i)
            if (got[i].code == Status::Corrupt || got[i].code == Status::NotFound) again.push_back(i);
        if (!again.empty()) {
            retriedAfterFailure = true;
            // A pack a cleaner took (NotFound) has had its pieces stored again somewhere new: packs/ is listed once and only the indexes
            // not read yet are read (not every index again); the pieces that failed are already marked, so the retry looks elsewhere.
            // A pack that was unreadable earlier is not read again by that, which a rebuild does: any such pack means a rebuild.
            bool onlyGone = gcSeen_ && index_.unreadableCount() == 0;
            for (size_t i : again) onlyGone = onlyGone && got[i].code == Status::NotFound;
            const Status st = onlyGone ? index_.addNewPacks(*store_, nullptr, crypto()) : index_.rebuild(*store_, nullptr, crypto());
            if (!st.ok()) {
                dropAll();
                groupStatus = st;
                return finish(groupStatus, false);
            }
            pendingPacks_.clear();
            pendingSet_.clear();
            std::vector<Status> second = restoreSome(again, {});
            for (size_t k = 0; k < again.size(); ++k) got[again[k]] = second[k];
            if (ended) {
                if (!groupKilled) dropAll();
                return finish(groupStatus, groupKilled);
            }
        }
    }
    for (size_t i = 0; i < work.size(); ++i) {
        if (got[i].ok()) continue;  // finished, and handed to runGroup()
        std::error_code ec;
        fs::remove(work[i].tmp, ec);  // (a file the restore kept for another try is given up now)
        if (got[i].code == Status::Paused) {  // not fetched: the next call does it
            fs::remove(work[i].tmp, ec);
            sum.paused = true;
            continue;
        }
        if (got[i].code == Status::IoError || got[i].code == Status::Unavailable || got[i].code == Status::AccessRefused) {
            dropAll();
            groupStatus = got[i];
            return finish(groupStatus, false);
        }
        // Damaged or missing pieces, or a folder this computer may not write: this
        // file cannot be built, and the others go on.
        ++sum.failed;
        if (sum.failures.size() < 100) sum.failures.push_back({work[i].path, got[i].message});
    }
    sum.fetches = fstore.stats().fetches;
    sum.peakFetching = fstore.stats().peakFetching;
    sum.peakHeld = fstore.stats().peakHeld;
    sum.peakBusy = fstore.stats().peakBusy;
    sum.peakOpen = fstore.stats().peakOpen;
    sum.peakHeldBytes = fstore.stats().peakHeldBytes;
    if (streamOptions.tuner) sum.connectionSeconds = streamOptions.tuner->timeline();

    // A folder record whose folder is on the disk now (this pull made it, or it was there) has been seen, as the scan sees one.
    for (auto it = snap_.unverifiedFolders.begin(); it != snap_.unverifiedFolders.end();) {
        if (drive.folders.count(*it) && fileFacts(diskPath(*it)).kind == FileFacts::Folder) { it = snap_.unverifiedFolders.erase(it); dirty_ = true; }
        else ++it;
    }
    if (hooks.stopBeforeSnapshot && hooks.stopBeforeSnapshot()) return finish(kStopped, true);
    if (dirty_) {
        if (Status s2 = saveSnapshot(); !s2.ok()) return finish(s2, false);
        dirty_ = false;
    }
    return finish(Status::good(), false);
}

}  // namespace jd
