#include "sim.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iomanip>
#include <map>
#include <memory>
#include <random>
#include <sodium/randombytes.h>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <tuple>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <thread>
#include "checkpoint.h"
#include "cleaner.h"
#include "cleanplan.h"
#include "cleanread.h"
#include "gcguard.h"
#include "hold.h"
#include "cutter.h"
#include "device.h"
#include "drivestate.h"
#include "fingerprint.h"
#include "freedindex.h"
#include "history.h"
#include "journal.h"
#include "leaveout.h"
#include "roster.h"
#include "memstore.h"
#include "pack.h"
#include "pieceindex.h"
#include "platform.h"

namespace jd {
// The simulator only: what a Device keeps private and the cleaner's side of it needs (settling the computer's own writer state, taking a hold).
struct DeviceReaderAccess {
    static std::unique_ptr<HoldKeeper> makeHold(Device &d) { return d.makeHold(); }
};
}  // namespace jd

namespace jdsim {

using namespace jd;
namespace fs = std::filesystem;

namespace {

// ---------------------------------------------------------------- repeatable randomness

// The engine's nonces, key numbers, and new computer ids come from libsodium's randombytes.
// While a run is going they come from a stream made from the seed instead, so the same seed seals
// the same bytes. Outside a run the system's random source is used again.
struct DetRandom {
    bool active = false;
    uint64_t state = 0;
    std::random_device rd;
    uint64_t next() {
        uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
};
DetRandom gDet;
const char *detName() { return "jeffdrive-sim"; }
uint32_t detRandom() {
    uint32_t v;
    randombytes_buf(&v, sizeof v);
    return v;
}
void detStir() {}
uint32_t detUniform(const uint32_t upper) {
    if (upper < 2) return 0;
    const uint32_t min = uint32_t(-upper) % upper;
    uint32_t r;
    do r = detRandom(); while (r < min);
    return r % upper;
}
void detBuf(void *const buf, const size_t size) {
    uint8_t *out = static_cast<uint8_t *>(buf);
    for (size_t i = 0; i < size;) {
        uint64_t v = gDet.active ? gDet.next() : (uint64_t(gDet.rd()) << 32) ^ gDet.rd();
        for (int k = 0; k < 8 && i < size; ++k, ++i) out[i] = uint8_t(v >> (8 * k));
    }
}
int detClose() { return 0; }
randombytes_implementation gDetImpl = {detName, detRandom, detStir, detUniform, detBuf, detClose};

// The pretend clock: far in the future, so that no file ever counts as "changed just now"
// (the engine trusts an unchanged size, time, change time, and identity), and one second a step.
constexpr int64_t kClockBase = 4102488000000LL;  // 2100-01-01 12:00 UTC

// The crypto of the run going on, for the fingerprints the sim makes itself.
const DriveCrypto *gCrypto = nullptr;

// ---------------------------------------------------------------- the bucket

// Thrown from inside a request (or a test hook) to stop the program where it
// stands, as a power cut would: nothing after that point runs.
struct PowerCut {};

// One computer's view of the shared bucket. It can make one request fail
// (not carried out, or carried out with the answer lost) or cut the power
// right after one.
// --no-stamp: the sim's store answers a put of a stamp object ("stamp/<id>", engine/protocol.h) with success and keeps nothing, counts nothing,
// and draws no fault, so a run is comparable hash for hash with one from a build that has no stamp. It lives here, in the sim's own store,
// so that the engine and the app carry no test switch (the old checks build their own Device options but all go through this store).
static bool gSimDropsStamp = false;

class SimStore : public ObjectStore {
public:
    explicit SimStore(ObjectStore &inner) : inner_(inner) {}
    void arm(int failAt, bool carriedOut, int cutAfter) {
        seen = 0;
        failAt_ = failAt;
        carriedOut_ = carriedOut;
        cutAfter_ = cutAfter;
        failed = cut = false;
    }
    void disarm() { failAt_ = 0; cutAfter_ = 0; }
    int seen = 0;
    bool failed = false, cut = false;
    uint64_t puts = 0, removes = 0, requests = 0;
    int staleRoster = 0;  // roster reads that still answer "not there" (stale reads of the bucket)
    bool ignoreCondition = false;  // a store that does not honor "put only if absent" for the roster
    // The oracle's look at what this computer wrote (no-stale-put): called after every successful put of an object, with its key and bytes.
    // It only reads; it never changes a request, a count, or a result.
    std::function<void(const std::string &, const Bytes &)> onPut;
    // The request log of reads (off-means-off): called after every range read that answered, with the key, the offset and length asked, and the bytes answered.
    // It only reads; it never changes a request, a count, or a result.
    std::function<void(const std::string &, uint64_t, uint64_t, uint64_t)> onRead;
    // Retention runs: the store passes on the service's LastModified and Date (the default of an ObjectStore answers with no times and the
    // computer's own clock, which is what every other run keeps).
    bool passTimes = false;
    // Retention runs: called with the key before a removal under packs/ or trash/ is carried out (the judgement of the removal: see judgeRemoval in
    // sim.cpp). It may throw (a lost piece fails the run); it changes no request, count, or result.
    std::function<void(const std::string &)> beforeRemove;
    Result<std::vector<ListedObject>> listTimed(const std::string &p, const std::string &s, size_t n) override {
        if (!passTimes) return ObjectStore::listTimed(p, s, n);
        int a = before();
        if (a == 1) return bad<Result<std::vector<ListedObject>>>();
        auto r = inner_.listTimed(p, s, n);
        if (a == 2) return bad<Result<std::vector<ListedObject>>>();
        after();
        return r;
    }
    Result<int64_t> serviceTime() override { return passTimes ? inner_.serviceTime() : ObjectStore::serviceTime(); }

    Status put(const std::string &k, const Bytes &d) override {
        if (gSimDropsStamp && k.compare(0, 6, "stamp/") == 0) {
            // A sealed stamp (longer than the 20 plain bytes) took its 24-byte nonce, three draws, from the run's random stream before it got here:
            // they are given back, so that everything that is drawn after it is what a build without a stamp draws.
            if (d.size() > 20) gDet.state -= 3 * 0x9E3779B97F4A7C15ULL;
            return Status::good();
        }
        int a = before();
        ++puts;
        if (a == 1) return bad<Status>();
        Status s = inner_.put(k, d);
        if (s.ok() && onPut) onPut(k, d);
        if (a == 2) return bad<Status>();
        after();
        return s;
    }
    Status putIfAbsent(const std::string &k, const Bytes &d) override {
        int a = before();
        ++puts;
        if (a == 1) return bad<Status>();
        Status s = ignoreCondition && k.compare(0, 7, "roster/") == 0 ? inner_.put(k, d) : inner_.putIfAbsent(k, d);
        if (s.ok() && onPut) onPut(k, d);
        if (a == 2) return bad<Status>();
        after();
        return s;
    }
    Result<Bytes> get(const std::string &k) override {
        int a = before();
        if (a == 1) return bad<Result<Bytes>>();
        auto r = inner_.get(k);
        if (a == 2) return bad<Result<Bytes>>();
        after();
        return r;
    }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override {
        int a = before();
        if (a == 1) return bad<Result<Bytes>>();
        auto r = inner_.getRange(k, o, l);
        if (onRead && r.ok()) onRead(k, o, l, r.value.size());
        // A stale read: the roster entry that is there is not yet shown (the next few asks answer "not there").
        if (staleRoster > 0 && k.compare(0, 7, "roster/") == 0 && r.ok()) {
            --staleRoster;
            r = Result<Bytes>();
            r.status = Status::error(Status::NotFound, "stale read");
        }
        if (a == 2) return bad<Result<Bytes>>();
        after();
        return r;
    }
    Result<Tail> getTail(const std::string &k, uint64_t l) override {
        int a = before();
        if (a == 1) return bad<Result<Tail>>();
        auto r = inner_.getTail(k, l);
        if (a == 2) return bad<Result<Tail>>();
        after();
        return r;
    }
    Result<bool> exists(const std::string &k) override {
        int a = before();
        if (a == 1) return bad<Result<bool>>();
        auto r = inner_.exists(k);
        if (a == 2) return bad<Result<bool>>();
        after();
        return r;
    }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &s, size_t n) override {
        int a = before();
        if (a == 1) return bad<Result<std::vector<std::string>>>();
        auto r = inner_.list(p, s, n);
        if (a == 2) return bad<Result<std::vector<std::string>>>();
        after();
        return r;
    }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override {
        int a = before();
        if (a == 1) return bad<Result<std::vector<std::string>>>();
        auto r = inner_.listFolders(p, n);
        if (a == 2) return bad<Result<std::vector<std::string>>>();
        after();
        return r;
    }
    Status remove(const std::string &k) override {
        int a = before();
        ++removes;
        if (a == 1) return bad<Status>();
        if (beforeRemove && (k.compare(0, 6, "packs/") == 0 || k.compare(0, 6, "trash/") == 0)) beforeRemove(k);
        Status s = inner_.remove(k);
        if (a == 2) return bad<Status>();
        after();
        return s;
    }

private:
    // 0: go on; 1: fail without doing it; 2: do it, then report a failure.
    int before() {
        ++seen;
        ++requests;
        if (failAt_ != 0 && seen == failAt_) {
            failed = true;
            return carriedOut_ ? 2 : 1;
        }
        return 0;
    }
    void after() {
        if (cutAfter_ != 0 && seen == cutAfter_) {
            cut = true;
            throw PowerCut();
        }
    }
    static void set(Status &s) { s = Status::error(Status::IoError, "injected failure"); }
    template <class T> static void set(T &r) { r.status = Status::error(Status::IoError, "injected failure"); }
    template <class T> static T bad() { T t; set(t); return t; }
    ObjectStore &inner_;
    int failAt_ = 0, cutAfter_ = 0;
    bool carriedOut_ = false;
};

// What the bucket would hold without the sim's own damage: the sim reads the journals through this,
// so a flipped batch (until it is put back) still reads as it was written.
class TruthStore : public ObjectStore {
public:
    explicit TruthStore(jdtest::MemStore &m) : m_(m) {}
    std::map<std::string, Bytes> over;
    Status put(const std::string &k, const Bytes &d) override { return m_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { return m_.putIfAbsent(k, d); }
    Result<Bytes> get(const std::string &k) override { return getRange(k, 0, UINT64_MAX); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override {
        auto it = over.find(k);
        if (it == over.end()) return m_.getRange(k, o, l);
        jdtest::MemStore tmp;
        tmp.objects[k] = it->second;
        return tmp.getRange(k, o, l);
    }
    Result<Tail> getTail(const std::string &k, uint64_t l) override {
        auto it = over.find(k);
        if (it == over.end()) return m_.getTail(k, l);
        jdtest::MemStore tmp;
        tmp.objects[k] = it->second;
        return tmp.getTail(k, l);
    }
    Result<bool> exists(const std::string &k) override { return m_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &s, size_t n) override { return m_.list(p, s, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return m_.listFolders(p, n); }
    Status remove(const std::string &k) override { return m_.remove(k); }

private:
    jdtest::MemStore &m_;
};

// The second exemption of no-stale-put (a put the engine could not have known to be stale): from the bucket as the simulator knows it,
// `all` the journal batches as they were written (what `truth` reads) and `flipped` the keys of the batches a bit flip hides right now.
// A journal is read as the prefix before its first flipped batch, so every batch of that journal from there on is unreadable. True
// only when BOTH hold: (1) no readable batch (the batch the put is judged in left out) has a change at `path`, and (2) `pointed`, the
// version of the deletion or newer file the check complains about, is in a batch that is unreadable now.
bool hiddenPastExempts(const std::vector<Batch> &all, const std::set<std::string> &flipped, const std::string &path, const DeviceId &exceptDevice,
                       uint64_t exceptSequence, const VersionId &pointed) {
    if (pointed.none()) return false;
    std::map<DeviceId, uint64_t> firstFlipped;
    for (const Batch &b : all)
        if (flipped.count(journalKey(b.device, b.sequence))) {
            auto it = firstFlipped.find(b.device);
            if (it == firstFlipped.end() || b.sequence < it->second) firstFlipped[b.device] = b.sequence;
        }
    auto readable = [&](const Batch &b) {
        const auto it = firstFlipped.find(b.device);
        return it == firstFlipped.end() || b.sequence < it->second;
    };
    bool pointedHidden = false;
    for (const Batch &b : all) {
        if (b.device == exceptDevice && b.sequence == exceptSequence) continue;
        if (b.device == pointed.device && b.sequence == pointed.sequence) pointedHidden = !readable(b);
        if (!readable(b)) continue;
        for (const Change &c : b.changes)
            if (c.path == path) return false;  // a readable record mentions the name
    }
    return pointedHidden;
}

// The third exemption of no-stale-put (owner ruling, Dec 19; a computer that lost its records put bytes that had arrived on its own disk, and the
// drive's history of the name is unreadable, so it could not have been told the put was stale). Judged here on the history alone, with the same
// `all` and `flipped` as above: true only when (a) no readable batch (the batch the put is judged in left out) has a change at `path`, and (b) at
// least one batch that has a change at `path` is unreadable now. Any readable record of the name keeps the old judgment. The caller adds the other
// two conditions (the put has base none; its key is one that arrived on that computer's disk).
bool unreadableHistoryExempt(const std::vector<Batch> &all, const std::set<std::string> &flipped, const std::string &path, const DeviceId &exceptDevice,
                             uint64_t exceptSequence) {
    std::map<DeviceId, uint64_t> firstFlipped;
    for (const Batch &b : all)
        if (flipped.count(journalKey(b.device, b.sequence))) {
            auto it = firstFlipped.find(b.device);
            if (it == firstFlipped.end() || b.sequence < it->second) firstFlipped[b.device] = b.sequence;
        }
    bool unreadableMentions = false;
    for (const Batch &b : all) {
        if (b.device == exceptDevice && b.sequence == exceptSequence) continue;
        const auto it = firstFlipped.find(b.device);
        const bool readable = it == firstFlipped.end() || b.sequence < it->second;
        for (const Change &c : b.changes) {
            if (c.path != path) continue;
            if (readable) return false;
            unreadableMentions = true;
        }
    }
    return unreadableMentions;
}

// What a computer's own earlier put leaves at a path: where it sits in the bucket and the arrival tick that stood before it.
struct OwnArrival {
    DeviceId device;
    uint64_t sequence = 0;
    uint64_t before = 0;
};

// The arrival tick clause (iii) judges against: `tick` is the last arrival at the path; when it came from the computer's own put
// (`own` set) whose batch is unreadable now (same notion as hiddenPastExempts: its journal is flipped at or before that batch), a
// computer's own upload in an unreadable record does not count as the file having arrived, so the earlier arrival (`own->before`) stands.
uint64_t effectiveArrival(const std::set<std::string> &flippedBatches, const std::vector<Batch> &all, const OwnArrival *own, uint64_t tick) {
    if (!own) return tick;
    for (const Batch &b : all)
        if (b.device == own->device && b.sequence <= own->sequence && flippedBatches.count(journalKey(b.device, b.sequence))) return own->before;
    return tick;
}

// ---------------------------------------------------------------- helpers

Bytes readFile(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// What a file's recipe will be: its size and the pieces the cutter makes of
// it. Two files with the same key have the same contents.
std::string keyOf(uint64_t size, const std::vector<Fingerprint> &fps) {
    std::string k = std::to_string(size) + ":";
    for (const Fingerprint &f : fps) k += toHex(f).substr(0, 16) + ",";
    return k;
}
std::string keyOfBytes(const Bytes &b) {
    std::vector<Fingerprint> fps;
    Cutter c([&](const uint8_t *d, size_t n) { fps.push_back(pieceFingerprint(gCrypto, d, n)); });
    c.feed(b.data(), b.size());
    c.finish();
    return keyOf(b.size(), fps);
}
std::string keyOfRecipe(const Recipe &r) {
    std::vector<Fingerprint> fps;
    for (const RecipePiece &p : r.pieces) fps.push_back(p.fp);
    return keyOf(r.size, fps);
}

struct Facts {
    bool dir = false;
    uint64_t size = 0;
    int64_t mtime = 0;
    bool exec = false;
};
// The folder a computer that keeps some folders off its disk reserves for itself; an on computer's visible-folder comparisons leave it out.
const char *const kReservedFolder = ".jd-freed";
enum class ScanMode { All, SkipReserved };
// What a computer's files say of the executable flag, when its system keeps none: the drive's own flag stands for its files (so that a flag
// the system cannot hold is no difference). Set while a run is on (null: every computer's disk says what it says).
std::function<std::function<bool(const std::string &, bool)>(const fs::path &)> gExecView;
bool gExecViewOn = false;  // only the check of each disk against the drive reads the view
struct ExecViewOn {
    bool prev = gExecViewOn;
    ExecViewOn() { gExecViewOn = true; }
    ~ExecViewOn() { gExecViewOn = prev; }
};
// The folder of the folder form of an aside name (".jd-<id8>-<n>.jdqd"): the engine's own, its folder is listed but not what is in it.
bool isAsideFolderName(const std::string &name) { return name.size() > 5 && name.compare(0, 4, ".jd-") == 0 && name.compare(name.size() - 5, 5, ".jdqd") == 0; }
std::map<std::string, Facts> scan(const fs::path &root, ScanMode mode = ScanMode::All) {
    std::map<std::string, Facts> out;
    const std::function<bool(const std::string &, bool)> view = gExecView && gExecViewOn ? gExecView(root) : nullptr;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (mode == ScanMode::SkipReserved && it.depth() == 0 && it->path().filename() == kReservedFolder) {
            it.disable_recursion_pending();
            continue;
        }
        FileFacts f = fileFacts(it->path());
        std::string rel = fs::relative(it->path(), root).generic_string();
        if (f.kind == FileFacts::Folder) {
            out[rel].dir = true;
            if (isAsideFolderName(it->path().filename().u8string())) it.disable_recursion_pending();  // what is in it is the engine's, not a user file
        } else if (f.kind == FileFacts::File) out[rel] = {false, f.size, f.mtimeMs, view ? view(rel, f.executable) : f.executable};
    }
    return out;
}
std::vector<std::string> diskFiles(const fs::path &root) {
    std::vector<std::string> out;
    for (const auto &kv : scan(root)) out.push_back(kv.first);
    return out;
}

bool isTempName(const std::string &rel) {  // any component: the file in an aside folder is as temporary as the folder
    for (size_t at = 0;;) {
        if (rel.compare(at, 4, ".jd-") == 0) return true;
        const size_t slash = rel.find('/', at);
        if (slash == std::string::npos) return false;
        at = slash + 1;
    }
}
bool isCopyName(const std::string &rel) { return rel.find(" (changed on ") != std::string::npos; }
bool under(const std::string &path, const std::string &dir) {
    return path.size() > dir.size() && path.compare(0, dir.size(), dir) == 0 && path[dir.size()] == '/';
}
std::string parentOf(const std::string &rel) {
    size_t s = rel.rfind('/');
    return s == std::string::npos ? std::string() : rel.substr(0, s);
}
std::string leafOf(const std::string &rel) {
    size_t s = rel.rfind('/');
    return s == std::string::npos ? rel : rel.substr(s + 1);
}
std::string join(const std::string &dir, const std::string &leaf) { return dir.empty() ? leaf : dir + "/" + leaf; }

// Timers per kind of work, printed to stderr when JD_SIM_PROF is set.
struct Prof {
    std::map<std::string, double> t;
    std::map<std::string, uint64_t> n;
    ~Prof() {
        if (!std::getenv("JD_SIM_PROF")) return;
        for (const auto &kv : t) std::fprintf(stderr, "PROF %-14s %9.3f s %8llu calls\n", kv.first.c_str(), kv.second, (unsigned long long)n[kv.first]);
    }
} gProf;
struct Scope {
    const char *name;
    std::chrono::steady_clock::time_point at = std::chrono::steady_clock::now();
    explicit Scope(const char *nm) : name(nm) {}
    ~Scope() {
        gProf.t[name] += std::chrono::duration<double>(std::chrono::steady_clock::now() - at).count();
        ++gProf.n[name];
    }
};

// A failed check. `devices` is a bit for every computer worth showing.
struct Fail {
    std::string check, path, detail;
    unsigned devices;
};

// True when every damaged piece is one the sim has destroyed for good (no pack reads it, no computer holds it): only then may a restore
// be fully verified while the damage stays. A piece that a check can still repair keeps blocking full verification.
bool rotAllLost(const std::set<std::pair<std::string, Fingerprint>> &rotted, const std::set<Fingerprint> &lost) {
    for (const auto &r : rotted)
        if (!lost.count(r.second)) return false;
    return true;
}

// Run at the start of every seed: the rule above must tell a repairable piece from a lost one.
bool rotAllLostSelfCheck() {
    Fingerprint a{}, b{};
    a[0] = 1;
    b[0] = 2;
    std::set<std::pair<std::string, Fingerprint>> rotted;
    std::set<Fingerprint> lost;
    if (!rotAllLost(rotted, lost)) return false;  // no damage
    rotted.insert({"p", a});
    if (rotAllLost(rotted, lost)) return false;  // damage that nothing has given up on
    lost.insert(a);
    if (!rotAllLost(rotted, lost)) return false;  // only a lost piece
    rotted.insert({"q", b});
    if (rotAllLost(rotted, lost)) return false;  // a lost piece and one that can still be repaired
    return true;
}

// True if `other` is named as a conflict copy of `path`: the same folder, a leaf that begins with the leaf's stem (at most its first 60
// bytes, since a long stem loses its end), holds " (changed on " or " (kept copy ", and ends with the leaf's extension.
bool isCopyNameOf(const std::string &path, const std::string &other) {
    const size_t a = path.rfind('/'), b = other.rfind('/');
    if (a != b || (a != std::string::npos && path.compare(0, a, other, 0, b) != 0)) return false;
    const std::string leaf = a == std::string::npos ? path : path.substr(a + 1);
    const std::string o = b == std::string::npos ? other : other.substr(b + 1);
    const size_t dot = leaf.rfind('.');
    const std::string stem = dot == std::string::npos || dot == 0 ? leaf : leaf.substr(0, dot);
    const std::string ext = dot == std::string::npos || dot == 0 ? std::string() : leaf.substr(dot);
    if (o.find(" (changed on ") == std::string::npos && o.find(" (kept copy ") == std::string::npos) return false;
    const size_t k = std::min<size_t>(stem.size(), 60);
    if (o.compare(0, k, stem, 0, k) != 0) return false;
    return o.size() >= ext.size() && o.compare(o.size() - ext.size(), ext.size(), ext) == 0;
}

// Spec S5: why a file shown at the previous settle (version `shown`, at `path`) is gone now. Returns 1 a plan step deleted it (or a
// folder above it), 2 a plan step renamed or moved it (or a folder above), 3 a restore went to a moment before it existed (`restored`
// says so), 4 a delete journaled since names the shown version as its base or among its replaces, 5 someone renamed, edited, or
// deleted a conflict copy of it that held a newer version built on the shown one, 7 a folder took the name and the shown version, or one built on it, is showing at a conflict-copy name of the path (`folderNow`, `copiesNow`: every conflict copy now with its version), 6 (temporary) the same kind of change at a conflict-copy name of the path with base exactly the shown version, 0 nothing explains it. For 5, `changes` (every put
// and delete journaled since the previous settle, with its path) must hold one at ANOTHER path whose base is a version at `path`
// (`chain`: each version at `path` with its base) that is not `shown` but whose base links lead back to `shown`.
int vanishReason(const std::string &path, const VersionId &shown, const std::vector<std::string> &deleted, const std::vector<std::string> &renamed,
                 const std::function<bool()> &restored, const std::vector<std::pair<std::string, Change>> &changes,
                 const std::map<VersionId, VersionId> &chain, bool folderNow = false,
                 const std::vector<std::pair<std::string, VersionId>> &copiesNow = {}) {
    for (const std::string &g : deleted)
        if (path == g || under(path, g)) return 1;
    for (const std::string &g : renamed)
        if (path == g || under(path, g)) return 2;
    if (restored()) return 3;
    for (const auto &dl : changes) {
        const Change &c = dl.second;
        if (c.kind != Change::Delete || dl.first != path) continue;
        if (c.base == shown || std::find(c.replaces.begin(), c.replaces.end(), shown) != c.replaces.end()) return 4;
    }
    for (const auto &dl : changes) {
        const Change &c = dl.second;
        if (dl.first == path || (c.kind != Change::Put && c.kind != Change::Delete)) continue;
        if (c.base.none() || c.base == shown || !chain.count(c.base)) continue;
        VersionId cur = c.base;
        for (size_t hops = 0; hops <= chain.size(); ++hops) {
            auto it = chain.find(cur);
            if (it == chain.end() || it->second.none()) break;
            cur = it->second;
            if (cur == shown) return 5;
        }
    }
    // A folder took the file's name (correct behavior: a name cannot be both): the file's version is kept as a conflict copy.
    // The copy may hold a newer version built on the shown one (another computer edited the file in place in the same window).
    if (folderNow)
        for (const auto &cp : copiesNow) {
            if (!isCopyNameOf(path, cp.first)) continue;
            if (cp.second == shown) return 7;
            VersionId cur = cp.second;
            for (size_t hops = 0; hops <= chain.size(); ++hops) {
                auto it = chain.find(cur);
                if (it == chain.end() || it->second.none()) break;
                cur = it->second;
                if (cur == shown) return 7;
            }
        }
    // TEMPORARY: accepts the stale-view weakness (conflict-spec.md Part 2). Remove when a computer that cannot read part of history holds back.
    // A put or delete at a conflict-copy name of the path, based on exactly the shown version (a delete may also name it among its replaces).
    for (const auto &dl : changes) {
        const Change &c = dl.second;
        if (dl.first == path || (c.kind != Change::Put && c.kind != Change::Delete) || !isCopyNameOf(path, dl.first)) continue;
        if (c.base == shown || (c.kind == Change::Delete && std::find(c.replaces.begin(), c.replaces.end(), shown) != c.replaces.end())) return 6;
    }
    return 0;
}

// A plan step took `path` away on a computer whose Leave Out list is `left`. The drive hears of it only if the computer
// looks at the name: a left-out name is not noticed going, so its removal excuses no vanish from the drive.
void notePlanned(std::vector<std::string> &excused, const LeaveOutList &left, const std::string &path) {
    if (!left.empty() && left.matchesPath(path)) return;
    excused.push_back(path);
}

// A path a plan step took away on a computer, held until that computer publishes (a path is judged by the Leave Out list the
// computer has when it publishes, which is the list the program reads then, not the one it had when the person took the path away).
struct PlannedAway {
    std::string path;
    bool renamed = false;  // renamed or moved (else deleted)
};

// The computer publishes (or the settle looks): each held path now counts as a deletion or a move the drive can hear of, or not, by `left` now.
void resolvePlanned(std::vector<PlannedAway> &held, std::vector<std::string> &gone, std::vector<std::string> &renamed, const LeaveOutList &left) {
    for (const PlannedAway &a : held) notePlanned(a.renamed ? renamed : gone, left, a.path);
    held.clear();
}

// `disk` are the paths on a computer's disk. True when at least one of them, at any depth under the folder `path`, is a name `left`
// (that computer's Leave Out list) leaves out. Such a folder stays on that disk, and the drive's file at the same name waits
// (docs/design.md). A folder of files the computer syncs, and a name with nothing under it, are not this.
bool folderHoldsLeftOutFile(const std::vector<std::string> &disk, const LeaveOutList &left, const std::string &path) {
    if (left.empty()) return false;
    for (const std::string &f : disk)
        if (under(f, path) && left.matchesPath(f)) return true;
    return false;
}

// Run at the start of every seed: hand-built situations for folderHoldsLeftOutFile. Returns the first case it gets wrong, or null.
const char *holdsLeftOutSelfCheck() {
    const LeaveOutList gz({"*.gz"}), none;
    const std::vector<std::string> disk = {"d/a.gz", "d/b.txt", "e/c.txt", "f/sub/x.gz", "g.gz"};
    if (!folderHoldsLeftOutFile(disk, gz, "d")) return "a folder holding a left-out file does not excuse the computer";
    if (!folderHoldsLeftOutFile(disk, gz, "f")) return "a folder holding a left-out file at a deeper level does not excuse the computer";
    if (folderHoldsLeftOutFile(disk, gz, "e")) return "a folder with no left-out file excuses the computer";
    if (folderHoldsLeftOutFile(disk, gz, "h")) return "a name with no folder excuses the computer";
    if (folderHoldsLeftOutFile(disk, gz, "g.gz")) return "a left-out file, not a folder, excuses the computer";
    if (folderHoldsLeftOutFile(disk, none, "d")) return "a computer with an empty Leave Out list is excused";
    return nullptr;
}

// The drive's `s` has things under the folder `dir`, and every one of them, at any depth, is left out by `left` (a computer's Leave Out
// list; null leaves nothing out): that computer does not make the folder. Every file under it must be left out. A folder of the drive
// under it that holds nothing more (no file, no folder) is an empty folder the drive keeps: it must be left out too, or the computer
// makes it, and so makes `dir`. A folder that holds something is judged by what it holds. One pass over the entries under `dir`.
bool onlyLeftBelow(const State &s, const LeaveOutList *left, const std::string &dir) {
    auto out = [&](const std::string &p) { return left && !left->empty() && left->matchesPath(p); };
    const std::string from = dir + "/";
    bool any = false;
    for (auto it = s.files.lower_bound(from); it != s.files.end() && it->first.compare(0, from.size(), from) == 0; ++it) {
        if (!out(it->first)) return false;
        any = true;
    }
    for (auto it = s.folders.lower_bound(from); it != s.folders.end() && it->compare(0, from.size(), from) == 0; ++it) {
        if (out(*it)) { any = true; continue; }
        const std::string inner = *it + "/";
        auto f = s.files.lower_bound(inner);
        auto d = std::next(it);
        const bool holdsFile = f != s.files.end() && f->first.compare(0, inner.size(), inner) == 0;
        const bool holdsFolder = d != s.folders.end() && d->compare(0, inner.size(), inner) == 0;
        if (!holdsFile && !holdsFolder) return false;
    }
    return any;
}

// Run at the start of every seed: scan's two modes on a folder that holds the reserved folder. Returns what it gets wrong, or null.
const char *scanModeSelfCheck() {
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / ("jd-scan-selfcheck-" + std::to_string(uint64_t(std::chrono::steady_clock::now().time_since_epoch().count())));
    fs::remove_all(dir, ec);
    fs::create_directories(dir / kReservedFolder, ec);
    std::ofstream(dir / kReservedFolder / "x", std::ios::binary) << "x";
    std::ofstream(dir / "a.txt", std::ios::binary) << "a";
    const std::map<std::string, Facts> all = scan(dir, ScanMode::All), skip = scan(dir, ScanMode::SkipReserved), dflt = scan(dir);
    fs::remove_all(dir, ec);
    if (all.size() != 3 || !all.count("a.txt") || !all.count(std::string(kReservedFolder) + "/x") || !all.count(kReservedFolder)) return "a scan of every file does not see the reserved folder and its file";
    if (dflt.size() != all.size()) return "a scan without a mode is not a scan of every file";
    if (skip.size() != 1 || !skip.count("a.txt")) return "a scan that skips the reserved folder sees more or less than the other file";
    return nullptr;
}

// Run at the start of every seed: hand-built situations for onlyLeftBelow. Returns the first case it gets wrong, or null.
const char *onlyLeftBelowSelfCheck() {
    const LeaveOutList hid({"*.hid", "private-d1"});
    auto state = [](const std::vector<std::string> &files, const std::vector<std::string> &folders) {
        State s;
        for (const std::string &f : files) s.files[f] = FileEntry();
        for (const std::string &d : folders) s.folders.insert(d);
        return s;
    };
    // Three levels, the only leaf folder left out (the drive lists the folders above it as well).
    if (!onlyLeftBelow(state({}, {"a", "a/b", "a/b/private-d1"}), &hid, "a")) return "a folder whose only content, three levels down, is a left-out folder is not excused";
    // Three levels, a left-out leaf folder and an empty leaf folder that is not left out.
    if (onlyLeftBelow(state({}, {"a", "a/b", "a/b/private-d1", "a/b/keep"}), &hid, "a")) return "a folder with an empty folder that is not left out, two levels down, is excused";
    if (onlyLeftBelow(state({}, {"a", "a/b", "a/b/private-d1", "a/c"}), &hid, "a")) return "a folder with an empty folder that is not left out, one level down, is excused";
    // A left-out file two levels down only.
    if (!onlyLeftBelow(state({"a/b/x.hid"}, {}), &hid, "a")) return "a folder whose only content, two levels down, is a left-out file is not excused";
    if (!onlyLeftBelow(state({"a/b/x.hid"}, {"a", "a/b"}), &hid, "a")) return "a folder of folders holding only a left-out file is not excused";
    // A file two levels down that is not left out.
    if (onlyLeftBelow(state({"a/b/x.txt"}, {}), &hid, "a")) return "a folder with a file that is not left out, two levels down, is excused";
    if (onlyLeftBelow(state({"a/b/x.hid", "a/b/y.txt"}, {"a/b"}), &hid, "a")) return "a folder with a left-out and a kept file two levels down is excused";
    // One level only: unchanged answers.
    if (!onlyLeftBelow(state({"a/x.hid"}, {}), &hid, "a")) return "a folder holding only a left-out file is not excused";
    if (onlyLeftBelow(state({"a/x.txt"}, {}), &hid, "a")) return "a folder holding a file that is not left out is excused";
    if (!onlyLeftBelow(state({}, {"a/private-d1"}), &hid, "a")) return "a folder holding only a left-out folder is not excused";
    if (onlyLeftBelow(state({}, {"a/keep"}), &hid, "a")) return "a folder holding an empty folder that is not left out is excused";
    if (onlyLeftBelow(state({}, {"a"}), &hid, "a")) return "a folder with nothing under it is excused";
    if (onlyLeftBelow(state({"a/x.hid"}, {}), nullptr, "a")) return "a computer that leaves nothing out is excused";
    return nullptr;
}

// Run at the start of every seed: hand-built situations for vanishReason. Returns the first case it gets wrong, or null.
const char *vanishSelfCheck() {
    auto ver = [](uint8_t dev, uint64_t seq) {
        VersionId v;
        v.device[0] = dev;
        v.sequence = seq;
        return v;
    };
    const std::string P = "d/file.bin", Copy = "d/file (changed on Machine-C).bin", Moved = "d/other.dat", Else = "d/unrelated.txt";
    const VersionId v1 = ver(1, 1), V = ver(1, 2), E = ver(3, 3), W = ver(2, 3), G = ver(3, 4), other = ver(4, 9);
    auto put = [](const std::string &path, const VersionId &base) {
        Change c;
        c.kind = Change::Put;
        c.base = base;
        return std::make_pair(path, c);
    };
    auto del = [](const std::string &path, const VersionId &base) {
        Change c;
        c.kind = Change::Delete;
        c.base = base;
        return std::make_pair(path, c);
    };
    const std::vector<std::string> none;
    const std::function<bool()> notRestored = [] { return false; };
    auto reason = [&](const std::vector<std::pair<std::string, Change>> &changes, const std::map<VersionId, VersionId> &chain) {
        return vanishReason(P, V, none, none, notRestored, changes, chain);
    };
    // V built on v1; E built on V (the newer version a copy held).
    const std::map<VersionId, VersionId> straight = {{v1, VersionId{}}, {V, v1}, {E, V}, {G, E}, {W, v1}};
    // The shape of seeds 20329 and 20338: the copy holding E is deleted and moved on; both are journaled at other paths with base E.
    if (reason({del(Copy, E), put(Moved, E)}, straight) != 5) return "a copy holding a newer version built on the shown one, renamed, is not explained";
    if (reason({put(Moved, E)}, straight) != 5) return "a copy holding a newer version, edited and renamed, is not explained";
    if (reason({del(Copy, E)}, straight) != 5) return "a copy holding a newer version, deleted, is not explained";
    // (i) no journaled change at all
    if (reason({}, straight) != 0) return "a file that went away with no journaled change is explained";
    // (ii) an action on an unrelated file: a base that is not a version at the path, or one whose chain does not reach the shown one
    if (reason({del(Else, other), put(Else, other)}, straight) != 0) return "an unrelated delete or put explains a vanish";
    if (reason({del(Copy, v1), put(Moved, v1)}, straight) != 0) return "a change based on an ANCESTOR of the shown version explains a vanish";
    if (reason({put(Moved, V)}, straight) != 0) return "a put at an ordinary other path based on the shown version itself explains a vanish";
    // reason 6: a conflict-copy name of the path, base exactly the shown version
    auto delR = [&](const std::string &path, const VersionId &base, const VersionId &rep) {
        auto d = del(path, base);
        d.second.replaces.push_back(rep);
        return d;
    };
    if (reason({del(Copy, V)}, straight) != 6) return "a delete at a conflict-copy name based on the shown version is not explained";
    if (reason({delR(Copy, other, V)}, straight) != 6) return "a delete at a conflict-copy name replacing the shown version is not explained";
    if (reason({put(Copy, V)}, straight) != 6) return "a put at a conflict-copy name based on the shown version is not explained";
    if (reason({del(Moved, V)}, straight) != 0) return "a delete at an ordinary other path based on the shown version explains a vanish";
    if (reason({delR(Moved, other, V)}, straight) != 0) return "a delete at an ordinary other path replacing the shown version explains a vanish";
    if (reason({del("e/file (changed on Machine-C).bin", V)}, straight) != 0) return "a conflict-copy name in another folder explains a vanish";
    if (reason({del("d/unrelated (changed on Machine-C).bin", V)}, straight) != 0) return "a conflict-copy name of another file explains a vanish";
    if (reason({put(Copy, other)}, straight) != 0) return "a put at a conflict-copy name based on an unrelated version explains a vanish";
    if (reason({put(Copy, v1)}, straight) != 0) return "a put at a conflict-copy name based on an ancestor explains a vanish";
    // reason 7: a folder at the name, the shown version at a conflict-copy name
    const std::vector<std::pair<std::string, VersionId>> copyV = {{Copy, V}};
    auto reason7 = [&](bool folder, const std::vector<std::pair<std::string, VersionId>> &copies) {
        return vanishReason(P, V, none, none, notRestored, {}, straight, folder, copies);
    };
    if (reason7(true, copyV) != 7) return "a folder at the name with the shown version at a conflict-copy name is not explained";
    if (reason7(true, {}) != 0) return "a folder at the name, the shown version showing nowhere, explains a vanish";
    if (reason7(false, copyV) != 0) return "the shown version at a conflict-copy name, with no folder at the name, explains a vanish";
    if (reason7(true, {{Copy, E}}) != 7) return "a folder at the name with a child of the shown version at the conflict-copy name is not explained";
    if (reason7(true, {{Copy, G}}) != 7) return "a folder at the name with a grandchild of the shown version at the conflict-copy name is not explained";
    if (reason7(true, {{Copy, other}}) != 0) return "a folder at the name with an unrelated version at the conflict-copy name explains a vanish";
    if (reason7(true, {{Copy, W}}) != 0) return "a folder at the name with a version built on a sibling of the shown one explains a vanish";
    if (reason7(false, {{Copy, E}}) != 0) return "a descendant of the shown version at a conflict-copy name, with no folder at the name, explains a vanish";
    if (reason7(true, {{Moved, E}}) != 0) return "a folder at the name with a descendant at an ordinary name explains a vanish";
    if (reason7(true, {{Moved, V}}) != 0) return "a folder at the name with the shown version at an ordinary name explains a vanish";
    {  // a put's replaces list does not count
        auto p = put(Copy, other);
        p.second.replaces.push_back(V);
        if (reason({p}, straight) != 0) return "a put whose replaces names the shown version explains a vanish";
    }
    if (reason({put(Moved, VersionId{})}, straight) != 0) return "a put with no base explains a vanish";
    // (iii) two heads, neither built on the other (V shown, W a conflict copy): the owner of W renames or deletes it
    const std::map<VersionId, VersionId> twoHeads = {{v1, VersionId{}}, {V, v1}, {W, v1}};
    if (reason({del(Copy, W), put(Moved, W)}, twoHeads) != 0) return "renaming a conflict copy that is no descendant of the shown version explains a vanish";
    if (reason({del(Copy, W)}, twoHeads) != 0) return "deleting a conflict copy that is no descendant of the shown version explains a vanish";
    // the older reasons still work
    if (vanishReason(P, V, {P}, none, notRestored, {}, straight) != 1 || vanishReason(P, V, none, {"d"}, notRestored, {}, straight) != 2 ||
        vanishReason(P, V, none, none, [] { return true; }, {}, straight) != 3 || reason({del(P, V)}, straight) != 4)
        return "one of the first four reasons is wrong";
    {  // a name this computer leaves out is not a deletion the drive hears of
        const LeaveOutList left({"*.dat"});
        std::vector<std::string> gone;
        notePlanned(gone, left, "d/file.dat");
        notePlanned(gone, left, "d/file.bin");
        if (gone != std::vector<std::string>{"d/file.bin"}) return "a plan step's removal of a left-out name is counted as a deletion the drive could hear of";
        // the list is the one the computer has when it publishes, not the one it had when the person took the path away
        std::vector<PlannedAway> held = {{"d/a", false}, {"d/b", true}};
        std::vector<std::string> g2, r2;
        resolvePlanned(held, g2, r2, LeaveOutList({"d"}));
        if (!g2.empty() || !r2.empty() || !held.empty()) return "a path left out when the computer publishes is counted as a removal the drive could hear of";
        held = {{"d/a", false}, {"d/b", true}};
        resolvePlanned(held, g2, r2, LeaveOutList());
        if (g2 != std::vector<std::string>{"d/a"} || r2 != std::vector<std::string>{"d/b"}) return "a path no longer left out when the computer publishes is not counted as a removal the drive could hear of";
    }
    return nullptr;
}

struct Entry {  // a version the user made that is not published yet
    uint64_t size = 0;
    int64_t mtime = 0;
    bool exec = false;
    std::string key;
    int64_t changeNs = 0;  // what the system said when it was noted (for a failure report)
    uint64_t inode = 0;
};

// What a computer keeps on its disk: a rule for the drive as a whole and one for each folder path (empty today).
enum class Rule { Keep, Off };
struct Policy {
    Rule defaultRule = Rule::Keep;
    std::map<std::string, Rule> byFolder;
};

bool gBaseNoExec = false;  // the system's own state when the run began (a test may switch the flag off for every computer)

// The program of one computer. Every call made through the arrow runs with the platform's executable-flag switch set as that computer's
// system has it (a computer that keeps no flag runs with it off), and puts it back when the call ends.
class DevPtr {
public:
    struct Call {
        Device *d;
        bool prev;
        Call(Device *dd, bool off) : d(dd), prev(!hasExecutableFlag()) { setNoExecutableFlag(gBaseNoExec || off); }
        ~Call() { setNoExecutableFlag(prev); }
        Call(const Call &) = delete;
        Call &operator=(const Call &) = delete;
        Device *operator->() const { return d; }
    };
    const bool *noExec = nullptr;
    Call operator->() const { return Call(p_.get(), noExec && *noExec); }
    Device &operator*() const { return *p_; }
    explicit operator bool() const { return bool(p_); }
    void reset(Device *d = nullptr) { p_.reset(d); }
    Device *get() const { return p_.get(); }

private:
    std::unique_ptr<Device> p_;
};

struct Dev {
    Dev() { dev.noExec = &noExec; }
    int idx = 0;
    DeviceId id{};  // the fixed identity the computer starts with
    std::string name;
    fs::path root, state;
    std::unique_ptr<SimStore> store;
    DevPtr dev;
    Device::Options opts;
    bool down = false;  // the power is out, the program is not running
    int downLeft = 0;
    bool offline = false;
    int offlineLeft = 0;
    // The fault planned for the next network step.
    std::string cutHook;
    int cutCount = 0;
    bool hookFired = false, diskFail = false;
    std::map<std::string, Entry> ledger;  // unpublished user versions, by path
    std::vector<PlannedAway> plannedAway;  // paths a plan step took away since this computer last published (judged at its next publish)
    LeaveOutList left;                    // this computer's Leave Out list now (also in opts.leaveOut, for a program that starts again)
    // Faults of the system under this computer's program.
    std::map<std::string, int> refused;  // paths the system will not describe, with network steps left
    bool emptiedWhileOff = false;        // the person emptied the folder while no program was looking: the answer is due at the next publish that holds
    bool deleteAllPending = false;       // the person clicked Delete All and no publish has carried it out yet: if the program asks again (a pull ended the hold and dropped the click), the person answers again
    bool listBreakArmed = false;         // the next folder listing breaks off before name number listBreakK
    bool checkKnown = false;             // the program has started again: its next successful pull is checked against the bucket
    int listBreakK = 0;
    bool noExec = false;        // a computer whose system keeps no executable flag (every Device call of it runs with the platform switch on)
    bool stateLost = false;     // the computer has lost its snapshot and state at least once (its files stayed)
    bool folderChoice = false;  // the simulator's own field (the engine has no such option yet): may this computer keep folders off its disk
    bool online = false;        // it has freed folders now
    Policy policy;              // a mirror of the rules the computer was given
    // The own-rename model (S5c) works from the simulator's own record, never from the engine's snapshot: `entries` is what the computer had on its disk
    // and not as an unpublished change of the person at the end of its last network step (path -> content key), so the files a rename took away
    // can be told. `unreadable`: names the simulator made unreadable for the moment. `brokeRel`/`brokeK`: the folder whose listing broke off and before which name.
    std::map<std::string, std::string> entries;
    struct Away { std::string key; size_t deletes; };  // an entry the person took off the disk: the program keeps its record until a Delete of it is journaled
    std::map<std::string, Away> away;
    std::vector<DeviceId> priorIds;  // the ids this computer gave up while keeping its state (its own journal under them is still its own)
    bool entriesBlind = false;  // its state was lost or put back: what the program holds is only what its own journal says, until the next network step
    std::set<std::string> unreadable;
    std::string brokeRel;
    int brokeK = -1;
    // The settings steps (online-only S4a). `onCapable`: this computer was made one that may choose folders (the option, as it started);
    // `folderChoice` above is what its program is given now (a feature-off restart turns it off for a while).
    bool onCapable = false;
    bool policySet = false;        // setPolicy has written the policy file at least once (so the pin is, or will be on the next start, 2)
    bool policyWritten = false;    // the engine's hook said the policy file is written (set by the hook, read by the step that called)
    bool policyRotted = false;     // the policy file was damaged or removed and no setPolicy has written it since
    bool appliedBeforePolicy = false;  // a pull applied a file before the first setPolicy had written the policy (the setup question's order)
    int pinSeen = 0;               // the highest pin version the simulator has read from this computer's state folder
    // The steps of the index reconcile (online-only S4d). The engine has no freeing yet (S6): `freeStep` does what its freeing will do, from outside.
    uint64_t lastFreeSeq = 0;      // the sequence of this computer's own newest batch, if the simulator wrote it and it holds only Free records (else 0)
    DeviceId freeId{};             // the identity that batch was written under
    bool lostFreeBatch = false;    // a batch of Free records was taken from the bucket (lose-last-batch)
    bool indexDeleted = false;     // the index file was removed (delete-index): the case 8.1 cannot cover
    uint64_t spareN = 0;           // spare names made so far
    uint64_t newIds = 0;           // new identities given (lose-state)
    // Retention runs (Options::retention). `clockSkew`: this computer's own clock is the service's true time plus this (seconds; one computer of
    // a run is up to a year off). `cleaner`, `sweeper`: the engine's own mover and trash sweep of this computer (engine/cleaner.h); their state is
    // in the bucket, so a power cut only loses the objects (made again at the next step). `cleanerActive`: it has written an intent.
    int64_t clockSkew = 0;
    std::unique_ptr<jd::Cleaner> cleaner;
    std::unique_ptr<jd::Sweeper> sweeper;
    bool cleanerActive = false;
    bool inHook = false;   // the Device is in the middle of a publish (a hook of it is running): its own writer state is not settled
};

const char *kHooks[] = {"afterStore", "stopAfterBatch", "stopBeforeSnapshot", "beforeRename",
                        "afterDiskChange", "stopAfterGroupRestored", "stopAfterGroupDurable"};

// While a computer whose system keeps no executable flag runs the program, the platform says so (the switch is global: the previous
// state is put back at the end, so scopes nest).
struct NoFlag {
    bool prev;
    explicit NoFlag(const Dev &d) : prev(!hasExecutableFlag()) { setNoExecutableFlag(gBaseNoExec || d.noExec); }
    ~NoFlag() { setNoExecutableFlag(prev); }
};

struct Sim {
    Options opt;
    std::mt19937_64 g;
    jdtest::MemStore mem;
    TruthStore truth;
    std::shared_ptr<const OwnedCrypto> crypto;  // null on a plain drive
    bool encrypted = false;
    bool usePoll = false;  // some pull steps ask poll() first, and pull only if it says there is news
    uint64_t nPoll = 0, nPollNew = 0;
    const DriveCrypto *cr() const { return crypto ? crypto->crypto() : nullptr; }
    std::vector<std::unique_ptr<Dev>> devs;
    std::vector<std::string> poolDirs, leaves, folderNames;
    std::vector<Bytes> stock;
    uint64_t step = 0, stamps = 0;
    uint64_t traceHash = 1469598103934665603ULL;
    std::set<std::pair<std::string, std::string>> published;  // (path, key) of every version that finished saving
    std::set<std::string> piecesVerified;
    struct Line { uint64_t step; unsigned devices; std::string text; };
    std::deque<Line> lines;

    // counters, for the summary
    uint64_t nUser = 0, nSync = 0, nOffline = 0, nConn = 0, nConnFired = 0, nPower = 0, nPowerFired = 0, nWaits = 0,
             nKeeps = 0, nChecks = 0, nSkipped = 0, nHolds = 0, nHeldPublishes = 0, nClicks = 0, nFailedPulls = 0, nLedgerChecked = 0, nLedgerGone = 0, nRestore = 0, nRestoreLost = 0, nRestoreShadow = 0, nConvergeLost = 0, nRestoreKilled = 0, nRestoreReached = 0, nRestoreStopped = 0, nRestoreFinished = 0, nRestoreVerified = 0, nRestoreAside = 0, nRestoreAsideFiles = 0, nNewerMoved = 0, nNewerKept = 0, nNewerChecked = 0, nLeaveOut = 0, nLeaveOutRefused = 0,
             nR3b = 0, nR3c = 0, nR3d = 0, nR3e = 0;  // how often each case of the Leave Out rules was really exercised (see leaveOutStep)
    size_t maxCopies = 0;
    // What the roster must achieve: after a computer has published (a step the fault model left alone, its
    // name standing in the roster), each other computer's next undisturbed poll without a search must know it.
    std::map<int, std::set<DeviceId>> owed;        // by computer index: computers it must now know
    std::map<std::pair<int, DeviceId>, int> asksOfNameWithNoJournal;  // a name with no journal is dropped after a few asks
    uint64_t nRosterOwed = 0;
    uint64_t nUnknown = 0, nListing = 0, nQuiet = 0, nRot = 0, nJunk = 0, nRoster = 0;
    uint64_t nStateLoss = 0, nNoticeDelete = 0, nNoticeKeep = 0, nNoticeFiles = 0;  // state-loss steps, and how the sim's person answered the notices
    uint64_t nMoved = 0, nPlain = 0, nFlipJournal = 0, nFlipPack = 0, nSecrecy = 0, nCacheRot = 0;
    std::vector<std::string> tempForged;  // forged just before a join, taken away after it
    std::set<std::string> forgedCkpt;  // checkpoints the sim made that no computer may start from
    uint64_t nCkptRot = 0, nJoinFromCkpt = 0, nJoinCkptRejected = 0, nRejoin = 0, nCkptSeen = 0;
    bool ckptRotEver = false;
    std::set<std::string> flippedPacks;  // packs whose index has a changed bit (never put back)
    std::set<std::string> usedNames;     // every name a file or folder of the seed has had
    std::set<std::string> plantKeys;     // the sim's unsealed batches

    // ---- the faults of the review (docs: sim.h, Options::off)
    bool inDevice = false;  // true only while a Device call runs: the sim's own looks at the disk are never refused
    Dev *current = nullptr;
    std::set<std::pair<std::string, Fingerprint>> rotted;  // (pack, piece) whose bytes were changed in the bucket
    std::set<std::pair<std::string, Fingerprint>> everRotted;  // every (pack, piece) ever damaged, even after it was repaired
    bool rotEver = false;
    std::set<Fingerprint> lost;  // rotted pieces no computer holds and no pack has good: allowed to stay lost
    std::set<DeviceId> junkIds;  // journal folders made for computers that do not exist
    bool faultOn(const char *name) const { return opt.off.count(name) == 0; }
    // ---- the Leave Out lists (engine/leaveout.h): names a computer does not sync, each computer its own, changed now and then.
    // A name on a computer's list is never uploaded from it, never brought to it, and never changed, moved, or removed there by
    // a sync, a pull, or a restore; and leaving a name out deletes nothing anywhere. What every check expects of a computer
    // that has a list is the drive minus its left-out names, plus its own left-out files as the person left them.
    bool isLeft(const Dev &d, const std::string &path) const { return !d.left.empty() && d.left.matchesPath(path); }
    // A pattern for a name of the pool (the names of an encrypted drive carry a prefix).
    std::string pat(const std::string &name) const { return encrypted ? "private-" + name : name; }
    std::vector<std::string> someList() {
        const std::vector<std::vector<std::string>> lists = {
            {},
            {"*.dat"},
            {"*.DAT", "*.bin"},
            {pat("g")},
            {pat("d3")},
            {pat("d1"), "*.hid"},
            {"*.gz", pat("d2")},
            {"?.dat", pat("d3"), "*.txt"},
            {"*.tmp", "~$*", pat("Thumbs.db"), "*.bin", pat("d0")},
            {"*.tmp", "~$*", ".~lock.*#", pat("Thumbs.db"), pat("desktop.ini"), pat(".DS_Store"), pat("node_modules")},  // the defaults
            {pat("node_modules"), "*.tmp"},
        };
        return lists[size_t(rnd(lists.size()))];
    }
    // Whether the block of rare steps is drawn at all. A computer's Leave Out list changing is not a fault for this: a run with every
    // old fault switched off (--no-fault for each of them) draws exactly what it drew before the lists existed, and has no list changes.
    bool anyFaultOn() const {
        for (const char *n : {"unknown", "listing", "quiet-edit", "rot", "junk", "moved", "plain-plant", "flip", "cache-rot", "checkpoint-rot", "roster"})
            if (faultOn(n)) return true;
        return false;
    }

    // The one place that builds a Device::Options for a computer that has a Dev. The two options of checkJoin (a new
    // computer, one that reads every journal) stay hand-built inside that check, which the old-check guard keeps
    // untouched: they have no Dev and are not in `modes`.
    enum class OptionsRole { Setup, Start };
    Device::Options optionsFor(Dev &d, OptionsRole role) {
        if (role == OptionsRole::Start) {  // the program starts (again): an empty pool and the Leave Out list as it is now
            Device::Options o = d.opts;
            o.pool = makeDeferredPool(o.transfers);
            o.leaveOut = d.left.patterns();
            return o;
        }
        static const size_t batch[] = {1, 3, 7, 50};
        static const size_t pack[] = {16 * 1024, 64 * 1024, 1024 * 1024};
        static const size_t save[] = {1, 2, 10, 200};
        static const uint64_t checkpointBatches[] = {4, 10, 30};  // low, so that a run of a few thousand steps writes many checkpoints
        Device::Options o;
        o.displayName = d.name;
        o.crypto = crypto;
        o.changesPerBatch = batch[rnd(4)];
        o.packTarget = pack[rnd(3)];
        o.saveEvery = save[rnd(4)];
        o.reserveBytes = 1 << 20;  // not this machine's free space
        o.transfers = 1 + int(rnd(4));  // the workers of its deferred pool (see makeDevice)
        o.checkpointEveryBatches = checkpointBatches[rnd(3)];
        o.checkpointEveryMs = rnd(2) ? 0 : 30000;  // a sim step is a second
        d.folderChoice = opt.folderChoice && d.idx % 2 == 1;  // with the option, every second computer may choose folders; no draw is taken for it
        d.onCapable = d.folderChoice;
        o.folderChoice = d.folderChoice;
        return o;
    }

    // Every computer that has a Dev, by name; written when its Device is made. Checks read this, never the options.
    struct Mode {
        bool folderChoice = false;
        bool everOn = false;  // it freed a folder, set a policy, or started again with the option off on a pinned folder
    };
    std::map<std::string, Mode> modes;
    // Is every computer of the set off (a name that was never registered is off)?
    bool allOff(const std::vector<std::string> &names) const {
        for (const std::string &n : names) {
            auto it = modes.find(n);
            if (it != modes.end() && (it->second.folderChoice || it->second.everOn)) return false;
        }
        return true;
    }
    // scan of a computer's disk as the visible-folder comparisons see it: without the reserved folder, but only for a computer that is on.
    std::map<std::string, Facts> scanVisible(const Dev &d) { return scan(d.root, d.online || (d.onCapable && d.policySet) ? ScanMode::SkipReserved : ScanMode::All); }  // (a computer with a policy writes H lines to the reserved folder as it pulls)

    // ---- online-only S4b: what the simulator expects of a computer that keeps folders off its disk (design 12, `oracleOnline`). Worked out from
    // the mirror of the policy it was given and from the drive's files, never from the engine.
    // Is any computer on (made one that may choose folders, or started the feature)? Then the checks that compare computers use their online arms.
    bool anyOn() const {
        for (const auto &dp : devs)
            if (!allOff({dp->name})) return true;
        return false;
    }
    // The policy this computer works by turns off the folder of `path` (a lost policy holds every file it has no record of back, so it counts as off).
    bool onRuleOff(const Dev &d, const std::string &path) const {
        if (!d.onCapable || !d.policySet) return false;
        if (d.policyRotted) return true;
        return ruleOf(d.policy, path, false) == Rule::Off;
    }
    // The drive's files that are online-only on `d`: no file of the name on its disk, not left out, the folder off (`disk` is its scan).
    std::set<std::string> oracleOnline(const Dev &d, const State &drive, const std::map<std::string, Facts> &disk) const {
        std::set<std::string> out;
        for (const auto &kv : drive.files) {
            const auto at = disk.find(kv.first);
            if ((at == disk.end() || at->second.dir) && !isLeft(d, kv.first) && onRuleOff(d, kv.first)) out.insert(kv.first);  // (a folder of that name is no file of it)
        }
        return out;
    }
    static bool anyUnder(const std::set<std::string> &paths, const std::string &dir) {
        const std::string from = dir + "/";
        auto it = paths.lower_bound(from);
        return it != paths.end() && it->compare(0, from.size(), from) == 0;
    }
    // Could a computer hold online-only files now (so that the restore steps that know of them run, not the old ones)?
    bool onlineRestoreHeld() const {
        for (const auto &dp : devs) {
            const Dev &d = *dp;
            if (!d.onCapable) continue;
            if (d.policySet || fileFacts(d.root / kReservedFolder).kind != FileFacts::Missing) return true;  // (with a policy it writes H lines as it pulls: the old comparisons would see the reserved folder)
            if (d.online) return true;  // (it has freed files, or holds the reserved folder: whatever its policy says now)
            if (!d.policySet) { if (d.folderChoice) return true; continue; }  // (it is asked the setup question when its program first starts)
            if (d.policyRotted || d.policy.defaultRule == Rule::Off) return true;
            for (const auto &kv : d.policy.byFolder)
                if (kv.second == Rule::Off) return true;
        }
        return false;
    }

    explicit Sim(const Options &o) : opt(o), g(o.seed * 0x9E3779B97F4A7C15ULL + 12345), truth(mem) {}

    // ---- randomness
    uint64_t rnd(uint64_t n) { return n ? g() % n : 0; }
    bool chance(int percent) { return int(rnd(100)) < percent; }
    template <class T> const T &pick(const std::vector<T> &v) { return v[size_t(rnd(v.size()))]; }

    Bytes makeBytes(size_t n) {
        Bytes b(n);
        uint64_t s = g();
        size_t i = 0;
        for (; i + 8 <= n; i += 8) {
            s += 0x9E3779B97F4A7C15ULL;
            uint64_t z = s;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
            z ^= z >> 31;
            std::memcpy(&b[i], &z, 8);
        }
        for (; i < n; ++i) b[i] = uint8_t(g() >> 20);
        return b;
    }
    size_t someSize() {
        uint64_t r = rnd(1000);
        if (r < 60) return 0;
        if (r < 600) return size_t(1 + rnd(4000));
        if (r < 880) return size_t(4000 + rnd(60000));
        if (r < 985) return size_t(60000 + rnd(400000));
        return size_t(1000000 + rnd(3500000));  // several pieces
    }
    Bytes someContent() {
        if (chance(8)) return stock[size_t(rnd(stock.size()))];
        return makeBytes(someSize());
    }
    Bytes changedFrom(Bytes b) {
        uint64_t r = rnd(100);
        if (b.empty() || r < 25) {  // append
            Bytes more = makeBytes(size_t(1 + (chance(10) ? rnd(120000) : rnd(3000))));
            b.insert(b.end(), more.begin(), more.end());
        } else if (r < 65) {  // overwrite a few bytes in the middle
            size_t at = size_t(rnd(b.size())), n = std::min<size_t>(b.size() - at, size_t(1 + rnd(64)));
            Bytes patch = makeBytes(n);
            std::copy(patch.begin(), patch.end(), b.begin() + long(at));
        } else if (r < 85) {  // insert, so that everything after it moves
            size_t at = size_t(rnd(b.size() + 1));
            Bytes more = makeBytes(size_t(1 + rnd(2000)));
            b.insert(b.begin() + long(at), more.begin(), more.end());
        } else {  // cut the end off
            b.resize(size_t(rnd(b.size())));
        }
        return b;
    }

    // ---- the log
    void log(unsigned devices, const std::string &text) {
        lines.push_back({step, devices, text});
        if (lines.size() > 600) lines.pop_front();
        for (char c : text) traceHash = (traceHash ^ uint8_t(c)) * 1099511628211ULL;
        if (opt.trace) std::printf("%llu %s\n", (unsigned long long)step, text.c_str());
    }
    void logDev(Dev &d, const std::string &text) { log(1u << d.idx, d.name + " " + text); }

    [[noreturn]] void fail(const std::string &check, const std::string &path, const std::string &detail, unsigned devices = ~0u) {
        throw Fail{check, path, detail, devices};
    }
    bool skipped(const char *check) const { return opt.skip.count(check) != 0; }

    // ---- "no vanishing path" (spec S5): what the plan did since the previous settle, and what that settle showed.
    std::vector<std::string> goneSinceSettle;       // paths a plan step deleted (everything under each goes too)
    std::vector<std::string> renamedSinceSettle;    // paths a plan step renamed or moved (everything under each goes too)
    uint64_t nVanish[8] = {0, 0, 0, 0, 0, 0, 0, 0};       // vanishes each reason explained (index = reason)
    std::vector<int64_t> restoredSinceSettle;       // moments the drive was restored to, with newer files taken out
    bool vanishHave = false;                        // a previous settle was seen
    std::map<std::string, VersionId> vanishShown;   // file at its own path (no conflict copy) -> the put shown, at the previous settle
    std::map<DeviceId, uint64_t> vanishSeq;         // batches of each journal read by the previous settle

    // ---- setup
    // On an encrypted drive every name is long enough to be looked for in the bucket.
    std::string nm(const std::string &path) const {
        if (!encrypted || path.empty()) return path;
        std::string out;
        for (size_t at = 0;;) {
            const size_t e = path.find('/', at);
            if (!out.empty()) out += "/";
            out += "private-" + path.substr(at, e == std::string::npos ? e : e - at);
            if (e == std::string::npos) break;
            at = e + 1;
        }
        return out;
    }
    void setup() {
        {
            uint64_t z = opt.seed * 0x9E3779B97F4A7C15ULL + 0x1234567ULL;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
            z ^= z >> 31;
            usePoll = true;
            encrypted = opt.crypt == Options::Crypt::Encrypted || (opt.crypt == Options::Crypt::Auto && (z & 1));
            if (encrypted) {
                DriveKey k;
                std::mt19937_64 kg(z);
                for (size_t i = 0; i < 32; ++i) k.key.data()[i] = uint8_t(kg() >> 16);
                for (auto &b : k.driveId) b = uint8_t(kg() >> 16);
                crypto = OwnedCrypto::make(k);
            }
            gCrypto = cr();
        }
        std::error_code ec;
        fs::remove_all(opt.dir, ec);
        fs::create_directories(opt.dir);
        // The pool holds names the default Leave Out list matches (a .tmp file, Thumbs.db, a node_modules folder) and a case pair
        // (Q.dat and q.dat, which a list leaves out together).
        poolDirs = {"", nm("d0"), nm("d1"), nm("d2"), nm("d2/s0"), nm("d3/s0"), nm("node_modules")};
        leaves = {"a.txt", "b.txt", "c", "d.dat", "e.bin", "f.txt", "g", "h.dat", ".hid", "i.tar.gz", "j.tmp", "Thumbs.db", "Q.dat", "q.dat"};
        // A disk that folds case holds Q.dat and q.dat as one file: the sim would write one name, and the drive hear the other.
        bool folds = opt.foldsCase == Options::FoldsCase::Yes;
        if (opt.foldsCase == Options::FoldsCase::Auto) {
            std::ofstream(opt.dir / "case-probe-a") << 'x';
            folds = fs::exists(opt.dir / "CASE-PROBE-A", ec);
            fs::remove(opt.dir / "case-probe-a", ec);
        }
        if (folds) leaves.pop_back();
        for (std::string &l : leaves) l = nm(l);
        folderNames = {nm("d0"), nm("d1"), nm("d2"), nm("d2/s0"), nm("d3"), nm("d3/s0"), nm("node_modules")};
        for (const auto &v : {poolDirs, leaves, folderNames})
            for (const std::string &p : v)
                for (size_t at = 0; at < p.size();) {
                    size_t e = p.find('/', at);
                    if (e == std::string::npos) e = p.size();
                    usedNames.insert(p.substr(at, e - at));
                    at = e + 1;
                }
        for (size_t n : {size_t(0), size_t(1), size_t(100), size_t(3000), size_t(70000), size_t(300000)}) stock.push_back(makeBytes(n));
        for (int i = 0; i < opt.devices; ++i) {
            std::unique_ptr<Dev> d(new Dev);
            d->idx = i;
            d->name = encrypted ? std::string("Machine-") + char('A' + i) : std::string(1, char('A' + i));
            d->root = opt.dir / d->name / "folder";
            d->state = opt.dir / d->name / "state";
            fs::create_directories(d->root);
            fs::create_directories(d->state);
            // A fixed identity: the order of versions depends on it, and a
            // replay must settle every conflict the same way.
            DeviceId &id = d->id;
            std::mt19937_64 ig(opt.seed * 7919 + uint64_t(i));
            for (auto &b : id) b = uint8_t(ig() >> 16);
            std::string text = "JDDEVICE 1\n" + toHex(id) + "\n" + d->name + "\n";
            std::ofstream(d->state / "device", std::ios::binary) << text;
            if (crypto) {  // the pin of an encrypted drive, so the state folder is not taken for a plain one
                DeviceId drive;
                for (size_t k = 0; k < drive.size(); ++k) drive[k] = crypto->driveId()[k];
                std::ofstream(d->state / "pin", std::ios::binary) << "JDPIN 1\nencrypted " << toHex(drive) << "\n";
            }
            d->opts = optionsFor(*d, OptionsRole::Setup);
            d->noExec = opt.stateLoss && (opt.seed + uint64_t(i)) % 3 == 1;  // no draw: the seed and the place decide
            d->store.reset(new SimStore(mem));
            devs.push_back(std::move(d));
        }
    }

    void makeDevice(Dev &d) {
        Scope prof("makeDevice");
        // The pretend pool: no threads. A pack goes to it when it is full and is put when somebody waits
        // for it (in order), on the thread that waits, so a replay is exact and a power cut thrown from a
        // request comes out where the program stands. A started program has an empty pool.
        d.opts = optionsFor(d, OptionsRole::Start);
        modes[d.name].folderChoice = d.folderChoice;
        if (d.onCapable && d.folderChoice && !d.policySet && !prefeatureTaken.count(d.idx)) {
            // The state folder as it stands before the feature is ever used here: what a backup taken then would hold (restore-prefeature-state).
            prefeatureTaken.insert(d.idx);
            std::error_code bec;
            fs::remove_all(opt.dir / d.name / "prefeature", bec);
            fs::copy(d.state, opt.dir / d.name / "prefeature", fs::copy_options::recursive, bec);
        }
        d.dev.reset(new Device(*d.store, d.root, d.state, d.opts));
        Dev *dp = &d;
        watchForStalePuts(d);
        auto hit = [dp](const char *name) {
            if (dp->cutHook == name && --dp->cutCount == 0) {
                dp->hookFired = true;
                return true;
            }
            return false;
        };
        d.dev->hooks.afterStore = [this, hit, dp](const std::string &) {
            if (hit("afterStore")) throw PowerCut();
            if (opt.retention && opt.pretendDelete) interleaveAtPublish(*dp);  // (a cleaner may take a step while this one publishes)
        };
        d.dev->hooks.beforeRename = [hit](const std::string &) { if (hit("beforeRename")) throw PowerCut(); };
        d.dev->hooks.stopAfterBatch = [hit](size_t) { return hit("stopAfterBatch"); };
        d.dev->hooks.stopBeforeSnapshot = [hit]() { return hit("stopBeforeSnapshot"); };
        if (opt.retention && opt.pretendDelete) {
            // (the writer's half, slice D2: a cleaner may take a step between a put's choice of a reused piece and its checks, and between the batches and the after-check)
            d.dev->hooks.stopBeforeGuard = [this, dp]() { interleaveAtPublish(*dp); return false; };
            d.dev->hooks.stopAfterAppend = [this, dp]() { interleaveAtPublish(*dp); return false; };
        }
        d.dev->hooks.afterDiskChange = [this, hit, dp](const std::string &path) {
            if (!hit("afterDiskChange")) return false;
            noteArrivalCut(*dp, path);
            return true;
        };
        d.dev->hooks.stopAfterGroupRestored = [hit]() { return hit("stopAfterGroupRestored"); };
        d.dev->hooks.stopAfterGroupDurable = [hit]() { return hit("stopAfterGroupDurable"); };
        d.dev->hooks.breakListing = [dp](const std::string &rel, size_t listed) {
            if (!dp->listBreakArmed || int(listed) != dp->listBreakK) return false;
            dp->listBreakArmed = false;
            dp->brokeRel = rel;
            dp->brokeK = int(listed);
            return true;
        };
        d.dev->hooks.clock = [this]() { return kClockBase + int64_t(step) * 1000; };
        d.dev->hooks.failGroupSync = [dp]() {
            if (!dp->diskFail) return false;
            dp->diskFail = false;
            dp->hookFired = true;  // counts as a fault that fired
            return true;
        };
        d.dev->hooks.afterOwnRulePair = [this, dp, hit]() {
            onOwnRulePair(*dp);  // (the policy file is written: the model moves first, a power cut comes after)
            if (hit("afterOwnRulePair")) throw PowerCut();
        };
        d.dev->hooks.afterRulePair = [this, dp, hit]() {
            onRulePair(*dp);  // (the policy file is written: the model moves first, a power cut comes after)
            if (hit("afterRulePair")) throw PowerCut();
        };
        if (d.onCapable) {
            d.dev->hooks.afterPolicyWrite = [dp, hit]() {
                dp->policyWritten = true;
                if (hit("afterPolicyWrite")) throw PowerCut();
            };
            d.dev->hooks.afterPinRaise = [hit]() { if (hit("afterPinRaise")) throw PowerCut(); };
            d.dev->hooks.afterSweepBatch = [hit]() { if (hit("afterSweepBatch")) throw PowerCut(); };
            d.dev->hooks.afterHLine = [hit]() { return hit("afterHLine"); };
            d.dev->hooks.beforeDeleteOnlineBatch = [hit]() { return hit("beforeDeleteOnlineBatch"); };
            d.dev->hooks.afterDeleteOnlineBatch = [hit]() { return hit("afterDeleteOnlineBatch"); };
            d.dev->hooks.beforeMoveOnlineBatch = [hit]() { return hit("beforeMoveOnlineBatch"); };
            d.dev->hooks.afterMoveOnlineBatch = [hit]() { return hit("afterMoveOnlineBatch"); };
            auto before = d.dev->observer.applied;
            d.dev->observer.applied = [dp, before](const std::string &path, Device::Note kind, const std::string &by, const std::string &copyOf, uint64_t size, int64_t mtime) {
                if (!dp->policySet) dp->appliedBeforePolicy = true;
                if (before) before(path, kind, by, copyOf, size, mtime);
            };
            if (d.folderChoice && !d.policySet) answerSetup(d);  // the setup question comes before the first pull
        }
    }

    // ---- "no-lost-delete" (online-only design, section 12, Checks, item 1): a file leaves the drive only because a person deleted it.
    // `userDeleted[computer index]` is every path a test person removed on that computer since the previous check of it: a delete, a
    // rename or move away (a folder's files each), a folder tree removed or replaced by a file, a file made way for a folder, and the
    // newer files a restore to a moment moved out. The simulator keeps it from its own acts and looks at its own disk; it never reads
    // the engine. Every removal goes through logUserDeleted. FUTURE (not built yet): `moveOnline` and confirmed removes of the
    // online-only steps log here too, each with its own `how`; nothing else may add to userDeleted.
    std::map<int, std::map<std::string, std::string>> userDeleted;  // computer index -> path -> how it was removed
    std::map<DeviceId, uint64_t> lostDeleteSeq;                     // batches of each journal the check has already read
    // What people removed, for the whole run (never cleared): (path, content key of the bytes on the disk just before the removal,
    // as keyOfBytes makes it, the key a put's recipe has). A journaled Delete with base version V at path P passes if the computer
    // that journaled it had a person remove P since its previous settle (userDeleted), or if (P, key of V's bytes) is here.
    std::set<std::pair<std::string, std::string>> removedKeys;
    std::map<VersionId, std::string> putKey;  // version of every put in the journals the check has read -> keyOfRecipe of its recipe
    // The files at `path` now (the path itself, or every file under a folder) with the content key of each one's bytes, to be passed
    // to logUserDeleted after the act.
    std::vector<std::pair<std::string, std::string>> filesAt(Dev &d, const std::string &path) {
        std::vector<std::pair<std::string, std::string>> out;
        const FileFacts f = fileFacts(d.root / path);
        if (f.kind == FileFacts::Folder) {
            for (const auto &kv : scan(d.root / path))
                if (!kv.second.dir) out.push_back({path + "/" + kv.first, keyOfBytes(readFile(d.root / path / kv.first))});
        } else if (f.kind != FileFacts::Missing) out.push_back({path, keyOfBytes(readFile(d.root / path))});
        return out;
    }
    // Logs the paths in `was` that a person's act has taken off this computer's disk (those no longer a file there).
    void logUserDeleted(Dev &d, const std::vector<std::pair<std::string, std::string>> &was, const char *how) {
        std::map<std::string, size_t> deletes;
        bool haveDeletes = false;
        for (const auto &w : was)
            if (fileFacts(d.root / w.first).kind != FileFacts::File) {
                userDeleted[d.idx][w.first] = how;
                removedKeys.insert(w);
                const auto e = d.entries.find(w.first);
                if (d.onCapable && e != d.entries.end() && !d.away.count(w.first)) {
                    if (!haveDeletes) { deletes = ownDeleteCounts(d); haveDeletes = true; }
                    const auto n = deletes.find(w.first);
                    d.away[w.first] = {e->second, n == deletes.end() ? size_t(0) : n->second};
                }
            }
    }


    // ---- "no-stale-put" (online-only design, section 12, Checks, item 3): the oracle tables. Kept by the simulator from its own acts and
    // from what each engine reports (the observer's `applied`, and the journal object a computer puts); never read back from the engine.
    // A tick is a per-computer counter advanced at every event logged, so two events never share one: user actions, in the order the
    // simulator performs them, then each arrival or put as it is reported. The tables are never cleared.
    struct Wrote { uint64_t tick; std::string key; };
    std::map<int, std::map<std::string, std::vector<Wrote>>> userWrote;  // computer index -> path -> every user write (tick, content key)
    std::map<int, std::map<std::string, uint64_t>> arrived;              // computer index -> path -> tick of the last pull or own put there
    std::map<int, uint64_t> ticks;                                       // computer index -> last tick used
    uint64_t nextTick(const Dev &d) { return ++ticks[d.idx]; }
    // A person's write at `path` (a write, a copy, a flag change), or the bytes that a rename or move leaves at the new path, or a restore.
    void logUserWrote(Dev &d, const std::string &path, const std::string &key) { userWrote[d.idx][path].push_back({nextTick(d), key}); }
    // The files `was` (path, key: what filesAt read before the act) now stand under `to` instead of `from`.
    void logUserMoved(Dev &d, const std::vector<std::pair<std::string, std::string>> &was, const std::string &from, const std::string &to) {
        for (const auto &w : was) logUserWrote(d, to + w.first.substr(from.size()), w.second);
    }
    // FUTURE (online-only; the engine has none of these yet, so nothing calls them and they do nothing): a person's rename of an
    // online-only file (`moveOnline`, whose put is exempt from all three clauses), a file hydrated, a spare returned beside its name
    // (each arrives bytes: arrived[computer][path] = nextTick). Do not give them behavior before the engine has the feature.
    // The files a moveOnline step expects the program to put at their new names: (computer, new path, key of the recipe). Never cleared.
    std::set<std::tuple<int, std::string, std::string>> moveExpect;
    void oracleMoveOnline(Dev &d, const std::string &dest, const std::string &key) { moveExpect.insert({d.idx, dest, key}); }
    void oracleHydrated(Dev &, const std::string &) {}
    void oracleSpareReturned(Dev &, const std::string &) {}
    bool isMoveOnlinePut(const Dev &d, const Change &c) const { return c.kind == Change::Put && moveExpect.count({d.idx, c.path, keyOfRecipe(c.recipe)}) != 0; }
    // What the oracle knows of every put the journals of this run hold (by version).
    struct PutInfo { std::string path, key; bool exec; };
    std::map<VersionId, PutInfo> putInfo;
    // The content key of each computer's file as the engine's last walk read it (the start of a pass), by path; cached by the file's facts.
    struct WalkKey { uint64_t size; int64_t mtime, changeNs; uint64_t inode; std::string key; };
    std::map<int, std::map<std::string, WalkKey>> walkKey;
    // The old bytes of every path, kept only for the no-stale-put plant.
    std::map<std::string, std::vector<Bytes>> plantOld;
    struct StaleFound { std::string path, message; unsigned devices; };
    std::vector<StaleFound> stalePending, comebackPending;
    // The content key of the file at `rel` on this computer's disk now; "" if there is no file.
    std::string diskKey(const Dev &d, const std::string &rel) {
        std::error_code ec;
        if (!fs::is_regular_file(d.root / rel, ec) || ec) return std::string();
        return keyOfBytes(readFile(d.root / rel));
    }
    static bool isProgramCopyName(const std::string &path) {
        return isCopyName(path) || path.find(" (kept copy ") != std::string::npos;
    }
    // ---- online-only S4b, promise 22 (off-means-off): a pull places a file in a folder that is off only if this computer already had bytes at that
    // name (the file had a record: resident files stay current, D5) or the file is a copy the program makes of the person's own. The allowed set comes
    // from the oracle's tables (userWrote, arrived), never from the disk. The observer calls noteOffArrival; the check reads what it kept.
    struct OffArrival { int dev; std::string path; };
    std::vector<OffArrival> offPending;
    uint64_t nOffArrivalsSeen = 0;
    void noteOffArrival(Dev &d, const std::string &path) {
        if (!d.onCapable || !d.policySet || !onRuleOff(d, path) || isProgramCopyName(path)) return;
        ++nOffArrivalsSeen;
        if (userWrote[d.idx].count(path) || arrived[d.idx].count(path) || oracleHydrated(d).count(path)) return;
        if (offPending.size() < 8) offPending.push_back({d.idx, path});
    }
    // ---- promise 22, the request-log half: every read of a pack the program makes is judged as it is made, against the oracle's tables (never the disk).
    // pieceOwners: every path of the drive that a put (of any version) names a piece in, kept from the journal objects the computers put.
    // A path is held back on `d` when its folder is off by the policy the person gave and it is none of: a copy the program makes of the person's own
    // file, a file the person wrote there, a file that already arrived there (it had bytes: it stays current), and (no feature yet) a hydrated file.
    // A piece is off-only when it has owners and every one is held back. A read of a pack is a violation if (a) it is not the whole pack, it takes in
    // a piece that is off-only, and the pieces with an owner that is not held back are under half of the bytes it answered (a stretch of nearby ranges
    // merged is incidental when at least half of it is wanted, as a whole pack is), or (b) it is the whole pack, some piece is off-only, and the pieces with an owner that is not held back are under half of it.
    std::map<Fingerprint, std::set<std::string>> pieceOwners;
    std::map<std::string, std::vector<PackEntry>> packEntries;  // packs never change; the index of one, read once
    struct OffRead { int dev; std::string pack, why; };
    std::vector<OffRead> offReadPending;
    uint64_t nOffReadsJudged = 0;
    bool heldBack(const Dev &d, const std::string &path) {
        return onRuleOff(d, path) && !isProgramCopyName(path) && !userWrote[d.idx].count(path) && !arrived[d.idx].count(path) && !oracleHydrated(d).count(path);
    }
    // ---- online-only S4c: the paths this computer was asked to bring by `hydrate` (the explicit set of the step, kept from the moment it was asked: the
    // pieces are read before the observer says a file arrived). Promise 22 allows a read or a placement for them; the oracle's tables, never the disk.
    std::map<int, std::set<std::string>> hydratedPaths;
    const std::set<std::string> &oracleHydrated(const Dev &d) const {
        static const std::set<std::string> none;
        const auto it = hydratedPaths.find(d.idx);
        return it == hydratedPaths.end() ? none : it->second;
    }
    // The pieces of every version that arrived on a computer under any name (a conflict copy is placed under a name derived on that computer, which no
    // journal names): what the drive showed at the name the pull placed, read from the simulator's truth journals when the pull reported it (never the
    // disk). A computer has a record of such a file, so its pieces are wanted there whatever folder the paths that own them are in.
    std::map<int, std::set<Fingerprint>> arrivedPieces;
    std::map<int, std::set<std::string>> arrivedKeys;  // the content keys of the files a pull put on a computer's disk (by what the drive showed then)
    uint64_t truthEpoch = 0;       // counts the journal objects computers put; the cached state below is of that many
    uint64_t truthStateEpoch = ~uint64_t(0);
    State truthStateCache;
    void noteArrivedPieces(Dev &d, const std::string &path) {
        if (truthStateEpoch != truthEpoch) {
            DriveState ds;
            JournalReader reader(truth, cr());
            auto ids = reader.devices();
            if (!ids.ok()) return;
            for (const DeviceId &id : ids.value) {
                if (junkIds.count(id)) continue;
                auto got = reader.readAfter(id, 0);
                if (!got.ok()) return;
                for (Batch &b : got.value) ds.addBatch(std::move(b));
            }
            truthStateCache = ds.state();
            truthStateEpoch = truthEpoch;
        }
        const auto f = truthStateCache.files.find(path);
        if (f != truthStateCache.files.end()) arrivedKeys[d.idx].insert(keyOfRecipe(f->second.recipe()));
        if (f != truthStateCache.files.end() && isCopyName(path)) {
            // A copy name several puts derive (one writer, one path, the same day): the state holds only the newest, and this computer may be
            // placing an older one (seed 8034). Every such put's pieces count as arrived here. Pieces only: arrivedKeys (no-stale-put's
            // stranded exemption) keeps to what the state shows.
            for (const PutNote &pn : putNotes) {
                std::string name;
                for (int k = 1; k <= 12; ++k)
                    if (conflictNameFor(pn.path, pn.deviceName, pn.timeMs, k, name) && name == path) {
                        for (const Fingerprint &fp : pn.pieces) arrivedPieces[d.idx].insert(fp);
                        break;
                    }
            }
        }
        if (f == truthStateCache.files.end()) {
            // Not in the state now (a conflict copy the drive has since settled, under a name this computer derived): the journals' puts name it.
            // A put of the path `q`, written by a computer called `n` at time `t`, is the copy `path` when conflictNameFor(q, n, t, k) says so.
            if (!isCopyName(path)) return;
            for (const PutNote &pn : putNotes) {
                std::string name;
                for (int k = 1; k <= 12; ++k)
                    if (conflictNameFor(pn.path, pn.deviceName, pn.timeMs, k, name) && name == path) {
                        for (const Fingerprint &fp : pn.pieces) arrivedPieces[d.idx].insert(fp);
                        arrivedKeys[d.idx].insert(pn.key);
                        break;
                    }
            }
            return;
        }
        for (const RecipePiece &rp : f->second.recipe().pieces) arrivedPieces[d.idx].insert(rp.fp);
    }
    // Every put the journals of this run hold, as it was put: its path, the writer's name and time, and its pieces (kept for noteArrivedPieces).
    struct PutNote { std::string path, deviceName; int64_t timeMs; std::vector<Fingerprint> pieces; std::string key; };
    std::vector<PutNote> putNotes;
    // A pull placed a file and the power was cut before observer.applied: the program wrote the placing record first, so after it starts again the
    // computer has a record of the file (resident, kept current). The arrival counts as if the observer had been told (promise 22: arrivals survive a power cut).
    void noteArrivalCut(Dev &d, const std::string &path) {
        std::error_code ec;
        if (!fs::is_regular_file(d.root / path, ec) || ec) return;  // a removal or a folder: nothing arrived
        noteArrivedPieces(d, path);
        arrived[d.idx][path] = nextTick(d);
        ownArrival[d.idx].erase(path);
    }
    int pieceState(const Dev &d, const Fingerprint &fp) {  // 0: no known owner, 1: off-only, 2: an owner that is not held back wants it
        const auto ap = arrivedPieces.find(d.idx);
        if (ap != arrivedPieces.end() && ap->second.count(fp)) return 2;
        const auto it = pieceOwners.find(fp);
        if (it == pieceOwners.end() || it->second.empty()) return 0;
        for (const std::string &p : it->second)
            if (!heldBack(d, p)) return 2;
        return 1;
    }
    const std::vector<PackEntry> *entriesOf(const std::string &pack) {
        auto it = packEntries.find(pack);
        if (it != packEntries.end()) return &it->second;
        auto idx = readPackIndex(mem, pack, cr());
        if (!idx.ok()) return nullptr;
        return &(packEntries[pack] = std::move(idx.value));
    }
    // Why a read of `pack` from `off` (the answer was `got` bytes) breaks promise 22 on `d`; "" if it does not.
    std::string offReadWhy(Dev &d, const std::string &pack, uint64_t off, uint64_t got) {
        if (!d.onCapable || !d.folderChoice || !d.policySet || pack.compare(0, 6, kPackPrefix) != 0) return std::string();  // (run with the option off, a program is as it is today)
        const auto obj = mem.objects.find(pack);
        if (obj == mem.objects.end() || got == 0) return std::string();
        const std::vector<PackEntry> *entries = entriesOf(pack);
        if (!entries) return std::string();
        const uint64_t size = obj->second.size();
        const bool whole = off == 0 && got >= size;
        uint64_t wanted = 0;
        int nIn = 0, nWanted = 0, nOff = 0;
        bool offOnly = false;
        std::string which;
        for (const PackEntry &e : *entries) {
            if (!whole && (e.offset >= off + got || e.offset + e.length <= off)) continue;  // not in the range read
            const int st = pieceState(d, e.fp);
            ++nIn;
            if (st == 2) { wanted += e.length; ++nWanted; }
            if (st == 1) ++nOff;
            if (st == 1 && !offOnly) { offOnly = true; which = toHex(e.fp).substr(0, 12) + " (of " + *pieceOwners[e.fp].begin() + ")"; }
        }
        if (!offOnly) return std::string();
        if (!whole && wanted * 2 >= got) return std::string();  // a stretch (nearby ranges merged) of which allowed or on-folder paths want at least half: the off-only pieces in it are incidental
        if (!whole) return "read piece " + which + " of pack " + pack.substr(6, 12) + " (bytes " + std::to_string(off) + " to " + std::to_string(off + got) + "), which belongs only to files of folders it keeps off (the read takes in " + std::to_string(nIn) + " pieces: " + std::to_string(nWanted) + " wanted, " + std::to_string(nOff) + " off-only)";
        if (wanted * 2 < size)
            return "read the whole of pack " + pack.substr(6, 12) + " (" + std::to_string(size) + " bytes), of which files of folders it keeps on want only " + std::to_string(wanted) + " bytes, and piece " + which + " belongs only to files of folders it keeps off";
        return std::string();
    }
    void noteOffRead(Dev &d, const std::string &pack, uint64_t off, uint64_t len, uint64_t got) {
        (void)len;
        if (pack.compare(0, 6, kPackPrefix) != 0) return;
        ++nOffReadsJudged;
        std::string why = offReadWhy(d, pack, off, got);
        if (!why.empty()) {  // a file this computer has a record of stays current (D5): the newest version at every name that ever arrived here is wanted
            for (const auto &kv : arrived[d.idx]) noteArrivedPieces(d, kv.first);
            why = offReadWhy(d, pack, off, got);
        }
        if (!why.empty() && offReadPending.size() < 8) offReadPending.push_back({d.idx, pack, why});
    }
    void watchForStalePuts(Dev &d) {
        Dev *dp = &d;
        d.store->onPut = [this, dp](const std::string &key, const Bytes &bytes) { noteJournalPut(*dp, key, bytes); };
        d.store->onRead = [this, dp](const std::string &key, uint64_t off, uint64_t len, uint64_t got) { noteOffRead(*dp, key, off, len, got); };
        d.dev->observer.applied = [this, dp](const std::string &path, Device::Note kind, const std::string &, const std::string &, uint64_t, int64_t) {
            if (kind != Device::Note::Deleted) {
                noteArrivedPieces(*dp, path);
                noteOffArrival(*dp, path);
                arrived[dp->idx][path] = nextTick(*dp);
                ownArrival[dp->idx].erase(path);
            }
        };
        d.dev->observer.kept = [this, dp](const std::string &path, const std::string &keptAs, bool becauseCutView) {
            logDev(*dp, std::string("keeps ") + path + " as " + keptAs + (becauseCutView ? " (cut view)" : " (other file)"));
            // The engine moved a file it could not show to be a person's edit beside its name: the person's unpublished version
            // (if the ledger holds one) is the file at the new name now. Not a person's rename: nothing is excused by it.
            auto it = dp->ledger.find(path);
            if (it == dp->ledger.end()) return;
            auto e = it->second;
            dp->ledger.erase(it);
            dp->ledger[keptAs] = e;
        };
        d.dev->observer.walked = [this, dp](const std::string &path, const FileFacts &facts) {
            auto &mine = walkKey[dp->idx];
            if (facts.kind != FileFacts::File) { if (facts.kind == FileFacts::Missing) mine.erase(path); return; }
            auto it = mine.find(path);
            if (it != mine.end() && facts.changeNs != 0 && facts.inode != 0 && it->second.size == facts.size && it->second.mtime == facts.mtimeMs &&
                it->second.changeNs == facts.changeNs && it->second.inode == facts.inode)
                return;
            std::error_code ec;
            if (!fs::is_regular_file(dp->root / path, ec) || ec) { mine.erase(path); return; }
            mine[path] = {facts.size, facts.mtimeMs, facts.changeNs, facts.inode, keyOfBytes(readFile(dp->root / path))};
        };
    }
    // What the drive shows at `path` from the bucket's journals, leaving out the one batch (device, sequence) a put is judged in:
    // the visible file's bytes key and flag, and whether the path's newest event is a Delete. Read from the journals the simulator
    // keeps (truth), never from a computer's engine.
    struct DriveAtPath { bool visible = false; std::string key; bool exec = false; bool newestIsDelete = false; VersionId version; };  // version: of the visible file, or of the newest delete
    DriveAtPath driveAtPath(const std::string &path, const DeviceId &exceptDevice, uint64_t exceptSequence) {
        DriveState ds;
        JournalReader reader(truth, cr());
        auto ids = reader.devices();
        DriveAtPath r;
        if (!ids.ok()) return r;
        for (const DeviceId &id : ids.value) {
            if (junkIds.count(id)) continue;
            auto got = reader.readAfter(id, 0);
            if (!got.ok()) return r;
            for (Batch &b : got.value)
                if (!(b.device == exceptDevice && b.sequence == exceptSequence)) ds.addBatch(std::move(b));
        }
        const State st = ds.state();
        const auto f = st.files.find(path);
        if (f != st.files.end() && !f->second.conflictCopy) {
            r.visible = true;
            r.key = keyOfRecipe(f->second.recipe());
            r.exec = f->second.executable;
            r.version = f->second.version;
            return r;
        }
        const std::vector<HistoryEntry> h = ds.history(path);
        r.newestIsDelete = !h.empty() && h.back().kind == Change::Delete;
        if (r.newestIsDelete) r.version = h.back().version;
        return r;
    }
    // The one exemption of clause (iii): the file the drive shows at the path already has the put's bytes and flag (a harmless repeat).
    bool repeatsDriveFile(const DriveAtPath &drive, const std::string &putKey, bool putExec) const {
        return drive.visible && drive.key == putKey && drive.exec == putExec;
    }
    uint64_t nExemptPuts = 0;  // puts that clause (iii) let pass because repeatsDriveFile was true
    // The second exemption of clause (iii), decided from the simulator's own knowledge of the bucket (truth and truth.over, never the
    // engine): no readable record mentions the put's name at that moment, and the deletion or newer version the check points to sits in
    // a record that could not be read. (A flipped batch makes its own journal unreadable from that batch on; see hiddenPastExempts.)
    bool hiddenExempt(const std::string &path, const DeviceId &exceptDevice, uint64_t exceptSequence, const DriveAtPath &drive) {
        if (!drive.visible && !drive.newestIsDelete) return false;  // nothing is pointed to (the "other" cell is never exempt)
        std::vector<Batch> all;
        JournalReader reader(truth, cr());
        auto ids = reader.devices();
        if (!ids.ok()) return false;
        for (const DeviceId &id : ids.value) {
            if (junkIds.count(id)) continue;
            auto got = reader.readAfter(id, 0);
            if (!got.ok()) return false;
            for (Batch &b : got.value) all.push_back(std::move(b));
        }
        std::set<std::string> flipped;
        for (const auto &kv : truth.over) flipped.insert(kv.first);
        return hiddenPastExempts(all, flipped, path, exceptDevice, exceptSequence, drive.version);
    }
    // The third exemption of clause (iii), from the bucket as the simulator knows it (see unreadableHistoryExempt).
    bool strandedExempt(const Dev &d, const Change &c, const std::string &key, const DeviceId &device, uint64_t sequence) {
        if (!c.base.none()) return false;
        const auto ak = arrivedKeys.find(d.idx);
        if (ak == arrivedKeys.end() || !ak->second.count(key)) return false;
        std::vector<Batch> all;
        JournalReader reader(truth, cr());
        auto ids = reader.devices();
        if (!ids.ok()) return false;
        for (const DeviceId &id : ids.value) {
            if (junkIds.count(id)) continue;
            auto got = reader.readAfter(id, 0);
            if (!got.ok()) return false;
            for (Batch &b : got.value) all.push_back(std::move(b));
        }
        std::set<std::string> flipped;
        for (const auto &kv : truth.over) flipped.insert(kv.first);
        return unreadableHistoryExempt(all, flipped, c.path, device, sequence);
    }
    uint64_t nExemptStranded = 0;  // puts that clause (iii) let pass because strandedExempt was true
    uint64_t nExemptHidden = 0;  // puts that clause (iii) let pass because hiddenExempt was true
    uint64_t nExemptUnreadableOwn = 0;  // puts that clause (iii) let pass only because the arrival at the path was the computer's own put in an unreadable batch
    std::map<int, std::map<std::string, OwnArrival>> ownArrival;  // computer index -> path -> where the last arrival there came from, when it was its own put
    // The arrival tick for judging a put at `path` on `d`, with the own-put arrival in an unreadable record ignored.
    uint64_t arrivalTickForJudging(const Dev &d, const std::string &path, uint64_t last) {
        const auto oa = ownArrival[d.idx].find(path);
        if (oa == ownArrival[d.idx].end()) return last;
        std::vector<Batch> all;
        JournalReader reader(truth, cr());
        auto ids = reader.devices();
        if (!ids.ok()) return last;
        for (const DeviceId &id : ids.value) {
            if (junkIds.count(id)) continue;
            auto got = reader.readAfter(id, 0);
            if (!got.ok()) return last;
            for (Batch &b : got.value) all.push_back(std::move(b));
        }
        std::set<std::string> flipped;
        for (const auto &kv : truth.over) flipped.insert(kv.first);
        return effectiveArrival(flipped, all, &oa->second, last);
    }

    // A computer's journal object is in the bucket: every put in it is judged now, and what is found is reported by the next settleAndCheck.
    void noteJournalPut(Dev &d, const std::string &objectKey, const Bytes &bytes) {
        if (objectKey.compare(0, 8, "journal/") != 0) return;
        ++truthEpoch;
        auto got = decodeBatch(bytes, objectKey, cr());
        if (!got.ok()) return;
        const Batch &b = got.value;
        for (size_t i = 0; i < b.changes.size(); ++i) {
            const Change &c = b.changes[i];
            if (c.kind != Change::Put) continue;
            for (const RecipePiece &rp : c.recipe.pieces) pieceOwners[rp.fp].insert(c.path);
            {
                PutNote pn{c.path, b.deviceName, b.timeMs, {}, keyOfRecipe(c.recipe)};
                for (const RecipePiece &rp : c.recipe.pieces) pn.pieces.push_back(rp.fp);
                putNotes.push_back(std::move(pn));
            }
            const VersionId v{b.device, b.sequence, uint32_t(i)};
            if (putInfo.count(v)) continue;  // the same batch put again
            const std::string k = keyOfRecipe(c.recipe);
            const auto bi = c.base.none() ? putInfo.end() : putInfo.find(c.base);
            const bool keep = bi != putInfo.end() && bi->second.path != c.path;  // the base is at another path
            const bool copy = isProgramCopyName(c.path);
            const bool moved = isMoveOnlinePut(d, c);
            std::string bad;
            bool comeback = false;
            if (!copy && !moved) {  // (i) the bytes were on this disk, at the start or the end of the pass
                const auto wk = walkKey[d.idx].find(c.path);
                if ((wk == walkKey[d.idx].end() || wk->second.key != k) && diskKey(d, c.path) != k)
                    bad = "(i) the bytes put were on this computer's disk at that path neither when the pass began nor when it ended";
            }
            if (bad.empty() && !keep && !moved && bi != putInfo.end() && bi->second.key == k && bi->second.exec == c.executable)
                bad = "(ii) the bytes put are those of the version the put is based on (same bytes, same flag)";
            if (bad.empty() && !keep && !moved && !copy) {  // (iii) a person wrote these bytes here after the last arrival there
                const auto ar = arrived[d.idx].find(c.path);
                const uint64_t last = ar == arrived[d.idx].end() ? 0 : ar->second;
                bool fresh = false;
                const auto uw = userWrote[d.idx].find(c.path);
                if (uw != userWrote[d.idx].end())
                    for (const Wrote &w : uw->second)
                        if (w.key == k && w.tick > last) fresh = true;
                if (!fresh) {
                    const DriveAtPath drive = driveAtPath(c.path, b.device, b.sequence);  // the drive as it stood before this batch
                    if (repeatsDriveFile(drive, k, c.executable)) ++nExemptPuts;
                    else if (hiddenExempt(c.path, b.device, b.sequence, drive)) ++nExemptHidden;
                    else if (strandedExempt(d, c, k, b.device, b.sequence)) ++nExemptStranded;
                    else {
                        // last resort: the arrival at the path was this computer's own put in an unreadable record, so it does not count
                        bool freshIgnoringOwn = false;
                        if (uw != userWrote[d.idx].end() && ownArrival[d.idx].count(c.path)) {
                            const uint64_t eff = arrivalTickForJudging(d, c.path, last);
                            for (const Wrote &w : uw->second)
                                if (w.key == k && w.tick > eff) freshIgnoringOwn = true;
                        }
                        if (freshIgnoringOwn) ++nExemptUnreadableOwn;
                        else {
                            comeback = d.stateLost && drive.newestIsDelete;
                            const char *cell = drive.visible ? "older bytes over a newer version (the drive's file at that path has other bytes)"
                                             : drive.newestIsDelete ? "brings back a removed file (the newest event at that path is a delete)"
                                                                    : "other (the drive shows no file at that path and its newest event is not a delete)";
                            bad = std::string("(iii) no person wrote those bytes at that path on this computer after the last time a pull or its own put left bytes there; this put ") + cell;
                        }
                    }
                }
            }
            if (!bad.empty() && comeback) {
                // The one comeback this promise is about: a computer that lost its records put a file the drive had deleted back under its
                // own name, and no person wrote those bytes there since. It is reported before no-stale-put, which sees the same put.
                if (comebackPending.empty())
                    comebackPending.push_back({c.path, "no-comeback: " + d.name + " had lost its snapshot and state, and put " + c.path + " in batch " + std::to_string(b.sequence) + " of journal " + toHex(b.device).substr(0, 8) + " under its own name though the drive's newest event at that path was a delete and no person wrote those bytes there since; the deleted file came back", 1u << d.idx});
            } else if (!bad.empty() && stalePending.empty())
                stalePending.push_back({c.path, "no-stale-put: " + d.name + " put " + c.path + " in batch " + std::to_string(b.sequence) + " of journal " + toHex(b.device).substr(0, 8) + ", and " + bad, 1u << d.idx});
            putInfo[v] = {c.path, k, c.executable};
            {
                const auto prev = arrived[d.idx].find(c.path);
                const uint64_t before = prev == arrived[d.idx].end() ? 0 : prev->second;
                arrived[d.idx][c.path] = nextTick(d);  // its own put leaves these bytes there
                ownArrival[d.idx][c.path] = OwnArrival{b.device, b.sequence, before};
            }
        }
    }
    // A computer that lost its records must never bring back, under its own name, a file the drive deleted (judged where the put is
    // journaled: the oracle's own tables say whether a person wrote the bytes; a kept copy, a trashed file, or a file followed away
    // is all that may remain).
    void checkNoComeback() {
        Scope prof("checkNoComeback");
        if (skipped("no-comeback")) { comebackPending.clear(); return; }
        if (comebackPending.empty()) return;
        const StaleFound f = comebackPending.front();
        comebackPending.clear();
        fail("no-comeback", f.path, f.message, f.devices);
    }
    void checkNoStalePut() {
        Scope prof("checkNoStalePut");
        if (skipped("no-stale-put")) { stalePending.clear(); return; }
        if (stalePending.empty()) return;
        const StaleFound f = stalePending.front();
        stalePending.clear();
        fail("no-stale-put", f.path, f.message, f.devices);
    }

    // A restore step's removals (the newer files it moves out of the folder) are done by the program for the person's restore; the sim
    // sees them only as files gone from the disk. restoreStepWatched keeps the disk as it is when the step's first settle ends (just
    // before the restore act), and the next settle (lightConvergeBody, which pulls other computers' removals too) first logs what the
    // act took off the disk.
    Dev *restoreWatch = nullptr;
    std::vector<std::pair<std::string, std::string>> restoreWas;
    std::map<std::string, bool> restoreWasExec;  // the executable flag of each file in restoreWas (a restore may change only that)
    void restoreWatchStart() {
        restoreWas.clear();
        restoreWasExec.clear();
        for (const auto &kv : scanVisible(*restoreWatch))
            if (!kv.second.dir) {
                restoreWas.push_back({kv.first, keyOfBytes(readFile(restoreWatch->root / kv.first))});
                restoreWasExec[kv.first] = kv.second.exec;
            }
    }
    void restoreWatchEnd() {
        Dev &d = *restoreWatch;
        restoreWatch = nullptr;
        logUserDeleted(d, restoreWas, "restore-removal");
        {   // what the restore wrote: every file whose bytes or executable flag are not what the disk held before it
            std::map<std::string, std::string> before(restoreWas.begin(), restoreWas.end());
            for (const auto &kv : scanVisible(d)) {
                if (kv.second.dir) continue;
                const std::string key = keyOfBytes(readFile(d.root / kv.first));
                const auto it = before.find(kv.first);
                if (it == before.end() || it->second != key || restoreWasExec[kv.first] != kv.second.exec) logUserWrote(d, kv.first, key);
            }
        }
        restoreWas.clear();
        restoreWasExec.clear();
    }
    // A restore to a moment that takes newer files out was killed while it removed them, and the folder it left has no file (the one
    // newer file was the folder's only file) while the drive records files. The program then starts again and its retry is refused, as
    // it must be: an unfinished removal record is dropped at the start, so the folder looks emptied (docs/design.md, "An empty folder is
    // not a deletion"). restoreStep fails any retry that is not ok; this is the one refusal it must not fail, and only in exactly this
    // situation: (1) the failure is the retry's "folder is empty" hold, (2) the step's log line says removeNewer with a kill at
    // "removing" or "removed", (3) the disk held a file when the restore began, (4) it holds none now, (5) the drive records files.
    // It is not skipped. Nothing may be lost: every file the restore took off the disk is in a version of the drive, and no unpublished
    // file of the person is gone. The person answers the program's question as everywhere else (Delete All), and after a full sync the
    // taken files are listed as deleted on every computer, with their bytes in the drive, so a person can bring each back.
    // Returns false when the situation is not exactly this one (the failure then stands).
    bool restoreHoldRoute(Dev &d, const Fail &f) {
        if (f.check != "restore" || !f.path.empty() || f.detail != "applying the plan failed: the folder is empty, and held files at the last sync") return false;
        if (restoreWatch != &d || !d.dev) return false;
        bool killedRemoving = false;
        const std::string said = d.name + " restores the drive to a moment, ";
        for (auto it = lines.rbegin(); it != lines.rend(); ++it)
            if (it->text.compare(0, said.size(), said) == 0) {
                killedRemoving = it->text.find(", newer files move") != std::string::npos &&
                                 (it->text.find("(interrupted, kind 1 at removing)") != std::string::npos || it->text.find("(interrupted, kind 1 at removed)") != std::string::npos);
                break;
            }
        if (!killedRemoving) return false;
        std::vector<std::pair<std::string, std::string>> had;
        for (const auto &w : restoreWas)
            if (!isTempName(w.first)) had.push_back(w);
        if (had.empty()) return false;
        uint64_t files = 0;
        if (!d.dev->emptyNow(files) || files == 0) return false;
        if (opt.plant == "restore-hold" && !plantFired) {  // the engine says "empty" while the person's file is there: the route must not take it
            const std::string &rel = had.front().first;
            if (ensureParents(d, rel)) {
                std::ofstream(d.root / rel, std::ios::binary) << "x";
                plantFired = true;
                log(~0u, "-- planted for restore-hold: " + rel + " put back on " + d.name + " while the program says the folder is empty");
            }
        }
        for (const auto &kv : scanVisible(d))
            if (!kv.second.dir && !isTempName(kv.first)) return false;
        for (const auto &kv : d.ledger)
            if (!isLeft(d, kv.first) && fileFacts(d.root / kv.first).kind != FileFacts::File)
                fail("restore", kv.first, "a file the person had not synced yet was removed by a restore that was killed (the folder was left empty)", 1u << d.idx);
        for (const auto &w : had)
            if (!inJournals(w.first, w.second))
                fail("restore", w.first, "a restore that was killed took a file off the disk, and its bytes are in no version of the drive", 1u << d.idx);
        log(1u << d.idx, d.name + " is asked about its empty folder after a killed restore, and answers Delete All");
        ++nRestoreHold;
        personChoosesDeleteAllIfEmptied(d);
        restoreWatchEnd();  // the files the restore took are the person's own removals; the settle below must see them as that
        if (d.dev->held() || !lightConverge()) return true;  // a piece lost for good (or a hold that stays): nothing more can be compared
        for (auto &dp : devs) {
            if (!dp->dev) continue;
            History hd(*dp->dev);
            std::set<std::string> listed;
            DeletedCursor cur;
            for (;;) {
                auto page = hd.deleted("", cur, 500);
                if (!page.ok()) break;
                for (const DeletedFile &x : page.value.items) listed.insert(x.path);
                if (!page.value.more) break;
                cur = page.value.next;
            }
            for (const auto &w : had)
                if (!isLeft(*dp, w.first) && !listed.count(w.first))
                    fail("restore", w.first, dp->name + " does not list a file as deleted that a killed restore took out of an emptied folder", 1u << dp->idx);
        }
        return true;
    }
    uint64_t nRestoreHold = 0, nRestoreOnlineHeld = 0;
    void restoreStepWatched(Dev &d) {
        restoreWatch = &d;
        const uint64_t lostBefore = nConvergeLost;
        try {
            if (shadowPossible()) restoreStepShadow(d);
            else restoreStep(d);
        } catch (const Fail &f) {
            if (!restoreHoldRoute(d, f)) throw;
        }
        if (nConvergeLost != lostBefore) ++nRestoreLost;  // a current file needs a piece lost for good: the folders cannot be expected to agree, so no restore can be verified
        if (restoreWatch) restoreWatchEnd();
    }

    // ---- the ledger: what the user made that is not published yet
    void resolveAway(Dev &d) { resolvePlanned(d.plannedAway, goneSinceSettle, renamedSinceSettle, d.left); }
    void ledgerErase(Dev &d, const std::string &path) {
        d.plannedAway.push_back({path, false});  // a plan step took this path (and all under it) away; judged at this computer's next publish
        d.ledger.erase(path);
        for (auto it = d.ledger.begin(); it != d.ledger.end();) it = under(it->first, path) ? d.ledger.erase(it) : std::next(it);
    }
    void ledgerNote(Dev &d, const std::string &rel, const Bytes &bytes, bool exec) {
        FileFacts f = fileFacts(d.root / rel);
        d.ledger[rel] = {f.size, f.mtimeMs, exec, keyOfBytes(bytes), f.changeNs, f.inode};
    }
    // The tree at `from` moved to `to`: its ledger entries move with it.
    void ledgerMove(Dev &d, const std::string &from, const std::string &to) {
        d.plannedAway.push_back({from, true});  // a plan step renamed or moved this path (and all under it); judged at the next publish
        ledgerErase(d, to);
        std::map<std::string, Entry> moved;
        for (auto it = d.ledger.begin(); it != d.ledger.end();) {
            if (it->first == from) { moved[to] = it->second; it = d.ledger.erase(it); }
            else if (under(it->first, from)) { moved[to + it->first.substr(from.size())] = it->second; it = d.ledger.erase(it); }
            else ++it;
        }
        for (auto &kv : moved) d.ledger[kv.first] = kv.second;
    }
    void commitLedger(Dev &d) {
        // A left-out version is never saved: it stays in the ledger, and checkLedger holds the computer to leaving it alone.
        for (auto it = d.ledger.begin(); it != d.ledger.end();) {
            if (isLeft(d, it->first)) { ++it; continue; }
            published.insert({it->first, it->second.key});
            it = d.ledger.erase(it);
        }
    }
    // After a publish that said the folder is held: only the versions the journals now hold are saved. (A held publish uploads the
    // person's new files and new versions, but it may have left one out, and it never journals a Delete; what is not in a journal
    // is still only on the disk.)
    void commitLedgerSaved(Dev &d) {
        for (auto it = d.ledger.begin(); it != d.ledger.end();) {
            if (isLeft(d, it->first) || !inJournals(it->first, it->second.key)) { ++it; continue; }
            published.insert({it->first, it->second.key});
            it = d.ledger.erase(it);
        }
    }
    // Is this version in some journal batch in the bucket?
    bool inJournals(const std::string &path, const std::string &key) {
        Scope prof("inJournals");
        DriveState ds;
        readAll(ds);
        for (const HistoryEntry &h : ds.history(path))
            if (h.kind == Change::Put && keyOfRecipe(h.recipe) == key) return true;
        // A conflict copy the user only touched (a flag toggled back, a time set) is the version of
        // the path it is a copy of: its bytes are in some put of the journals, under another path.
        if (isCopyName(path)) {
            JournalReader reader(truth, cr());
            for (const DeviceId &id : reader.devices().value) {
                if (junkIds.count(id)) continue;
                for (const Batch &b : reader.readAfter(id, 0).value)
                    for (const Change &c : b.changes)
                        if (c.kind == Change::Put && keyOfRecipe(c.recipe) == key) return true;
            }
        }
        return false;
    }
    void readAll(DriveState &ds) {
        Scope prof("readAll");
        JournalReader reader(truth, cr());
        auto ds0 = reader.devices();
        if (!ds0.ok()) fail("journal", "", "cannot list journals: " + ds0.status.message);
        for (const DeviceId &id : ds0.value) {
            if (junkIds.count(id)) continue;  // made by the junk step: belongs to no computer
            auto got = reader.readAfter(id, 0);
            if (!got.ok()) fail("journal", "", "damaged journal: " + got.status.message);
            for (Batch &b : got.value) ds.addBatch(std::move(b));
        }
    }
    // After anything a pull may have touched: every version the user made
    // and nobody has published must still be on the disk as it was, unless
    // its bytes are safe in the bucket.
    // The id a computer works under now (it takes a new one if its own journal is found damaged).
    void syncId(Dev &d) {
        if (d.dev && d.dev->id() != DeviceId{}) {
            if (!(d.dev->id() == d.id) && d.id != DeviceId{}) d.priorIds.push_back(d.id);  // (its state is kept: what it saved under the old id it still holds)
            d.id = d.dev->id();
        }
    }
    void checkLedger(Dev &d, const char *when) {
        Scope prof("checkLedger");
        for (auto it = d.ledger.begin(); it != d.ledger.end();) {
            ++nLedgerChecked;
            FileFacts f = fileFacts(d.root / it->first);
            if (f.kind == FileFacts::Unknown) { ++it; continue; }  // never from the sim's own looks; kept for safety
            bool same = f.kind == FileFacts::File && f.size == it->second.size && f.mtimeMs == it->second.mtime &&
                        (!hasExecutableFlag() || f.executable == it->second.exec);  // (no flag: the disk says nothing of it)
            // A change that keeps size and time (the quiet-edit step) is a different version all the same.
            if (same && keyOfBytes(readFile(d.root / it->first)) != it->second.key) same = false;
            if (same) { ++it; continue; }
            if (isLeft(d, it->first))
                fail("leave-out", it->first, std::string(when) + ": " + d.name + " changed, moved, or removed a file that is on its Leave Out list", 1u << d.idx);
            if (!inJournals(it->first, it->second.key)) {
                // What each side saw, so that a failure on a system that cannot be run here says which part changed.
                std::string why = std::string(when) + ": " + d.name + " lost a version that was never published; noted: size " +
                                  std::to_string(it->second.size) + " mtime " + std::to_string(it->second.mtime) + " exec " +
                                  std::to_string(it->second.exec) + " changeNs " + std::to_string(it->second.changeNs) + " identity " +
                                  std::to_string(it->second.inode) + "; now: kind " + std::to_string(int(f.kind)) + " size " +
                                  std::to_string(f.size) + " mtime " + std::to_string(f.mtimeMs) + " exec " + std::to_string(f.executable) +
                                  " changeNs " + std::to_string(f.changeNs) + " identity " + std::to_string(f.inode);
                if (f.kind == FileFacts::File)
                    why += std::string("; content ") + (keyOfBytes(readFile(d.root / it->first)) == it->second.key ? "the same" : "different");
                if (d.dev) why += "; " + d.dev->explainFile(it->first);
                DriveState ds;
                readAll(ds);
                why += "; history:";
                for (const HistoryEntry &h : ds.history(it->first))
                    why += " " + std::string(h.kind == Change::Put ? "put" : "other") + "(" + toHex(h.version.device).substr(0, 6) + "#" +
                           std::to_string(h.version.sequence) + ")";
                fail("pull-keeps", it->first, why, 1u << d.idx);
            }
            ++nLedgerGone;
            it = d.ledger.erase(it);  // safe in the bucket; the path holds something newer now
        }
    }

    // ---- the user's work, in one computer's folder
    // Makes the folders above `rel`; a file in the way becomes a folder.
    bool ensureParents(Dev &d, const std::string &rel) {
        std::error_code ec;
        for (size_t at = rel.find('/'); at != std::string::npos; at = rel.find('/', at + 1)) {
            std::string dir = rel.substr(0, at);
            fs::path p = d.root / dir;
            FileFacts f = fileFacts(p);
            if (f.kind == FileFacts::File) {
                const auto was = filesAt(d, dir);
                fs::remove(p, ec);
                ledgerErase(d, dir);
                f = FileFacts();
                logUserDeleted(d, was, "a file made way for a folder");
            }
            if (f.kind == FileFacts::Missing) fs::create_directory(p, ec);
            else if (f.kind != FileFacts::Folder) return false;
        }
        return true;
    }
    // Clears the way at `rel` for a file: false if a folder with things in it is there.
    bool clearTarget(Dev &d, const std::string &rel) {
        std::error_code ec;
        FileFacts f = fileFacts(d.root / rel);
        if (f.kind == FileFacts::Folder) {
            if (!fs::is_empty(d.root / rel, ec)) return false;
            fs::remove(d.root / rel, ec);
        }
        return true;
    }
    // A person's own step that leaves the computer's folder with no file (the last file deleted, a folder tree removed) is a person
    // emptying it on purpose: the person answers the program's question with Delete All, through the engine entry the app uses.
    // Called after every person step, never after an injected fault: the simulator has no fault that makes a disk vanish.
    void personChoosesDeleteAllIfEmptied(Dev &d) {
        for (const auto &kv : scan(d.root))
            if (!kv.second.dir && !isTempName(kv.first)) return;  // a file is there: the folder is not empty
        if (!d.dev) {  // no program is running here: nothing is asked now (a device made now would drop the running one's unsaved state)
            d.emptiedWhileOff = true;  // the question comes when the program starts, and the person answers it then (syncClean)
            return;
        }
        uint64_t files = 0;
        if (d.dev->emptyNow(files)) {
            ++nHolds;
            ++nClicks;
            d.dev->recordDeleteAll(files);
            d.deleteAllPending = true;
        } else {
            d.emptiedWhileOff = true;  // a program that has not looked yet (it stopped, and opens on its next publish): answered then
        }
    }
    void stamp(const fs::path &p) { setModifiedTime(p, 1700000000000LL + int64_t(++stamps) * 1000 + 123); }
    bool writeUser(Dev &d, const std::string &rel, const Bytes &b, bool exec) {
        std::error_code ec;
        if (!ensureParents(d, rel) || !clearTarget(d, rel)) return false;
        {
            std::ofstream o(d.root / rel, std::ios::binary | std::ios::trunc);
            if (!b.empty()) o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
            if (!o) return false;
        }
        if (d.noExec) exec = false;
        setExecutable(d.root / rel, exec);
        stamp(d.root / rel);
        ledgerNote(d, rel, b, exec);
        logUserWrote(d, rel, keyOfBytes(b));
        if (opt.plant == "no-stale-put") plantOld[rel].push_back(b);
        return true;
    }

    std::string pathInPool() {
        if (opt.kindSwaps && chance(6)) return pick(folderNames);  // a name that is a folder elsewhere
        return join(pick(poolDirs), pick(leaves));
    }

    void userStep(Dev &d) {
        Scope prof("userStep");
        std::map<std::string, Facts> now = scan(d.root);
        std::vector<std::string> files, dirs, copies;
        for (const auto &kv : now) {
            if (isTempName(kv.first)) continue;
            if (kv.second.dir) dirs.push_back(kv.first);
            else {
                files.push_back(kv.first);
                if (isCopyName(kv.first)) copies.push_back(kv.first);
            }
        }
        std::error_code ec;
        uint64_t r = rnd(66);
        auto addFile = [&]() {
            std::string p = pathInPool();
            Bytes b = someContent();
            bool ex = chance(12);
            if (writeUser(d, p, b, ex)) logDev(d, "adds " + p + " (" + std::to_string(b.size()) + " bytes)");
            else logDev(d, "cannot add " + p);
        };
        if (r < 12) { addFile(); return; }
        if (r < 28) {  // change
            if (files.empty()) { addFile(); return; }
            const std::string &p = pick(files);
            Bytes b = chance(35) ? someContent() : changedFrom(readFile(d.root / p));
            bool ex = now[p].exec;
            if (writeUser(d, p, b, ex)) logDev(d, "changes " + p + " (" + std::to_string(b.size()) + " bytes)");
            return;
        }
        if (r < 35 || (r < 41 && !files.empty() && false)) {  // rename in the same folder
            if (files.empty()) { addFile(); return; }
            std::string from = pick(files), to = join(parentOf(from), pick(leaves));
            if (to == from) return;
            FileFacts t = fileFacts(d.root / to);
            if (t.kind == FileFacts::Folder) return;
            const auto was = filesAt(d, from);
            fs::rename(d.root / from, d.root / to, ec);
            if (!ec) { ledgerMove(d, from, to); logUserDeleted(d, was, "rename-away"); logUserMoved(d, was, from, to); logDev(d, "renames " + from + " to " + to); }
            return;
        }
        if (r < 41) {  // move to another folder
            if (files.empty()) { addFile(); return; }
            std::string from = pick(files), dir = pick(poolDirs), to = join(dir, chance(70) ? leafOf(from) : pick(leaves));
            if (to == from) return;
            if (!ensureParents(d, to)) return;
            FileFacts t = fileFacts(d.root / to);
            if (t.kind == FileFacts::Folder) return;
            const auto was = filesAt(d, from);
            // The last file of a folder moved into another folder under the same name: when the new folder is empty where the other computers look, the
            // engine's pairing reads it as that folder renamed (S5b), so it counts as a possible rename for the checks (what the drive holds under the new
            // folder when they look is not known here).
            const std::string fromDir = parentOf(from);
            bool lastFile = !fromDir.empty() && !dir.empty() && fromDir != dir && !under(dir, fromDir) && !under(fromDir, dir) && leafOf(to) == leafOf(from);
            if (lastFile) {
                const auto inFrom = scan(d.root / fromDir);
                lastFile = std::count_if(inFrom.begin(), inFrom.end(), [](const auto &kv) { return !kv.second.dir; }) == 1;
            }
            fs::rename(d.root / from, d.root / to, ec);
            if (!ec) {
                ledgerMove(d, from, to); logUserDeleted(d, was, "move-away"); logUserMoved(d, was, from, to); logDev(d, "moves " + from + " to " + to);
                if (lastFile) { renameLog.push_back({d.idx, fromDir, dir, true}); ++nRenameLogged; }
            }
            return;
        }
        if (r < 48) {  // delete
            if (files.empty()) return;
            const std::string &p = pick(files);
            const auto was = filesAt(d, p);
            fs::remove(d.root / p, ec);
            ledgerErase(d, p);
            logUserDeleted(d, was, "delete");
            logDev(d, "deletes " + p);
            return;
        }
        if (r < 51) {  // make a folder
            std::string p = chance(60) ? join(pick(poolDirs), nm("e" + std::to_string(rnd(4)))) : pick(folderNames);
            if (p.empty() || !ensureParents(d, p)) return;
            FileFacts f = fileFacts(d.root / p);
            if (f.kind == FileFacts::Missing) { fs::create_directory(d.root / p, ec); logDev(d, "makes folder " + p); }
            return;
        }
        if (r < 54) {  // remove a folder
            if (dirs.empty()) return;
            const std::string &p = pick(dirs);
            bool all = chance(35);
            if (all) {
                const auto was = filesAt(d, p);
                fs::remove_all(d.root / p, ec);
                ledgerErase(d, p);
                logUserDeleted(d, was, "folder-tree-removal");
            }
            else fs::remove(d.root / p, ec);  // only if empty
            logDev(d, std::string(all ? "removes folder tree " : "removes folder ") + p);
            return;
        }
        if (r < 57) {  // copy a file
            if (files.empty()) return;
            std::string from = pick(files), to = pathInPool();
            if (to == from || !ensureParents(d, to) || !clearTarget(d, to)) return;
            fs::copy_file(d.root / from, d.root / to, fs::copy_options::overwrite_existing, ec);
            if (ec) return;
            bool ex = now[from].exec;
            setExecutable(d.root / to, ex);
            stamp(d.root / to);
            ledgerNote(d, to, readFile(d.root / to), ex);
            logUserWrote(d, to, d.ledger[to].key);
            logDev(d, "copies " + from + " to " + to);
            return;
        }
        if (r < 59) {  // a folder becomes a file, or a file becomes a folder
            if (!opt.kindSwaps) return;
            std::string name = pick(folderNames);
            FileFacts f = fileFacts(d.root / name);
            if (f.kind == FileFacts::Folder) {
                const auto was = filesAt(d, name);
                fs::remove_all(d.root / name, ec);
                ledgerErase(d, name);
                logUserDeleted(d, was, "folder replaced by a file");
                Bytes b = someContent();
                if (writeUser(d, name, b, false)) logDev(d, "replaces folder " + name + " by a file");
            } else if (f.kind == FileFacts::File) {
                const auto was = filesAt(d, name);
                fs::remove(d.root / name, ec);
                ledgerErase(d, name);
                logUserDeleted(d, was, "file replaced by a folder");
                fs::create_directories(d.root / name, ec);
                for (uint64_t k = 1 + rnd(3); k > 0; --k) writeUser(d, join(name, pick(leaves)), someContent(), false);
                logDev(d, "replaces file " + name + " by a folder");
            }
            return;
        }
        if (r < 60) {  // rename a whole folder
            if (dirs.empty()) return;
            std::string from = pick(dirs), to = join(parentOf(from), chance(50) ? nm("m" + std::to_string(rnd(3))) : leafOf(pick(folderNames)));
            if (to == from || under(to, from) || fileFacts(d.root / to).kind != FileFacts::Missing) return;
            const auto was = filesAt(d, from);
            fs::rename(d.root / from, d.root / to, ec);
            if (!ec) { ledgerMove(d, from, to); logUserDeleted(d, was, "folder-rename-away"); logUserMoved(d, was, from, to); logDev(d, "renames folder " + from + " to " + to); if (!was.empty()) { renameLog.push_back({d.idx, from, to}); ++nRenameLogged; } }
            return;
        }
        if (r < 61) {  // flip the executable flag
            if (files.empty() || d.noExec) return;
            const std::string &p = pick(files);
            bool ex = !now[p].exec;
            setExecutable(d.root / p, ex);
            FileFacts f = fileFacts(d.root / p);
            if (f.executable == ex) {
                auto it = d.ledger.find(p);
                if (it != d.ledger.end()) it->second.exec = ex;
                else d.ledger[p] = {f.size, f.mtimeMs, ex, keyOfBytes(readFile(d.root / p))};
                logUserWrote(d, p, d.ledger[p].key);
                logDev(d, std::string("sets the executable flag of ") + p + (ex ? " on" : " off"));
            }
            return;
        }
        // touching a conflict copy
        if (copies.empty()) { addFile(); return; }
        const std::string &p = pick(copies);
        uint64_t k = rnd(3);
        if (k == 0) {
            Bytes b = changedFrom(readFile(d.root / p));
            if (writeUser(d, p, b, now[p].exec)) logDev(d, "edits conflict copy " + p);
        } else if (k == 1) {
            const auto was = filesAt(d, p);
            fs::remove(d.root / p, ec);
            ledgerErase(d, p);
            logUserDeleted(d, was, "delete");
            logDev(d, "deletes conflict copy " + p);
        } else {
            std::string to = join(parentOf(p), pick(leaves));
            if (to == p || fileFacts(d.root / to).kind == FileFacts::Folder) return;
            const auto was = filesAt(d, p);
            fs::rename(d.root / p, d.root / to, ec);
            if (!ec) { ledgerMove(d, p, to); logUserDeleted(d, was, "rename-away"); logUserMoved(d, was, p, to); logDev(d, "renames conflict copy " + p + " to " + to); }
        }
    }

    // What a computer that started again (from a power cut, or with its cache damaged) believes the drive holds must be
    // exactly what the batches it says it has read hold, as the bucket has them: nothing in its local cache may alter a batch.
    void checkKnownState(Dev &d) {
        d.checkKnown = false;
        JournalReader reader(truth, cr());
        auto all = reader.devices();
        DriveState expected;
        for (const DeviceId &other : all.value) {
            uint64_t seq;
            if (!d.dev->knownSequence(other, seq) || seq == 0) continue;
            auto got = reader.readAfter(other, 0, size_t(seq));
            if (got.value.size() < seq) return;  // a batch of the bucket has since rotted: its cached copy is the better one
            for (Batch &b : got.value) expected.addBatch(std::move(b));
        }
        if (!(expected.state() == d.dev->knownDriveState()))
            fail("cache-state", "", d.name + " holds a different state of the drive than the batches it has read", 1u << d.idx);
    }

    // ---- the network side of a computer
    struct Fault { enum Kind { None, Connection, Power, Disk } kind = None; };

    void powerLost(Dev &d) {
        d.dev.reset();
        d.checkKnown = true;
        d.down = true;
        d.downLeft = 1 + int(rnd(6));
        ++nPowerFired;
        logDev(d, "loses power");
    }
    void disarm(Dev &d) {
        d.store->disarm();
        d.cutHook.clear();
        d.cutCount = 0;
        d.diskFail = false;
        d.listBreakArmed = false;
    }
    bool faultFired(Dev &d) { return d.store->failed || d.store->cut || d.hookFired; }

    std::vector<std::string> hydrateAsk;  // the paths of the hydrate step now running (net kind 'h')
    std::vector<OnlineDelete> deleteAsk;  // the files of the delete-online step now running (net kind 'x')
    DeleteOnlineSummary deletedOnline;    // what it said
    std::string moveFrom, moveTo;         // the folder the move-online step now running renames (net kind 'm')
    std::vector<OnlineDelete> moveAsk;    // what the person was shown under it
    MoveOnlineResult movedOnline;         // what it said
    PullSummary hydrated;                 // what its hydrate said
    // One network step of one computer: 's' sync, 'p' publish, 'g' pull, 'h' hydrate (the paths in hydrateAsk).
    // `fault` plans one fault into it.
    void net(Dev &d, char kind, Fault::Kind fault) {
        Scope prof("net");
        if (d.down || d.offline) { logDev(d, "is not running or offline: no network step"); return; }
        if (!d.dev) makeDevice(d);
        d.hookFired = false;
        d.brokeRel.clear();
        d.brokeK = -1;
        d.store->arm(0, false, 0);
        for (auto it = d.refused.begin(); it != d.refused.end();) it = --it->second <= 0 ? d.refused.erase(it) : std::next(it);
        std::string what = kind == 's' ? "syncs" : kind == 'p' ? "publishes" : kind == 'r' ? "pulls, then publishes" : kind == 'h' ? "hydrates " + std::to_string(hydrateAsk.size()) + " file(s)" : kind == 'x' ? "removes " + std::to_string(deleteAsk.size()) + " online-only file(s) from the drive" : kind == 'm' ? "renames the online-only folder " + moveFrom + " to " + moveTo + " on the drive" : "pulls";
        if (fault == Fault::Connection) {
            ++nConn;
            int k = 1 + int(rnd(1 + rnd(40)));
            bool carried = chance(40);
            d.store->arm(k, carried, 0);
            what += " (connection lost at request " + std::to_string(k) + (carried ? ", after it was carried out" : "") + ")";
        } else if (fault == Fault::Power) {
            ++nPower;
            if (chance(65)) {
                d.cutHook = kHooks[rnd(7)];
                d.cutCount = 1 + int(rnd(d.cutHook == "afterStore" ? 12 : 4));
                what += " (power lost at the hook " + d.cutHook + " number " + std::to_string(d.cutCount) + ")";
            } else {
                int k = 1 + int(rnd(1 + rnd(60)));
                d.store->arm(0, false, k);
                what += " (power lost after request " + std::to_string(k) + ")";
            }
        } else if (fault == Fault::Disk) {
            d.diskFail = true;
            what += " (the disk refuses a durable step)";
        }
        if (d.cutHook.empty() && d.onCapable && d.folderChoice && d.policySet && !d.policyRotted && step % 3 == 0 && !renameLog.empty() && renameLog.back().dev != d.idx) {
            d.cutHook = "afterRulePair";  // (no random number: a power cut after a followed rename's policy write, if this step follows one)
            d.cutCount = 1;
        }
        logDev(d, what);
        bool lost = false;
        std::string failure;
        struct InDevice {  // the faults of the system apply only to the program's own looks
            Sim &s;
            NoFlag flag;
            InDevice(Sim &sim, Dev &dev) : s(sim), flag(dev) { s.inDevice = true; s.current = &dev; }
            ~InDevice() { s.inDevice = false; s.current = nullptr; }
        };
        // A step with no fault of any kind: what the roster promises is only checked after such steps.
        const bool clean = fault == Fault::None && d.refused.empty() && !d.listBreakArmed && !d.diskFail;
        auto doPublish = [&]() {
            uint64_t seqBefore = 0;
            const DeviceId idBefore = d.id;  // the id the computer had when this step began (a computer takes a new one if its own journal is damaged)
            {
                JournalReader reader(truth, cr());
                auto top = reader.highestSequence(idBefore);
                if (top.ok()) seqBefore = top.value;
            }
            Policy predicted = d.policy;
            bool predict = false;
            if (clean && d.onCapable && d.folderChoice && d.policySet && !d.policyRotted && !d.dev->held() && fileFacts(d.state / "unsure").kind != FileFacts::File) {
                OutOfDevice out(*this);
                predicted = modelOwnRename(d, driveAtWalk(d), d.policy);
                predict = !samePolicy(predicted, d.policy);
                if (predict) ++nOwnPredicted;
            }
            InDevice scope(*this, d);
            resolveAway(d);
            auto p = d.dev->publish();
            if (p.ok() && predict && !p.value.held && !d.dev->held() && !d.store->failed && !d.store->cut && !d.hookFired && !samePolicy(predicted, d.policy)) {
                OutOfDevice out(*this);
                ownBad.push_back(d.name + " renamed a folder and the policy it wrote for it is not what the model gives (the model expected a rule written for the rename, and none was)" + (ownDbg() ? " at step " + std::to_string(step) : std::string()));
            }
            if (p.ok()) {
                // A computer whose own journal was damaged takes a new id: its new journal starts at 1.
                syncId(d);
                checkDeletes(d, d.id == idBefore ? seqBefore : 0, d.id);
                if (p.value.held) {  // the folder is held: not everything was saved because the publish said ok
                    ++nHeldPublishes;
                    commitLedgerSaved(d);
                    if (p.value.skipped != 0) ++nSkipped;
                } else if (p.value.skipped == 0) commitLedger(d);
                else ++nSkipped;
                if (!p.value.held && !p.value.paused && !d.store->failed && !d.store->cut && !d.hookFired) dropAway(d);
                if (clean && !d.store->failed && !d.store->cut && p.value.batchesWritten > 0) noteOwed(d);
                nKeeps += p.value.keepsJournaled;
            } else failure = "publish: " + p.status.message;
        };
        auto doPull = [&]() {
            Result<PullSummary> g;
            bool pollFailed = false, pull = true;
            {
                InDevice scope(*this, d);
                if (kind != 'h' && usePoll && rnd(2) == 0) {
                    const bool find = rnd(3) == 0;
                    auto p = d.dev->poll(find);
                    ++nPoll;
                    if (!p.ok()) { pollFailed = true; g.status = p.status; }
                    else {
                        if (!p.value.somethingNew) pull = false;
                        else ++nPollNew;
                        // A poll must have read every batch that is there for the computers it knows: afterward no one of
                        // them has a batch past the last one it read. (A damaged batch, or a computer the poll did not
                        // look for, is not a miss.)
                        if (!find && clean && !d.store->failed && !d.store->cut && p.value.damagedJournalKeys.empty()) checkOwed(d);
                        if (p.value.damagedJournalKeys.empty()) {
                            JournalReader reader(truth, cr());
                            auto all = reader.devices();
                            for (const DeviceId &other : all.value) {
                                uint64_t seq;
                                if (other == d.dev->id() || !d.dev->knownSequence(other, seq)) continue;
                                if (!reader.readAfter(other, seq, 1).value.empty())
                                    fail("poll-missed", "", d.name + " polled, but " + toHex(other).substr(0, 8) + " has a batch after " + std::to_string(seq) + " that it did not read", 1u << d.idx);
                            }
                        }
                    }
                }
                if (!pollFailed && pull) g = kind == 'h' ? d.dev->hydrate(hydrateAsk) : d.dev->pull();
            }
            if (kind == 'h' && g.ok()) hydrated = g.value;
            syncId(d);
            if (g.ok() && d.checkKnown && d.dev) checkKnownState(d);
            if (g.ok()) {
                nWaits += g.value.waiting;
                nR3d += g.value.foldersKept;
                if (g.value.failed && !rotEver) fail("pull", "", d.name + ": a pull could not rebuild " + std::to_string(g.value.failed) + " file(s)", 1u << d.idx);
            } else failure = "pull: " + g.status.message;
            checkLedger(d, "right after a pull");
        };
        auto doDeleteOnline = [&]() {
            Result<DeleteOnlineSummary> g;
            {
                InDevice scope(*this, d);
                g = d.dev->deleteOnline(deleteAsk);
            }
            deletedOnline = g.value;
            syncId(d);
            if (!g.ok()) failure = "delete-online: " + g.status.message;
        };
        auto doMoveOnline = [&]() {
            Result<MoveOnlineResult> g;
            {
                InDevice scope(*this, d);
                g = d.dev->moveOnline(moveFrom, moveTo, moveAsk);
            }
            movedOnline = g.value;
            syncId(d);
            if (!g.ok()) failure = "move-online: " + g.status.message;
        };
        try {
            if (kind == 'x') doDeleteOnline();
            else if (kind == 'm') doMoveOnline();
            else if (kind == 's') { doPublish(); if (failure.empty()) doPull(); }
            else if (kind == 'r') { doPull(); if (failure.empty()) doPublish(); }
            else if (kind == 'p') doPublish();
            else doPull();  // ('g', and 'h': the pull of a hydrate)
        } catch (const PowerCut &) {
            lost = true;
        }
        const bool fired = faultFired(d);
        if (fired && fault == Fault::Connection) ++nConnFired;
        if (!lost && !failure.empty() && !fired)
            fail("unexpected-failure", "", d.name + " " + failure, 1u << d.idx);
        if (!lost && !failure.empty()) logDev(d, "stopped: " + failure);
        const bool cut = lost || d.hookFired || d.store->cut;
        if (!lost && failure.empty() && d.dev) countNamesWithNoJournal(d);
        disarm(d);
        if (cut && fault == Fault::Power) powerLost(d);
        else if (cut) powerLost(d);
        checkLedger(d, "after a network step");
        if (d.onCapable) watchPin(d);
        if (d.onCapable && !d.down) noteEntries(d);
    }

    // A delete this computer's publish has just journaled for a file must be for a file that is gone.
    // A listing that broke off, or a path the system would not describe, must never read as a delete.
    void checkDeletes(Dev &d, uint64_t after, const DeviceId &id) {
        JournalReader reader(truth, cr());
        auto got = reader.readAfter(id, after);
        for (const Batch &b : got.value)
            for (const Change &c : b.changes)
                if (c.kind == Change::Delete && !c.base.none() && fileFacts(d.root / c.path).kind == FileFacts::File)
                    fail("false-delete", c.path, d.name + " journaled a delete of a file that is still on its disk", 1u << d.idx);
    }

    // ---- the faults of the review: one step each
    // The system will not say what one path is, for a few network steps of one computer.
    void unknownStep(Dev &d) {
        std::vector<std::string> names;
        for (const auto &kv : scan(d.root))
            if (!isTempName(kv.first)) names.push_back(kv.first);
        if (names.empty()) return;
        const std::string p = pick(names);
        d.refused[p] = 2 + int(rnd(5));
        ++nUnknown;
        logDev(d, "the system will not show " + p);
        net(d, "sprg"[rnd(4)], Fault::None);
    }
    // The next folder listing of this computer breaks off before a name.
    void listingStep(Dev &d) {
        d.listBreakArmed = true;
        d.listBreakK = int(rnd(4));
        ++nListing;
        logDev(d, "a folder listing will break off before name " + std::to_string(d.listBreakK));
        net(d, "sp"[rnd(2)], Fault::None);
        d.listBreakArmed = false;
    }
    // A computer's Leave Out list changes (a name goes on it, or comes off it) while its program runs, and it syncs once. Nothing it
    // holds may be deleted or changed because of the new list. So: the computer is settled first (a sync with nothing to blame),
    // every file the new list matches goes into the ledger (so that any later change, replacement, move, or removal of it by a sync
    // is caught, also a file that was synced long ago), and what the computer itself journals from then on must hold no delete, no
    // change at a path the new list leaves out, and only Puts or Folder changes at the names that came off the list. nR3b..nR3e count the cases that were really there (a step each; nR3d
    // is counted by the pulls that keep a folder).
    void leaveOutStep(Dev &d) {
        const std::vector<std::string> now = someList();
        const LeaveOutList before = d.left;
        const bool checked = d.refused.empty() && !d.listBreakArmed && !d.diskFail && !d.offline && !d.down;
        std::map<std::string, std::string> driveBefore;   // path -> key of the drive's version
        DeviceId idBefore{};
        uint64_t seqBefore = 0;   // this computer's own journal position right after its settling sync
        if (checked) {
            // The settling sync walks again while its publish says work was held back (a guard hit: nothing was journaled), at most 4
            // passes, as the runner would; otherwise work left from before the list changed is journaled after it and judged here.
            for (int pass = 0; pass < 4; ++pass) {
                syncClean(d);
                if (d.down || !lastGuardHit) break;
            }
            DriveState ds;
            readAll(ds);
            for (const auto &kv : ds.state().files) driveBefore[kv.first] = keyOfRecipe(kv.second.recipe());
            idBefore = d.id;
            JournalReader reader(truth, cr());
            auto top = reader.highestSequence(idBefore);
            if (top.ok()) seqBefore = top.value;
        }
        d.left = LeaveOutList(now);
        d.opts.leaveOut = d.left.patterns();
        if (d.dev) d.dev->setLeaveOut(d.left.patterns());
        ++nLeaveOut;
        logDev(d, d.left.empty() ? std::string("leaves nothing out") : "leaves out " + [&] { std::string t; for (const std::string &x : d.left.patterns()) t += (t.empty() ? "" : " ") + x; return t; }());
        bool b = false, c = false, e = false;
        std::set<std::string> onDisk;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(d.root, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string rel = fs::relative(it->path(), d.root).generic_u8string();
            if (isTempName(rel) || fileFacts(it->path()).kind != FileFacts::File) continue;
            onDisk.insert(rel);
            const bool nowLeft = isLeft(d, rel), wasLeft = !before.empty() && before.matchesPath(rel);
            if (nowLeft) {
                const FileFacts f = fileFacts(it->path());
                ledgerNote(d, rel, readFile(it->path()), f.executable);   // from now on a sync that touches it is caught
                if (!wasLeft && driveBefore.count(rel)) b = true;
            } else if (wasLeft) e = true;
        }
        for (const auto &kv : driveBefore)
            if (isLeft(d, kv.first)) {
                const auto f = fileFacts(d.root / kv.first);
                if (f.kind != FileFacts::File || keyOfBytes(readFile(d.root / kv.first)) != kv.second) c = true;
            }
        nR3b += b;
        nR3c += c;
        nR3e += e;
        if (checked) {
            syncClean(d);
            // Only what this computer itself journaled from its settling sync to here is judged (other computers write nothing in this
            // step, and are judged by the ordinary checks): (1) no Delete at any path, (2) no change at a path the new list leaves out,
            // (3) a change at a name that just came off the list is a Put or a Folder change (the folder exists). A newer version of some other path in the same sync is that
            // path's ordinary pending work, and is none of this check's business.
            JournalReader reader(truth, cr());
            std::vector<std::pair<DeviceId, uint64_t>> mine = {{idBefore, seqBefore}};
            if (!(d.id == idBefore)) mine.push_back({d.id, 0});   // a computer whose own journal was damaged takes a new id
            for (const auto &from : mine)
                for (const Batch &bt : reader.readAfter(from.first, from.second).value)
                    for (const Change &c : bt.changes) {
                        const std::string at = d.name + "'s Leave Out list changed, and its own sync journaled a change (batch " + std::to_string(bt.sequence) + " of " + d.name + ") ";
                        if (c.kind == Change::Delete)
                            fail("leave-out", c.path, "[1] " + at + "that is a Delete", 1u << d.idx);
                        if (isLeft(d, c.path))
                            fail("leave-out", c.path, "[2] " + at + "at a path the new list leaves out", 1u << d.idx);
                        if (!before.empty() && before.matchesPath(c.path) && c.kind != Change::Put && c.kind != Change::Folder)
                            fail("leave-out", c.path, "[3] " + at + "at a name that just came off the list that is not a Put or Folder (kind " + std::to_string(int(c.kind)) + ")", 1u << d.idx);
                    }
        }
        net(d, "sprg"[rnd(4)], Fault::None);
    }
    // ---- restores (engine/history.h): one version, a deleted file, a copy under another name, and the drive as of a
    // moment. The drive is made quiet first (as at a check), so the only thing that happens to the path is the
    // restore. Half the time the restore is stopped at a chosen point (as if the program were killed) or its
    // connection is lost, the program starts again on the same folders, and the restore is tried again. After
    // a full sync every computer must hold exactly the restored bytes, no version that existed before may be
    // missing, and the bytes of an unpublished edit that was in the way must still be in the folders.
    using VersionKeys = std::set<std::pair<std::string, std::string>>;
    VersionKeys versionKeys() {
        DriveState ds;
        readAll(ds);
        VersionKeys out;
        ds.forEachPathTail([&](const PathTail &t) {
            for (const VersionRef &v : ds.versionRefs(*t.path))
                if (v.kind == Change::Put) out.insert({*t.path, keyOfRecipe(v.change().recipe)});
        });
        return out;
    }
    void restoreStep(Dev &d) {
        NoFlag flag(d);
        Scope prof("restoreStep");
        if (skipped("restore")) return;
        ++nRestore;
        healFlips();  // a bit flipped in a journal batch stays in the bucket until a check: verify() would rightly see a checkpoint ahead of the journals
        if (!converge()) return;
        if (!d.dev) makeDevice(d);
        const VersionKeys before = versionKeys();
        DriveState ds;
        readAll(ds);
        {
            // The computer must know what the journals say before it is asked to look back.
            if (!d.dev->open().ok()) return;
            State truthState = ds.state();
            if (!(d.dev->knownDriveState() == truthState)) return;  // this computer is not (yet) seeing every journal: it cannot be asked to look back
        }
        std::vector<std::string> paths;
        ds.forEachPathTail([&](const PathTail &t) { if (t.hasPut) paths.push_back(*t.path); });
        if (paths.empty()) return;
        std::sort(paths.begin(), paths.end());
        History h(*d.dev);
        HistoryOptions ho;
        ho.retentionMs = 0;
        h.setOptions(ho);
        const uint64_t kind = rnd(4);
        const int interrupt = chance(55) ? int(1 + rnd(3)) : 0;  // 1 killed at a point, 2 connection lost, 3 cancelled after a file
        // A restore of the drive to a moment takes out, about half the time, the files that did not exist then (engine/history.h).
        const bool removeNewer = kind == 2 && chance(50);
        static const char *const kPoints[7] = {"fetched", "staged", "aside", "kept", "placed", "removing", "removed"};
        const std::string point = kPoints[rnd(removeNewer ? 7 : 5)];
        std::string target0 = pick(paths);
        if (kind == 1) {
            auto page = h.deleted("", DeletedCursor(), 40);
            if (!page.ok() || page.value.items.empty()) return;
            target0 = pick(page.value.items).path;
        }
        std::vector<VersionRef> refs = ds.versionRefs(target0);
        std::vector<VersionRef> puts;
        for (const VersionRef &v : refs) if (v.kind == Change::Put) puts.push_back(v);
        if (puts.empty()) return;
        // A deleted file comes back as its last version; any version otherwise.
        const VersionRef ver = kind == 1 ? puts.back() : pick(puts);
        std::string saveAs;
        std::map<std::string, std::string> expect;   // path -> key every computer must hold afterward
        std::string keptBytesKey, kept;
        std::string plan;
        int64_t moment = 0;
        std::set<std::string> newerBefore;
        std::map<std::string, std::string> newerSafe;     // removeNewer: path -> key of its bytes, for each newer file whose bytes are in the drive
        std::map<std::string, std::string> headAtPlan;
        std::set<std::string> editedKeys;                 // removeNewer: keys of those edits
        std::map<std::string, std::string> newerUnsafe;   // removeNewer: path -> key of the unpublished bytes the person put there since
        if (kind == 3) {
            saveAs = join(parentOf(target0), "Copy of " + leafOf(target0));
        }
        if (kind != 2 && (isLeft(d, target0) || (!saveAs.empty() && isLeft(d, saveAs)))) {
            // A name on this computer's list is refused, whatever else is asked: nothing is put on the disk, and nothing changes.
            const std::string at = saveAs.empty() ? target0 : saveAs;
            const FileFacts f0 = fileFacts(d.root / at);
            const Bytes b0 = f0.kind == FileFacts::File ? readFile(d.root / at) : Bytes();
            RestoreOutcome refused;
            if (kind == 0 || kind == 3) refused = h.restoreVersion(target0, ver.version, saveAs);
            else refused = h.restoreDeleted(target0, std::string());
            if (refused.result != RestoreResult::LeftOut)
                fail("restore", at, d.name + " restored a name that is on its Leave Out list (result " + std::to_string(int(refused.result)) + ")", 1u << d.idx);
            const FileFacts f1 = fileFacts(d.root / at);
            if (f1.kind != f0.kind || (f0.kind == FileFacts::File && (f1.size != f0.size || readFile(d.root / at) != b0)))
                fail("restore", at, d.name + " changed a file on its Leave Out list while refusing to restore it", 1u << d.idx);
            ++nLeaveOutRefused;
            return;
        }
        std::map<std::string, Bytes> beforeDisk;  // d's own files before, to see "whole, old or new" afterward
        for (const auto &kv : scan(d.root))
            if (!kv.second.dir && !isTempName(kv.first)) beforeDisk[kv.first] = readFile(d.root / kv.first);
        // An unpublished edit of the very file, now and then.
        const bool editFirst = kind != 2 && chance(30) && fileFacts(d.root / (saveAs.empty() ? target0 : saveAs)).kind == FileFacts::File;
        Bytes mine;
        if (editFirst) {
            mine = someContent();
            const std::string at = saveAs.empty() ? target0 : saveAs;
            if (!writeUser(d, at, mine, false)) return;
            keptBytesKey = keyOfBytes(mine);
        }
        const std::string wrote = saveAs.empty() ? target0 : saveAs;
        // The call.
        RestoreOutcome outcome;
        FolderRestore many;
        bool killed = false;
        int filesDone = 0;
        if (kind == 2) {
            // The plan first, as a person would see it; the files that are newer must stay.
            moment = kClockBase + int64_t(rnd(uint64_t(step) + 1)) * 1000;
            auto plan2 = h.diffAsOf(moment, "", true, [&](const DiffItem &i) { if (i.kind == DiffItem::Newer) newerBefore.insert(i.path); return true; });
            if (!plan2.ok()) fail("restore", "", "the plan could not be made: " + plan2.status.message);
            if (removeNewer) {
                std::set<std::string> pendingElsewhere;
                // A path whose versions are in a conflict has a head and a loser kept as a copy: taking the head out lets the loser be the file.
                std::set<std::string> conflicted;
                for (const auto &kv : ds.state().files)
                    if (!kv.second.conflictOf.empty()) conflicted.insert(kv.second.conflictOf);
                for (auto &dp : devs)
                    if (dp.get() != &d)
                        for (const auto &kv : dp->ledger) pendingElsewhere.insert(kv.first);
                // Now and then the person has changed one newer file since the last sync (its bytes are in no version).
                std::vector<std::string> cands;
                for (const std::string &n : newerBefore)
                    if (fileFacts(d.root / n).kind == FileFacts::File && !isTempName(n) && !isCopyName(n)) cands.push_back(n);
                for (int i = 0; i < 2 && !cands.empty() && chance(40); ++i) {
                    const size_t at = size_t(rnd(cands.size()));
                    const std::string n = cands[at];
                    cands.erase(cands.begin() + long(at));
                    const Bytes edit = someContent();
                    if (writeUser(d, n, edit, false)) { newerUnsafe[n] = keyOfBytes(edit); editedKeys.insert(newerUnsafe[n]); }
                }
                // Safe when the bytes on this computer (an edit too: it may happen to equal an old version) are bytes some version of the path already has.
                for (const std::string &n : newerBefore) {
                    if (isTempName(n) || isCopyName(n)) continue;
                    newerUnsafe.erase(n);
                    if (conflicted.count(n)) continue;
                    if (pendingElsewhere.count(n)) continue;   // another computer holds an unpublished change there: it may bring the file back
                    bool plain = true;
                    for (size_t at = n.find('/'); at != std::string::npos; at = n.find('/', at + 1))
                        if (fileFacts(d.root / n.substr(0, at)).kind != FileFacts::Folder) plain = false;
                    if (!plain || fileFacts(d.root / n).kind != FileFacts::File) continue;
                    const std::string key = keyOfBytes(readFile(d.root / n));
                    bool inHistory = false;
                    for (const VersionRef &v : ds.versionRefs(n))
                        if (v.kind == Change::Put && keyOfRecipe(v.change().recipe) == key) inHistory = true;
                    { const State st = ds.state(); auto h = st.files.find(n); headAtPlan[n] = h == st.files.end() ? std::string("none") : keyOfRecipe(h->second.recipe()); }
                    if (inHistory) newerSafe[n] = key;
                    else newerUnsafe[n] = key;
                }
            }
        }
        const int64_t keep = moment;
        if (removeNewer) restoredSinceSettle.push_back(moment);
        auto first = [&]() {
            const bool interrupted = interrupt != 0;
            RestoreControl rc;
            rc.onFile = [&](const RestoreOutcome &) { ++filesDone; };
            if (interrupted && interrupt == 3) rc.cancelled = [&]() { return filesDone >= 1; };
            if (interrupted && interrupt == 1) h.killAt = [&](const std::string &where, const std::string &) { return where == point; };
            if (interrupted && interrupt == 2) d.store->arm(1 + int(rnd(6)), chance(40), 0);
            if (kind == 0 || kind == 3) outcome = h.restoreVersion(target0, ver.version, saveAs, rc);
            else if (kind == 1) outcome = h.restoreDeleted(target0, std::string(), rc);
            else {
                ApplyOptions ao;
                ao.removeNewer = removeNewer;
                many = h.applyAsOf(keep, "", ao, rc);
            }
            d.store->disarm();
            h.killAt = nullptr;
            killed = outcome.result == RestoreResult::Killed;
        };
        logDev(d, std::string("restores ") + (kind == 0 ? "a version of " : kind == 1 ? "the deleted " : kind == 3 ? "a copy of a version of " : "the drive to a moment, ") + target0 +
                       (interrupt ? " (interrupted, kind " + std::to_string(interrupt) + (interrupt == 1 ? " at " + point : std::string()) + ")" : "") + (removeNewer ? ", newer files move" : ""));
        ++nRestoreReached;
        first();
        const bool stopped = killed || (kind == 2 ? many.cancelled || !many.status.ok() : outcome.result == RestoreResult::Failed || outcome.result == RestoreResult::Cancelled);
        if (killed) ++nRestoreKilled;
        if (stopped) ++nRestoreStopped;
        if (stopped) {
            // The program starts again on the same folders; whatever is on the disk is whole.
            d.dev.reset();
            makeDevice(d);
            d.checkKnown = true;
            d.dev->open();
            // The name of a file that was there is never empty, at whatever point the program stopped.
            if (editFirst && fileFacts(d.root / wrote).kind != FileFacts::File)
                fail("restore", wrote, "the name of an existing file was empty after a stopped restore (point " + point + ", interrupt " + std::to_string(interrupt) + ")");
            std::set<std::string> okKeys;
            for (const auto &kv : beforeDisk) okKeys.insert(keyOfBytes(kv.second));
            if (editFirst) okKeys.insert(keyOfBytes(mine));  // the unpublished bytes: in place, or moved to the name that keeps them
            okKeys.insert(keyOfRecipe(ver.change().recipe));
            for (const std::string &k : editedKeys) okKeys.insert(k);   // the person's edit of a newer file, made after the plan
            if (kind == 2) {
                const State then = ds.stateAsOf(moment);
                for (const auto &kv : then.files) okKeys.insert(keyOfRecipe(kv.second.recipe()));
            }
            for (const auto &kv : scan(d.root)) {
                if (kv.second.dir) continue;
                if (isTempName(kv.first)) fail("restore", kv.first, "a temporary file is left after a stopped restore, and the program started again");
                if (!okKeys.count(keyOfBytes(readFile(d.root / kv.first))) && !(kv.first == wrote && beforeDisk.count(kv.first)))
                    fail("restore", kv.first, "a file is neither an old version nor a restored one after a stopped restore");
            }
            History again(*d.dev);
            again.setOptions(ho);
            RestoreControl rc;
            if (kind == 0 || kind == 3) outcome = again.restoreVersion(target0, ver.version, saveAs, rc);
            else if (kind == 1) outcome = again.restoreDeleted(target0, std::string(), rc);
            else {
                ApplyOptions ao;
                ao.removeNewer = removeNewer;
                many = again.applyAsOf(keep, "", ao, rc);
            }
        }
        ++nRestoreFinished;
        if (kind == 2 && !many.status.ok()) fail("restore", "", "applying the plan failed: " + many.status.message);
        if (kind == 2 && many.leftOut != 0 && d.left.empty()) fail("restore", "", d.name + " counted left-out files with an empty Leave Out list", 1u << d.idx);
        const bool placedOne = kind != 2 && (outcome.result == RestoreResult::Restored || outcome.result == RestoreResult::AlreadyThere);
        if (editFirst) {
            // However often it was stopped and tried again, the unpublished bytes were kept once, never twice.
            int copies = 0;
            for (const auto &kv : scan(d.root))
                if (!kv.second.dir && kv.first != wrote && !beforeDisk.count(kv.first) && !isTempName(kv.first) && keyOfBytes(readFile(d.root / kv.first)) == keptBytesKey &&
                    (kv.first.find(" (changed on ") != std::string::npos || kv.first.find(" (kept copy ") != std::string::npos))
                    ++copies;
            if (copies > 1) fail("restore", wrote, "the unpublished bytes were kept " + std::to_string(copies) + " times (point " + point + ", interrupt " + std::to_string(interrupt) + ")");
        }
        if (kind != 2 && !placedOne && outcome.result != RestoreResult::MissingPiece && outcome.result != RestoreResult::InTheWay &&
            outcome.result != RestoreResult::NameNotAllowed && outcome.result != RestoreResult::OutsideFolder)
            fail("restore", target0, "a restore that nothing stopped did not finish: result " + std::to_string(int(outcome.result)) + " " + outcome.detail);
        if (kind != 2 && outcome.result == RestoreResult::MissingPiece && !rotEver && !lostBy(ver))
            fail("restore", target0, "a version said a piece is missing, and no step lost one: " + outcome.detail);
        if (placedOne) {
            expect[wrote] = keyOfRecipe(ver.change().recipe);
            if (!outcome.keptAs.empty()) {
                kept = outcome.keptAs;
                if (!editFirst) fail("restore", wrote, "bytes were kept as a copy, but nothing unpublished was there");
                ledgerMove(d, wrote, kept);
            } else if (editFirst && keyOfBytes(mine) != expect[wrote]) {
                // A stopped restore may already have moved the edit to its kept name: the second call finds the file placed
                // and says nothing of it. The bytes must then be on the disk under another name, and every computer must get them.
                if (stopped)
                    for (const auto &kv : scan(d.root))
                        if (kept.empty() && !kv.second.dir && kv.first != wrote && !beforeDisk.count(kv.first) && !isTempName(kv.first) && keyOfBytes(readFile(d.root / kv.first)) == keptBytesKey) kept = kv.first;
                if (!kept.empty()) ledgerMove(d, wrote, kept);
                else ledgerErase(d, wrote);
                if (kept.empty() && !inJournals(wrote, keptBytesKey)) {
                    std::string where = "nowhere on disk";
                    for (const auto &kv : scan(d.root))
                        if (!kv.second.dir && !beforeDisk.count(kv.first) && keyOfBytes(readFile(d.root / kv.first)) == keptBytesKey) where = kv.first;
                    fail("restore", wrote, "an unpublished edit was overwritten and is in no version (interrupt " + std::to_string(interrupt) + " at " + point + ", stopped " + std::to_string(stopped) + ", result " + std::to_string(int(outcome.result)) + "; the bytes are " + where + ")");
                }
            }
        }
        if (kind == 2) {
            const State then = ds.stateAsOf(moment);
            for (const auto &kv : then.files) {
                const FileFacts f = fileFacts(d.root / kv.first);
                if (f.kind == FileFacts::File && !isTempName(kv.first) && !isLeft(d, kv.first)) expect[kv.first] = keyOfRecipe(kv.second.recipe());
            }
            if (!removeNewer)
                for (const std::string &n : newerBefore)
                    if (beforeDisk.count(n) && fileFacts(d.root / n).kind == FileFacts::Missing) fail("restore", n, "a file that is newer than the moment was removed by a restore to a moment");
            if (removeNewer) {
                // What was safe in the drive has left this folder; what was not is still here with its bytes.
                nNewerMoved += many.movedToDeleted;
                nNewerKept += many.newerKept;
                // The engine says which it kept (a file this computer has no record of syncing stays: taking it out would journal nothing).
                for (const RestoreOutcome &o : many.failures)
                    if (o.result == RestoreResult::NewerKept && newerSafe.count(o.path)) {
                        newerUnsafe[o.path] = newerSafe[o.path];
                        newerSafe.erase(o.path);
                    }
                for (const auto &kv : newerSafe) {
                    // Taken out: Missing, or a folder the moment has there (the restore itself made it where the file stood).
                    const FileFacts now = fileFacts(d.root / kv.first);
                    if (now.kind != FileFacts::Missing && !(now.kind == FileFacts::Folder && then.folders.count(kv.first)))
                        fail("restore", kv.first, "a newer file whose bytes are in the drive was not taken out by a restore to a moment (moved " + std::to_string(many.movedToDeleted) + ", kept " + std::to_string(many.newerKept) + ", interrupt " + std::to_string(interrupt) + ")");
                }
                for (const auto &kv : newerUnsafe) {
                    const FileFacts f = fileFacts(d.root / kv.first);
                    if (f.kind != FileFacts::File || keyOfBytes(readFile(d.root / kv.first)) != kv.second)
                        fail("restore", kv.first, "a newer file with bytes that are in no version was removed or changed by a restore to a moment (now " + std::to_string(int(f.kind)) + " " + (f.kind == FileFacts::File ? keyOfBytes(readFile(d.root / kv.first)).substr(0, 20) : std::string()) + ", was " + kv.second.substr(0, 20) + ", moved " + std::to_string(many.movedToDeleted) + ", kept " + std::to_string(many.newerKept) + ", stopped " + std::to_string(stopped) + ")");
                }
            }
            // Only what really came back is expected everywhere; a path that a folder or a link blocked is left out.
            for (auto it = expect.begin(); it != expect.end();)
                it = (fileFacts(d.root / it->first).kind == FileFacts::File && keyOfBytes(readFile(d.root / it->first)) == it->second) ? std::next(it) : expect.erase(it);
        }
        // A rotted piece may still be in the bucket until a check heals it: a computer may then be unable to rebuild a
        // file, for a reason that has nothing to do with the restore. The history check below does not depend on that.
        // A piece the sim has destroyed for good (in `lost`) stays rotted forever and is not a reason to skip: only a restore of what
        // needed it is set aside; damage that a check can still repair blocks full verification as before.
        const bool repairable = !rotAllLost(rotted, lost);
        const bool converged = lightConverge();
        const bool needsLost = converged && kind != 2 && lostBy(ver);
        if (converged && kind == 2 && !lost.empty()) {
            // A whole day: a file that needed a lost piece is set aside, every other file is checked.
            const State then = ds.stateAsOf(moment);
            for (const auto &kv : then.files)
                for (const RecipePiece &p : kv.second.recipe().pieces)
                    if (lost.count(p.fp)) { if (expect.erase(kv.first)) ++nRestoreAsideFiles; break; }
        }
        const bool sound = converged && !repairable && !needsLost;
        if (!sound) {
            const VersionKeys later = versionKeys();
            for (const auto &v : before)
                if (!later.count(v)) fail("restore", v.first, "a version that existed before a restore is missing afterward");
            if (!repairable && (needsLost || !converged)) ++nRestoreAside;
            return;
        }  // a file of the drive needs a piece lost for good: the folders may differ for that reason
        for (const auto &e : expect) {
            for (auto &dp : devs) {
                if (isLeft(*dp, e.first)) continue;   // that computer leaves the name out: it neither got the restored file nor lost its own
                const FileFacts f = fileFacts(dp->root / e.first);
                if (f.kind == FileFacts::Folder && folderHoldsLeftOutFile(diskFiles(dp->root), dp->left, e.first)) continue;   // a folder that holds the computer's own left-out files stays, and the drive's file waits
                if (f.kind != FileFacts::File) {
                    std::string hist;
                    {
                        DriveState dbg;
                        readAll(dbg);
                        for (const HistoryEntry &he : dbg.history(e.first))
                            hist += std::string("\n    ") + (he.kind == Change::Put ? "put " : he.kind == Change::Delete ? "delete " : "folder ") + he.deviceName + " clock " + std::to_string(he.lamport) + " " + keyOfRecipe(he.recipe).substr(0, 20);
                        const State st = dbg.state();
                        hist += "\n    state has it: " + std::to_string(st.files.count(e.first)) + ", folder: " + std::to_string(st.folders.count(e.first));
                    }  // a later conflict or folder swap during the settle may have moved it
                    fail("restore", e.first, dp->name + " has no file where a restore put one (restored on " + d.name + ", result " + std::to_string(int(outcome.result)) + ", interrupt " + std::to_string(interrupt) + ", edited first " + std::to_string(editFirst) + ", on the restoring computer: " + std::to_string(int(fileFacts(d.root / e.first).kind)) + ")" + hist, 1u << dp->idx);
                }
                if (keyOfBytes(readFile(dp->root / e.first)) != e.second) {
                    std::string hist;
                    DriveState dbg;
                    readAll(dbg);
                    for (const HistoryEntry &he : dbg.history(e.first))
                        hist += std::string("\n    ") + (he.kind == Change::Put ? "put " : he.kind == Change::Delete ? "delete " : "folder ") + he.deviceName + " clock " + std::to_string(he.lamport) + " " + keyOfRecipe(he.recipe).substr(0, 20);
                    fail("restore", e.first, dp->name + " does not hold exactly the restored bytes after a full sync (wanted " + e.second.substr(0, 20) + ", has " +
                                                 keyOfBytes(readFile(dp->root / e.first)).substr(0, 20) + ", restored on " + d.name + ", result " + std::to_string(int(outcome.result)) + ", interrupt " + std::to_string(interrupt) + ")" + hist, 1u << dp->idx);
                }
            }
        }
        if (kind == 2 && removeNewer) {
            // After a full sync every computer lacks each file that was taken out, lists it as deleted, and has its bytes. A path with more
            // than one live version is never taken out (it is kept), so a path that was taken out must not come back as a file at all.
            std::set<std::string> cameBack;
            {
                DriveState later;
                readAll(later);
                const State st = later.state();
                for (const auto &kv : newerSafe) {
                    auto h = st.files.find(kv.first);
                    if (h == st.files.end()) {
                        if (st.folders.count(kv.first)) cameBack.insert(kv.first);   // the name is a folder now: it is not listed as a deleted file
                        continue;
                    }
                    std::string hist;
                    for (const HistoryEntry &he : later.history(kv.first))
                        hist += std::string("\n    ") + (he.kind == Change::Put ? "put " : he.kind == Change::Delete ? "delete " : "folder ") + he.deviceName + " clock " + std::to_string(he.lamport) + " " + keyOfRecipe(he.recipe).substr(0, 20);
                    fail("restore", kv.first, "a file that a restore to a moment moved to Deleted Files is a file of the drive again after a full sync (moved " + std::to_string(many.movedToDeleted) + ", kept " + std::to_string(many.newerKept) + ", stopped " + std::to_string(stopped) + ", on " + d.name + " now: " + std::to_string(int(fileFacts(d.root / kv.first).kind)) + ")" + hist);
                }
            }
            for (const auto &kv : newerSafe) {
                if (cameBack.count(kv.first)) continue;
                if (!inJournals(kv.first, kv.second)) fail("restore", kv.first, "the bytes of a file taken out by a restore to a moment are in no version");
                for (auto &dp : devs) {
                    if (isLeft(*dp, kv.first)) continue;   // it leaves the name out: its own file there is not touched
                    ++nNewerChecked;
                    if (fileFacts(dp->root / kv.first).kind == FileFacts::File)
                    {
                        std::string hist;
                        DriveState dbg;
                        readAll(dbg);
                        for (const HistoryEntry &he : dbg.history(kv.first))
                            hist += std::string("\n    ") + (he.kind == Change::Put ? "put " : he.kind == Change::Delete ? "delete " : "folder ") + he.deviceName + " clock " + std::to_string(he.lamport) + " " + keyOfRecipe(he.recipe).substr(0, 20);
                        fail("restore", kv.first, dp->name + " still has a file that a restore to a moment took out, after a full sync (" + dp->name + " has " + keyOfBytes(readFile(dp->root / kv.first)).substr(0, 20) + ", it held " + kv.second.substr(0, 20) + ", moved " + std::to_string(many.movedToDeleted) + ", stopped " + std::to_string(stopped) + ", the head at the plan " + headAtPlan[kv.first].substr(0, 20) + ", the drive's head " + (dbg.state().files.count(kv.first) ? keyOfRecipe(dbg.state().files.at(kv.first).recipe()).substr(0, 20) : std::string("none")) + ")" + hist, 1u << dp->idx);
                    }
                }
            }
            if (!newerSafe.empty()) {
                for (auto &dp : devs) {
                    if (!dp->dev) continue;
                    History hd(*dp->dev);
                    std::set<std::string> listed;
                    DeletedCursor cur;
                    for (;;) {
                        auto page = hd.deleted("", cur, 500);
                        if (!page.ok()) break;
                        for (const DeletedFile &x : page.value.items) listed.insert(x.path);
                        if (!page.value.more) break;
                        cur = page.value.next;
                    }
                    for (const auto &kv : newerSafe)
                        if (!cameBack.count(kv.first) && !listed.count(kv.first)) fail("restore", kv.first, dp->name + " does not list a file that a restore to a moment took out as deleted", 1u << dp->idx);
                }
            }
        }
        if (!kept.empty()) {
            for (auto &dp : devs) {
                if (isLeft(*dp, kept)) continue;
                if (fileFacts(dp->root / kept).kind != FileFacts::File || keyOfBytes(readFile(dp->root / kept)) != keptBytesKey)
                    fail("restore", kept, dp->name + " lost the unpublished bytes that a restore kept as a copy", 1u << dp->idx);
            }
        }
        const VersionKeys after = versionKeys();
        for (const auto &v : before)
            if (!after.count(v)) fail("restore", v.first, "a version that existed before a restore is missing afterward");
        ++nRestoreVerified;  // every computer was looked at, after a full sync that ended with verify
        checkSame();
        checkTemp();
    }
    void restoreStepShadow(Dev &d) {
        NoFlag flag(d);
        Scope prof("restoreStep");
        // shadow-exemption begin
        shadowStepActive = false;
        // shadow-exemption end
        if (skipped("restore")) return;
        ++nRestore;
        healFlips();  // a bit flipped in a journal batch stays in the bucket until a check: verify() would rightly see a checkpoint ahead of the journals
        if (!converge()) return;
        if (!d.dev) makeDevice(d);
        const VersionKeys before = versionKeys();
        DriveState ds;
        readAll(ds);
        {
            // The computer must know what the journals say before it is asked to look back.
            if (!d.dev->open().ok()) return;
            State truthState = ds.state();
            if (!(d.dev->knownDriveState() == truthState)) return;  // this computer is not (yet) seeing every journal: it cannot be asked to look back
        }
        std::vector<std::string> paths;
        ds.forEachPathTail([&](const PathTail &t) { if (t.hasPut) paths.push_back(*t.path); });
        if (paths.empty()) return;
        std::sort(paths.begin(), paths.end());
        History h(*d.dev);
        HistoryOptions ho;
        ho.retentionMs = 0;
        h.setOptions(ho);
        const uint64_t kind = rnd(4);
        const int interrupt = chance(55) ? int(1 + rnd(3)) : 0;  // 1 killed at a point, 2 connection lost, 3 cancelled after a file
        // A restore of the drive to a moment takes out, about half the time, the files that did not exist then (engine/history.h).
        const bool removeNewer = kind == 2 && chance(50);
        static const char *const kPoints[7] = {"fetched", "staged", "aside", "kept", "placed", "removing", "removed"};
        const std::string point = kPoints[rnd(removeNewer ? 7 : 5)];
        std::string target0 = pick(paths);
        if (kind == 1) {
            auto page = h.deleted("", DeletedCursor(), 40);
            if (!page.ok() || page.value.items.empty()) return;
            target0 = pick(page.value.items).path;
        }
        std::vector<VersionRef> refs = ds.versionRefs(target0);
        std::vector<VersionRef> puts;
        for (const VersionRef &v : refs) if (v.kind == Change::Put) puts.push_back(v);
        if (puts.empty()) return;
        // A deleted file comes back as its last version; any version otherwise.
        const VersionRef ver = kind == 1 ? puts.back() : pick(puts);
        std::string saveAs;
        std::map<std::string, std::string> expect;   // path -> key every computer must hold afterward
        // shadow-exemption begin
        std::map<std::string, std::pair<std::string, std::string>> derived;   // name -> (the path it is a copy of, key): names in `expect` that the moment's state only rendered, from a file shadowed by another's folder entries
        // shadow-exemption end
        std::string keptBytesKey, kept;
        std::string plan;
        int64_t moment = 0;
        std::set<std::string> newerBefore;
        std::map<std::string, std::string> newerSafe;     // removeNewer: path -> key of its bytes, for each newer file whose bytes are in the drive
        std::map<std::string, std::string> headAtPlan;
        std::set<std::string> editedKeys;                 // removeNewer: keys of those edits
        std::map<std::string, std::string> newerUnsafe;   // removeNewer: path -> key of the unpublished bytes the person put there since
        if (kind == 3) {
            saveAs = join(parentOf(target0), "Copy of " + leafOf(target0));
        }
        if (kind != 2 && (isLeft(d, target0) || (!saveAs.empty() && isLeft(d, saveAs)))) {
            // A name on this computer's list is refused, whatever else is asked: nothing is put on the disk, and nothing changes.
            const std::string at = saveAs.empty() ? target0 : saveAs;
            const FileFacts f0 = fileFacts(d.root / at);
            const Bytes b0 = f0.kind == FileFacts::File ? readFile(d.root / at) : Bytes();
            RestoreOutcome refused;
            if (kind == 0 || kind == 3) refused = h.restoreVersion(target0, ver.version, saveAs);
            else refused = h.restoreDeleted(target0, std::string());
            if (refused.result != RestoreResult::LeftOut)
                fail("restore", at, d.name + " restored a name that is on its Leave Out list (result " + std::to_string(int(refused.result)) + ")", 1u << d.idx);
            const FileFacts f1 = fileFacts(d.root / at);
            if (f1.kind != f0.kind || (f0.kind == FileFacts::File && (f1.size != f0.size || readFile(d.root / at) != b0)))
                fail("restore", at, d.name + " changed a file on its Leave Out list while refusing to restore it", 1u << d.idx);
            ++nLeaveOutRefused;
            return;
        }
        std::map<std::string, Bytes> beforeDisk;  // d's own files before, to see "whole, old or new" afterward
        for (const auto &kv : scan(d.root))
            if (!kv.second.dir && !isTempName(kv.first)) beforeDisk[kv.first] = readFile(d.root / kv.first);
        // An unpublished edit of the very file, now and then.
        const bool editFirst = kind != 2 && chance(30) && fileFacts(d.root / (saveAs.empty() ? target0 : saveAs)).kind == FileFacts::File;
        Bytes mine;
        if (editFirst) {
            mine = someContent();
            const std::string at = saveAs.empty() ? target0 : saveAs;
            if (!writeUser(d, at, mine, false)) return;
            keptBytesKey = keyOfBytes(mine);
        }
        const std::string wrote = saveAs.empty() ? target0 : saveAs;
        // The call.
        RestoreOutcome outcome;
        FolderRestore many;
        bool killed = false;
        int filesDone = 0;
        if (kind == 2) {
            // The plan first, as a person would see it; the files that are newer must stay.
            moment = kClockBase + int64_t(rnd(uint64_t(step) + 1)) * 1000;
            auto plan2 = h.diffAsOf(moment, "", true, [&](const DiffItem &i) { if (i.kind == DiffItem::Newer) newerBefore.insert(i.path); return true; });
            if (!plan2.ok()) fail("restore", "", "the plan could not be made: " + plan2.status.message);
            if (removeNewer) {
                std::set<std::string> pendingElsewhere;
                // A path whose versions are in a conflict has a head and a loser kept as a copy: taking the head out lets the loser be the file.
                std::set<std::string> conflicted;
                for (const auto &kv : ds.state().files)
                    if (!kv.second.conflictOf.empty()) conflicted.insert(kv.second.conflictOf);
                for (auto &dp : devs)
                    if (dp.get() != &d)
                        for (const auto &kv : dp->ledger) pendingElsewhere.insert(kv.first);
                // Now and then the person has changed one newer file since the last sync (its bytes are in no version).
                std::vector<std::string> cands;
                for (const std::string &n : newerBefore)
                    if (fileFacts(d.root / n).kind == FileFacts::File && !isTempName(n) && !isCopyName(n)) cands.push_back(n);
                for (int i = 0; i < 2 && !cands.empty() && chance(40); ++i) {
                    const size_t at = size_t(rnd(cands.size()));
                    const std::string n = cands[at];
                    cands.erase(cands.begin() + long(at));
                    const Bytes edit = someContent();
                    if (writeUser(d, n, edit, false)) { newerUnsafe[n] = keyOfBytes(edit); editedKeys.insert(newerUnsafe[n]); }
                }
                // Safe when the bytes on this computer (an edit too: it may happen to equal an old version) are bytes some version of the path already has.
                for (const std::string &n : newerBefore) {
                    if (isTempName(n) || isCopyName(n)) continue;
                    newerUnsafe.erase(n);
                    if (conflicted.count(n)) continue;
                    if (pendingElsewhere.count(n)) continue;   // another computer holds an unpublished change there: it may bring the file back
                    bool plain = true;
                    for (size_t at = n.find('/'); at != std::string::npos; at = n.find('/', at + 1))
                        if (fileFacts(d.root / n.substr(0, at)).kind != FileFacts::Folder) plain = false;
                    if (!plain || fileFacts(d.root / n).kind != FileFacts::File) continue;
                    const std::string key = keyOfBytes(readFile(d.root / n));
                    bool inHistory = false;
                    for (const VersionRef &v : ds.versionRefs(n))
                        if (v.kind == Change::Put && keyOfRecipe(v.change().recipe) == key) inHistory = true;
                    { const State st = ds.state(); auto h = st.files.find(n); headAtPlan[n] = h == st.files.end() ? std::string("none") : keyOfRecipe(h->second.recipe()); }
                    if (inHistory) newerSafe[n] = key;
                    else newerUnsafe[n] = key;
                }
            }
        }
        const int64_t keep = moment;
        if (removeNewer) restoredSinceSettle.push_back(moment);
        auto first = [&]() {
            const bool interrupted = interrupt != 0;
            RestoreControl rc;
            rc.onFile = [&](const RestoreOutcome &) { ++filesDone; };
            if (interrupted && interrupt == 3) rc.cancelled = [&]() { return filesDone >= 1; };
            if (interrupted && interrupt == 1) h.killAt = [&](const std::string &where, const std::string &) { return where == point; };
            if (interrupted && interrupt == 2) d.store->arm(1 + int(rnd(6)), chance(40), 0);
            if (kind == 0 || kind == 3) outcome = h.restoreVersion(target0, ver.version, saveAs, rc);
            else if (kind == 1) outcome = h.restoreDeleted(target0, std::string(), rc);
            else {
                ApplyOptions ao;
                ao.removeNewer = removeNewer;
                many = h.applyAsOf(keep, "", ao, rc);
            }
            d.store->disarm();
            h.killAt = nullptr;
            killed = outcome.result == RestoreResult::Killed;
        };
        logDev(d, std::string("restores ") + (kind == 0 ? "a version of " : kind == 1 ? "the deleted " : kind == 3 ? "a copy of a version of " : "the drive to a moment, ") + target0 +
                       (interrupt ? " (interrupted, kind " + std::to_string(interrupt) + (interrupt == 1 ? " at " + point : std::string()) + ")" : "") + (removeNewer ? ", newer files move" : ""));
        ++nRestoreReached;
        first();
        const bool stopped = killed || (kind == 2 ? many.cancelled || !many.status.ok() : outcome.result == RestoreResult::Failed || outcome.result == RestoreResult::Cancelled);
        if (killed) ++nRestoreKilled;
        if (stopped) ++nRestoreStopped;
        if (stopped) {
            // The program starts again on the same folders; whatever is on the disk is whole.
            d.dev.reset();
            makeDevice(d);
            d.checkKnown = true;
            d.dev->open();
            // The name of a file that was there is never empty, at whatever point the program stopped.
            if (editFirst && fileFacts(d.root / wrote).kind != FileFacts::File)
                fail("restore", wrote, "the name of an existing file was empty after a stopped restore (point " + point + ", interrupt " + std::to_string(interrupt) + ")");
            std::set<std::string> okKeys;
            for (const auto &kv : beforeDisk) okKeys.insert(keyOfBytes(kv.second));
            if (editFirst) okKeys.insert(keyOfBytes(mine));  // the unpublished bytes: in place, or moved to the name that keeps them
            okKeys.insert(keyOfRecipe(ver.change().recipe));
            for (const std::string &k : editedKeys) okKeys.insert(k);   // the person's edit of a newer file, made after the plan
            if (kind == 2) {
                const State then = ds.stateAsOf(moment);
                for (const auto &kv : then.files) okKeys.insert(keyOfRecipe(kv.second.recipe()));
            }
            for (const auto &kv : scan(d.root)) {
                if (kv.second.dir) continue;
                if (isTempName(kv.first)) fail("restore", kv.first, "a temporary file is left after a stopped restore, and the program started again");
                if (!okKeys.count(keyOfBytes(readFile(d.root / kv.first))) && !(kv.first == wrote && beforeDisk.count(kv.first)))
                    fail("restore", kv.first, "a file is neither an old version nor a restored one after a stopped restore");
            }
            History again(*d.dev);
            again.setOptions(ho);
            RestoreControl rc;
            if (kind == 0 || kind == 3) outcome = again.restoreVersion(target0, ver.version, saveAs, rc);
            else if (kind == 1) outcome = again.restoreDeleted(target0, std::string(), rc);
            else {
                ApplyOptions ao;
                ao.removeNewer = removeNewer;
                many = again.applyAsOf(keep, "", ao, rc);
            }
        }
        ++nRestoreFinished;
        if (kind == 2 && !many.status.ok()) fail("restore", "", "applying the plan failed: " + many.status.message);
        if (kind == 2 && many.leftOut != 0 && d.left.empty()) fail("restore", "", d.name + " counted left-out files with an empty Leave Out list", 1u << d.idx);
        const bool placedOne = kind != 2 && (outcome.result == RestoreResult::Restored || outcome.result == RestoreResult::AlreadyThere);
        if (editFirst) {
            // However often it was stopped and tried again, the unpublished bytes were kept once, never twice.
            int copies = 0;
            for (const auto &kv : scan(d.root))
                if (!kv.second.dir && kv.first != wrote && !beforeDisk.count(kv.first) && !isTempName(kv.first) && keyOfBytes(readFile(d.root / kv.first)) == keptBytesKey &&
                    (kv.first.find(" (changed on ") != std::string::npos || kv.first.find(" (kept copy ") != std::string::npos))
                    ++copies;
            if (copies > 1) fail("restore", wrote, "the unpublished bytes were kept " + std::to_string(copies) + " times (point " + point + ", interrupt " + std::to_string(interrupt) + ")");
        }
        if (kind != 2 && !placedOne && outcome.result != RestoreResult::MissingPiece && outcome.result != RestoreResult::InTheWay &&
            outcome.result != RestoreResult::NameNotAllowed && outcome.result != RestoreResult::OutsideFolder)
            fail("restore", target0, "a restore that nothing stopped did not finish: result " + std::to_string(int(outcome.result)) + " " + outcome.detail);
        if (kind != 2 && outcome.result == RestoreResult::MissingPiece && !rotEver && !lostBy(ver))
            fail("restore", target0, "a version said a piece is missing, and no step lost one: " + outcome.detail);
        if (placedOne) {
            expect[wrote] = keyOfRecipe(ver.change().recipe);
            if (!outcome.keptAs.empty()) {
                kept = outcome.keptAs;
                if (!editFirst) fail("restore", wrote, "bytes were kept as a copy, but nothing unpublished was there");
                ledgerMove(d, wrote, kept);
            } else if (editFirst && keyOfBytes(mine) != expect[wrote]) {
                // A stopped restore may already have moved the edit to its kept name: the second call finds the file placed
                // and says nothing of it. The bytes must then be on the disk under another name, and every computer must get them.
                if (stopped)
                    for (const auto &kv : scan(d.root))
                        if (kept.empty() && !kv.second.dir && kv.first != wrote && !beforeDisk.count(kv.first) && !isTempName(kv.first) && keyOfBytes(readFile(d.root / kv.first)) == keptBytesKey) kept = kv.first;
                if (!kept.empty()) ledgerMove(d, wrote, kept);
                else ledgerErase(d, wrote);
                if (kept.empty() && !inJournals(wrote, keptBytesKey)) {
                    std::string where = "nowhere on disk";
                    for (const auto &kv : scan(d.root))
                        if (!kv.second.dir && !beforeDisk.count(kv.first) && keyOfBytes(readFile(d.root / kv.first)) == keptBytesKey) where = kv.first;
                    fail("restore", wrote, "an unpublished edit was overwritten and is in no version (interrupt " + std::to_string(interrupt) + " at " + point + ", stopped " + std::to_string(stopped) + ", result " + std::to_string(int(outcome.result)) + "; the bytes are " + where + ")");
                }
            }
        }
        if (kind == 2) {
            const State then = ds.stateAsOf(moment);
            for (const auto &kv : then.files) {
                const FileFacts f = fileFacts(d.root / kv.first);
                if (f.kind == FileFacts::File && !isTempName(kv.first) && !isLeft(d, kv.first)) expect[kv.first] = keyOfRecipe(kv.second.recipe());
                // shadow-exemption begin
                if (expect.count(kv.first) && !shadowOrigin(then, kv.first).empty()) { derived[kv.first] = {shadowOrigin(then, kv.first), expect[kv.first]}; shadowStepActive = true; }
                // shadow-exemption end
            }
            if (!removeNewer)
                for (const std::string &n : newerBefore)
                    if (beforeDisk.count(n) && fileFacts(d.root / n).kind == FileFacts::Missing) fail("restore", n, "a file that is newer than the moment was removed by a restore to a moment");
            if (removeNewer) {
                // What was safe in the drive has left this folder; what was not is still here with its bytes.
                nNewerMoved += many.movedToDeleted;
                nNewerKept += many.newerKept;
                // The engine says which it kept (a file this computer has no record of syncing stays: taking it out would journal nothing).
                for (const RestoreOutcome &o : many.failures)
                    if (o.result == RestoreResult::NewerKept && newerSafe.count(o.path)) {
                        newerUnsafe[o.path] = newerSafe[o.path];
                        newerSafe.erase(o.path);
                    }
                for (const auto &kv : newerSafe) {
                    // Taken out: Missing, or a folder the moment has there (the restore itself made it where the file stood).
                    const FileFacts now = fileFacts(d.root / kv.first);
                    if (now.kind != FileFacts::Missing && !(now.kind == FileFacts::Folder && then.folders.count(kv.first)))
                        fail("restore", kv.first, "a newer file whose bytes are in the drive was not taken out by a restore to a moment (moved " + std::to_string(many.movedToDeleted) + ", kept " + std::to_string(many.newerKept) + ", interrupt " + std::to_string(interrupt) + ")");
                }
                for (const auto &kv : newerUnsafe) {
                    const FileFacts f = fileFacts(d.root / kv.first);
                    if (f.kind != FileFacts::File || keyOfBytes(readFile(d.root / kv.first)) != kv.second)
                        fail("restore", kv.first, "a newer file with bytes that are in no version was removed or changed by a restore to a moment (now " + std::to_string(int(f.kind)) + " " + (f.kind == FileFacts::File ? keyOfBytes(readFile(d.root / kv.first)).substr(0, 20) : std::string()) + ", was " + kv.second.substr(0, 20) + ", moved " + std::to_string(many.movedToDeleted) + ", kept " + std::to_string(many.newerKept) + ", stopped " + std::to_string(stopped) + ")");
                }
            }
            // Only what really came back is expected everywhere; a path that a folder or a link blocked is left out.
            for (auto it = expect.begin(); it != expect.end();)
                it = (fileFacts(d.root / it->first).kind == FileFacts::File && keyOfBytes(readFile(d.root / it->first)) == it->second) ? std::next(it) : expect.erase(it);
        }
        // A rotted piece may still be in the bucket until a check heals it: a computer may then be unable to rebuild a
        // file, for a reason that has nothing to do with the restore. The history check below does not depend on that.
        // A piece the sim has destroyed for good (in `lost`) stays rotted forever and is not a reason to skip: only a restore of what
        // needed it is set aside; damage that a check can still repair blocks full verification as before.
        const bool repairable = !rotAllLost(rotted, lost);
        const bool converged = lightConverge();
        const bool needsLost = converged && kind != 2 && lostBy(ver);
        if (converged && kind == 2 && !lost.empty()) {
            // A whole day: a file that needed a lost piece is set aside, every other file is checked.
            const State then = ds.stateAsOf(moment);
            for (const auto &kv : then.files)
                for (const RecipePiece &p : kv.second.recipe().pieces)
                    if (lost.count(p.fp)) { if (expect.erase(kv.first)) ++nRestoreAsideFiles; break; }
        }
        const bool sound = converged && !repairable && !needsLost;
        if (!sound) {
            const VersionKeys later = versionKeys();
            for (const auto &v : before)
                if (!later.count(v)) fail("restore", v.first, "a version that existed before a restore is missing afterward");
            if (!repairable && (needsLost || !converged)) ++nRestoreAside;
            return;
        }  // a file of the drive needs a piece lost for good: the folders may differ for that reason
        // shadow-exemption begin
        if (!derived.empty()) settleDerived(derived, expect);
        // shadow-exemption end
        for (const auto &e : expect) {
            for (auto &dp : devs) {
                if (isLeft(*dp, e.first)) continue;   // that computer leaves the name out: it neither got the restored file nor lost its own
                const FileFacts f = fileFacts(dp->root / e.first);
                if (f.kind == FileFacts::Folder && folderHoldsLeftOutFile(diskFiles(dp->root), dp->left, e.first)) continue;   // a folder that holds the computer's own left-out files stays, and the drive's file waits
                if (f.kind != FileFacts::File) {
                    std::string hist;
                    {
                        DriveState dbg;
                        readAll(dbg);
                        for (const HistoryEntry &he : dbg.history(e.first))
                            hist += std::string("\n    ") + (he.kind == Change::Put ? "put " : he.kind == Change::Delete ? "delete " : "folder ") + he.deviceName + " clock " + std::to_string(he.lamport) + " " + keyOfRecipe(he.recipe).substr(0, 20);
                        const State st = dbg.state();
                        hist += "\n    state has it: " + std::to_string(st.files.count(e.first)) + ", folder: " + std::to_string(st.folders.count(e.first));
                    }  // a later conflict or folder swap during the settle may have moved it
                    fail("restore", e.first, dp->name + " has no file where a restore put one (restored on " + d.name + ", result " + std::to_string(int(outcome.result)) + ", interrupt " + std::to_string(interrupt) + ", edited first " + std::to_string(editFirst) + ", on the restoring computer: " + std::to_string(int(fileFacts(d.root / e.first).kind)) + ")" + hist, 1u << dp->idx);
                }
                if (keyOfBytes(readFile(dp->root / e.first)) != e.second) {
                    std::string hist;
                    DriveState dbg;
                    readAll(dbg);
                    for (const HistoryEntry &he : dbg.history(e.first))
                        hist += std::string("\n    ") + (he.kind == Change::Put ? "put " : he.kind == Change::Delete ? "delete " : "folder ") + he.deviceName + " clock " + std::to_string(he.lamport) + " " + keyOfRecipe(he.recipe).substr(0, 20);
                    fail("restore", e.first, dp->name + " does not hold exactly the restored bytes after a full sync (wanted " + e.second.substr(0, 20) + ", has " +
                                                 keyOfBytes(readFile(dp->root / e.first)).substr(0, 20) + ", restored on " + d.name + ", result " + std::to_string(int(outcome.result)) + ", interrupt " + std::to_string(interrupt) + ")" + hist, 1u << dp->idx);
                }
            }
        }
        if (kind == 2 && removeNewer) {
            // After a full sync every computer lacks each file that was taken out, lists it as deleted, and has its bytes. A path with more
            // than one live version is never taken out (it is kept), so a path that was taken out must not come back as a file at all.
            std::set<std::string> cameBack;
            {
                DriveState later;
                readAll(later);
                const State st = later.state();
                for (const auto &kv : newerSafe) {
                    auto h = st.files.find(kv.first);
                    if (h == st.files.end()) {
                        if (st.folders.count(kv.first)) cameBack.insert(kv.first);   // the name is a folder now: it is not listed as a deleted file
                        continue;
                    }
                    std::string hist;
                    for (const HistoryEntry &he : later.history(kv.first))
                        hist += std::string("\n    ") + (he.kind == Change::Put ? "put " : he.kind == Change::Delete ? "delete " : "folder ") + he.deviceName + " clock " + std::to_string(he.lamport) + " " + keyOfRecipe(he.recipe).substr(0, 20);
                    fail("restore", kv.first, "a file that a restore to a moment moved to Deleted Files is a file of the drive again after a full sync (moved " + std::to_string(many.movedToDeleted) + ", kept " + std::to_string(many.newerKept) + ", stopped " + std::to_string(stopped) + ", on " + d.name + " now: " + std::to_string(int(fileFacts(d.root / kv.first).kind)) + ")" + hist);
                }
            }
            for (const auto &kv : newerSafe) {
                if (cameBack.count(kv.first)) continue;
                if (!inJournals(kv.first, kv.second)) fail("restore", kv.first, "the bytes of a file taken out by a restore to a moment are in no version");
                for (auto &dp : devs) {
                    if (isLeft(*dp, kv.first)) continue;   // it leaves the name out: its own file there is not touched
                    ++nNewerChecked;
                    if (fileFacts(dp->root / kv.first).kind == FileFacts::File)
                    {
                        std::string hist;
                        DriveState dbg;
                        readAll(dbg);
                        for (const HistoryEntry &he : dbg.history(kv.first))
                            hist += std::string("\n    ") + (he.kind == Change::Put ? "put " : he.kind == Change::Delete ? "delete " : "folder ") + he.deviceName + " clock " + std::to_string(he.lamport) + " " + keyOfRecipe(he.recipe).substr(0, 20);
                        fail("restore", kv.first, dp->name + " still has a file that a restore to a moment took out, after a full sync (" + dp->name + " has " + keyOfBytes(readFile(dp->root / kv.first)).substr(0, 20) + ", it held " + kv.second.substr(0, 20) + ", moved " + std::to_string(many.movedToDeleted) + ", stopped " + std::to_string(stopped) + ", the head at the plan " + headAtPlan[kv.first].substr(0, 20) + ", the drive's head " + (dbg.state().files.count(kv.first) ? keyOfRecipe(dbg.state().files.at(kv.first).recipe()).substr(0, 20) : std::string("none")) + ")" + hist, 1u << dp->idx);
                    }
                }
            }
            if (!newerSafe.empty()) {
                for (auto &dp : devs) {
                    if (!dp->dev) continue;
                    History hd(*dp->dev);
                    std::set<std::string> listed;
                    DeletedCursor cur;
                    for (;;) {
                        auto page = hd.deleted("", cur, 500);
                        if (!page.ok()) break;
                        for (const DeletedFile &x : page.value.items) listed.insert(x.path);
                        if (!page.value.more) break;
                        cur = page.value.next;
                    }
                    for (const auto &kv : newerSafe)
                        if (!cameBack.count(kv.first) && !listed.count(kv.first)) fail("restore", kv.first, dp->name + " does not list a file that a restore to a moment took out as deleted", 1u << dp->idx);
                }
            }
        }
        if (!kept.empty()) {
            for (auto &dp : devs) {
                if (isLeft(*dp, kept)) continue;
                if (fileFacts(dp->root / kept).kind != FileFacts::File || keyOfBytes(readFile(dp->root / kept)) != keptBytesKey)
                    fail("restore", kept, dp->name + " lost the unpublished bytes that a restore kept as a copy", 1u << dp->idx);
            }
        }
        const VersionKeys after = versionKeys();
        for (const auto &v : before)
            if (!after.count(v)) fail("restore", v.first, "a version that existed before a restore is missing afterward");
        ++nRestoreVerified;  // every computer was looked at, after a full sync that ended with verify
        checkSame();
        checkTemp();
    }
    // ---- restores to a moment, when the moment's state may hold a copy name that only the shadow rule made
    // The state shows a file that other entries shadow (a file where another computer's entries have a folder) under a conflict-copy
    // name derived from those entries (engine/drivestate.cpp). It is no file the restore owns: once the restore, or what the settle
    // publishes after it, removes the entries that caused the shadow, the file has its own name back and the copy name is gone.
    // restoreStepShadow is restoreStep with that one difference (see settleDerived); the old body is not edited. The dispatcher uses
    // it once a file and an entry under it have both been published, the only way a state can hold such a name.
    // The path `name` is a copy of in `s`, if the shadow rule made `name`: a copy whose original has entries under it.
    static std::string shadowOrigin(const State &s, const std::string &name) {
        auto it = s.files.find(name);
        if (it == s.files.end() || !it->second.conflictCopy || it->second.conflictOf.empty()) return std::string();
        const std::string under = it->second.conflictOf + "/";
        auto sub = s.files.lower_bound(under);
        if (sub == s.files.end() || sub->first.compare(0, under.size(), under) != 0) return std::string();
        return it->second.conflictOf;
    }
    bool shadowStepActive = false;   // restoreStepShadow found a copy name of the shadow rule in the moment's state (for the plant)
    bool shadowPossible() const {
        std::set<std::string> all;
        for (const auto &v : published) all.insert(v.first);
        for (const auto &dp : devs)
            for (const auto &kv : dp->ledger) all.insert(kv.first);
        for (const std::string &p : all)
            for (size_t at = p.find('/'); at != std::string::npos; at = p.find('/', at + 1))
                if (all.count(p.substr(0, at))) return true;
        return false;
    }
    // After the settle: a derived copy name is expected on every computer only while the drive still holds it. When it is gone, its
    // bytes must be under the file's own name (every computer must hold that), or in a version of that path; anything else is a loss.
    void settleDerived(const std::map<std::string, std::pair<std::string, std::string>> &derived, std::map<std::string, std::string> &expect) {
        DriveState later;
        readAll(later);
        const State st = later.state();
        bool dropped = false;
        for (const auto &kv : derived) {
            if (st.files.count(kv.first)) continue;   // still a name of the drive: every computer must hold it, as before
            const std::string &origin = kv.second.first, &key = kv.second.second;
            auto at = st.files.find(origin);
            if (at != st.files.end() && keyOfRecipe(at->second.recipe()) == key) expect[origin] = key;
            else if (!inJournals(origin, key)) fail("restore", kv.first, "a copy name of the moment is gone after the settle, and its bytes are in no version of " + origin);
            expect.erase(kv.first);
            dropped = true;
        }
        if (dropped) ++nRestoreShadow;
    }

    // A step lost a piece of this version for good (rot with no other copy).
    bool lostBy(const VersionRef &v) {
        for (const RecipePiece &p : v.change().recipe.pieces)
            if (lost.count(p.fp)) return true;
        return false;
    }

    // The program stops (not a power cut: it is shut down), a file of its local cache is damaged or removed
    // while it is not running, and it starts again on the same folders at its next step. It must read what
    // it lost from the bucket and end up exactly where a computer with no damage would.
    void cacheRotStep(Dev &d) {
        std::vector<fs::path> files;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(d.state / "cache", ec), end; !ec && it != end; it.increment(ec))
            if (it->is_regular_file()) files.push_back(it->path());
        if (files.empty()) return;
        std::sort(files.begin(), files.end());
        d.dev.reset();
        d.checkKnown = true;
        const int how = int(rnd(6));  // mostly flipped bytes: a file that still reads is the case a checksum is for
        for (size_t n = chance(25) ? files.size() : 1, i = 0; i < n; ++i) {
            const fs::path f = n == 1 ? pick(files) : files[i];
            Bytes b = readFile(f);
            if (how == 0 || b.empty()) fs::remove(f, ec);
            else if (how == 1) fs::resize_file(f, b.size() / 2, ec);
            else if (how == 2) fs::resize_file(f, 0, ec);
            else {
                for (int k = 0, flips = 1 + int(rnd(6)); k < flips; ++k) b[size_t(rnd(b.size()))] ^= uint8_t(1 + rnd(255));
                std::ofstream o(f, std::ios::binary | std::ios::trunc);
                o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
            }
        }
        ++nCacheRot;
        logDev(d, "stops, and " + std::string(files.size() == 1 ? "its one" : "some of its") + " local cache file(s) are damaged or removed");
    }
    // ---- online-only S4a: the settings of a computer that may choose folders (design 12: `policy`, `policy-rot`, `feature-off-restart`).
    // Nothing here runs, and no random number is drawn for it, on a computer that is off (Options::folderChoice false): the steps are drawn
    // by onStep, which doStep calls only for a computer made on.
    uint64_t nPolicy = 0, nPolicyKilled = 0, nPolicyRot = 0, nFeatureOff = 0, nPolicyRefused = 0;
    Policy randomPolicy() {
        Policy p;
        const uint64_t kind = rnd(4);
        if (kind == 0) return p;  // keep everything
        p.defaultRule = kind == 1 ? Rule::Off : Rule::Keep;
        for (size_t i = 0, n = 1 + size_t(rnd(3)); i < n; ++i) {
            const std::string &f = pick(folderNames);
            p.byFolder[f] = kind == 1 ? Rule::Keep : kind == 2 ? Rule::Off : (chance(50) ? Rule::Keep : Rule::Off);
        }
        return p;
    }
    static FolderPolicy toEngine(const Policy &p) {
        FolderPolicy f;
        f.defaultRule = p.defaultRule == Rule::Keep ? FolderRule::Keep : FolderRule::Off;
        for (const auto &kv : p.byFolder) f.byFolder[kv.first] = kv.second == Rule::Keep ? FolderRule::Keep : FolderRule::Off;
        return f;
    }
    // The rule of a path, worked out here from the mirror (the longest folder rule that covers it; a folder is also covered by its own).
    static Rule ruleOf(const Policy &p, const std::string &path, bool isFolder) {
        Rule r = p.defaultRule;
        size_t best = 0;
        bool found = false;
        for (const auto &kv : p.byFolder) {
            const std::string &f = kv.first;
            const bool covers = (isFolder && path == f) || (path.size() > f.size() && path.compare(0, f.size(), f) == 0 && path[f.size()] == '/');
            if (covers && (!found || f.size() > best)) { found = true; best = f.size(); r = kv.second; }
        }
        return r;
    }
    // The first line of a state folder's pin file as a number (0: no pin, or not a pin).
    static int pinVersionOnDisk(const Dev &d) {
        const Bytes b = readFile(d.state / "pin");
        const std::string t(b.begin(), b.end());
        if (t.compare(0, 6, "JDPIN ") != 0) return 0;
        const size_t nl = t.find('\n');
        if (nl == std::string::npos || nl < 7) return 0;
        return std::atoi(t.substr(6, nl - 6).c_str());
    }
    // The pin never goes down (promise 17, pin-one-way): looked at after every network step and every settings step of a computer that may choose folders.
    void watchPin(Dev &d) {
        const int v = pinVersionOnDisk(d);
        if (v == 0 && d.pinSeen > 0) fail("settings", "", "pin-one-way: the pin file of " + d.name + " is gone or unreadable; it said " + std::to_string(d.pinSeen), 1u << d.idx);
        if (v < d.pinSeen) fail("settings", "", "pin-one-way: the pin of " + d.name + " went down from " + std::to_string(d.pinSeen) + " to " + std::to_string(v), 1u << d.idx);
        d.pinSeen = v;
    }
    // The person's first answer to the setup question, given to the program before its first pull (the O1 order).
    void answerSetup(Dev &d) {
        const Policy p = randomPolicy();
        d.store->arm(0, false, 0);
        d.policyWritten = false;
        const Status st = d.dev->setPolicy(toEngine(p));
        if (!st.ok()) fail("settings", "", d.name + ": setPolicy at the first start failed: " + st.message, 1u << d.idx);
        d.policy = p;
        d.policySet = true;
        d.policyRotted = false;
        modes[d.name].everOn = true;
        logDev(d, "answers the setup question: " + std::to_string(p.byFolder.size()) + " folder rule(s), the rest " + (p.defaultRule == Rule::Keep ? "kept" : "off"));
        watchPin(d);
    }
    void policyStep(Dev &d) {
        if (d.down || d.offline || !d.onCapable) return;
        if (!d.dev) makeDevice(d);
        ++nPolicy;
        const Policy p = randomPolicy();
        if (!d.folderChoice) {
            // The option is off now: the program refuses, and nothing changes (the folder policy is started by an option, never by a call alone).
            const Bytes before = readFile(d.state / "policy");
            const bool had = fileFacts(d.state / "policy").kind != FileFacts::Missing;
            const int pinBefore = pinVersionOnDisk(d);
            d.store->arm(0, false, 0);
            const Status st = d.dev->setPolicy(toEngine(p));
            if (st.ok() || st.code != Status::BadArgument)
                fail("settings", "", d.name + ": setPolicy was not refused although the option is off", 1u << d.idx);
            if ((fileFacts(d.state / "policy").kind != FileFacts::Missing) != had || readFile(d.state / "policy") != before || pinVersionOnDisk(d) != pinBefore)
                fail("settings", "", d.name + ": a refused setPolicy changed the policy or the pin", 1u << d.idx);
            ++nPolicyRefused;
            logDev(d, "is asked to choose folders with the option off: refused");
            return;
        }
        const uint64_t how = rnd(8);  // 4: stop after the policy file, 5: stop after the pin, 6: stop after the policy and again at the pin's re-raise
        disarm(d);
        d.hookFired = false;
        d.policyWritten = false;
        if (how == 4 || how == 6) { d.cutHook = "afterPolicyWrite"; d.cutCount = 1; }
        else if (how == 5) { d.cutHook = "afterPinRaise"; d.cutCount = 1; }
        d.store->arm(0, false, 0);
        bool lost = false;
        Status st;
        try {
            st = d.dev->setPolicy(toEngine(p));
        } catch (const PowerCut &) {
            lost = true;
        }
        const bool wrote = d.policyWritten;
        disarm(d);
        if (!lost && !st.ok()) fail("settings", "", d.name + ": setPolicy failed with nothing to blame: " + st.message, 1u << d.idx);
        if (wrote) {
            d.policy = p;
            d.policySet = true;
            d.policyRotted = false;
            modes[d.name].everOn = true;
        }
        logDev(d, std::string("sets the folder policy (") + std::to_string(p.byFolder.size()) + " rule(s), the rest " + (p.defaultRule == Rule::Keep ? "kept" : "off") + ")" +
                      (lost ? " and loses power" + std::string(how == 4 || how == 6 ? " after the policy file, before the pin" : " after the pin is raised") : ""));
        if (lost) {
            ++nPolicyKilled;
            powerLost(d);
            if (how == 6) {
                // It starts again at once and loses power a second time, in the re-raise of the pin that the first stop left at 1.
                d.down = false;
                makeDevice(d);
                d.hookFired = false;
                d.cutHook = "afterPinRaise";
                d.cutCount = 1;
                d.store->arm(0, false, 0);
                try {
                    resolveAway(d);
                    { const auto pr = d.dev->publish(); if (pr.ok() && !pr.value.held && !pr.value.paused) dropAway(d); noteEntries(d); }
                } catch (const PowerCut &) {
                    lost = true;
                }
                const bool again = d.hookFired;
                disarm(d);
                if (again) { logDev(d, "starts again and loses power while its pin is raised"); powerLost(d); }
            }
        }
        watchPin(d);
    }
    // The policy file is damaged, cut short, or removed while the program is stopped. The program that starts again must say it has lost its policy.
    void policyRotStep(Dev &d) {
        if (d.down || !d.onCapable || !d.policySet || fileFacts(d.state / "policy").kind != FileFacts::File) return;
        d.dev.reset();
        d.checkKnown = true;
        const fs::path f = d.state / "policy";
        std::error_code ec;
        Bytes b = readFile(f);
        const uint64_t how = rnd(5);
        if (how == 0 || b.empty()) fs::remove(f, ec);
        else if (how == 1) fs::resize_file(f, b.size() / 2, ec);
        else if (how == 2) fs::resize_file(f, 0, ec);
        else {
            for (size_t k = 0, flips = 1 + size_t(rnd(3)); k < flips; ++k) b[size_t(rnd(b.size()))] ^= uint8_t(1 + rnd(255));
            std::ofstream o(f, std::ios::binary | std::ios::trunc);
            o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
        }
        {  // (flips of one byte can cancel: a file the program still reads is not damaged, so one more bit goes; no random draw, so a replay is exact)
            FolderPolicy tp;
            Bytes nb = readFile(f);
            if (FolderPolicy::decode(nb, tp)) {
                if (nb.empty()) nb.push_back(0); else nb[0] ^= 1;
                std::ofstream o(f, std::ios::binary | std::ios::trunc);
                o.write(reinterpret_cast<const char *>(nb.data()), std::streamsize(nb.size()));
            }
        }
        d.policyRotted = true;
        ++nPolicyRot;
        logDev(d, "stops, and its folder policy file is damaged or removed");
    }
    // The program starts again with the option off on a state folder whose pin says 2 (or, the next time, with it on again).
    void featureOffRestartStep(Dev &d) {
        if (d.down || !d.onCapable || !d.policySet) return;
        d.dev.reset();
        d.checkKnown = true;
        d.folderChoice = !d.folderChoice;
        d.opts.folderChoice = d.folderChoice;
        modes[d.name].folderChoice = d.folderChoice;
        modes[d.name].everOn = true;
        ++nFeatureOff;
        logDev(d, std::string("stops, and starts again with the option ") + (d.folderChoice ? "on" : "off"));
    }
    // One draw, taken only for a computer made on: the settings steps, about 18 in 1000 of its turns. True if a step was made.
    // `set-folder-off` (online-only S4b): the policy it has now, with one more folder turned off; nothing is removed (resident files stay current, D5).
    uint64_t nSetFolderOff = 0, nOnlineChecked = 0, nOnlinePeak = 0;
    void setFolderOffStep(Dev &d) {
        if (d.down || d.offline || !d.onCapable || !d.folderChoice || d.policyRotted) return;
        if (!d.dev) makeDevice(d);
        Policy p = d.policySet ? d.policy : Policy();
        const std::string f = pick(folderNames);
        p.byFolder[f] = Rule::Off;
        d.store->arm(0, false, 0);
        d.policyWritten = false;
        const Status st = d.dev->setPolicy(toEngine(p));
        if (!st.ok()) fail("settings", "", d.name + ": setPolicy failed with nothing to blame: " + st.message, 1u << d.idx);
        d.policy = p;
        d.policySet = true;
        modes[d.name].everOn = true;
        ++nSetFolderOff;
        logDev(d, "turns the folder " + f + " off");
        watchPin(d);
    }

    // ---- online-only S4d: the index reconcile (design 8.1), U2, and the sweep writer. The engine has no freeing yet (S6), so `freeStep` does from
    // the outside what S6's freeing will do, in the same order: the plan line, the Free batch, the move to a spare name, the move's line. The
    // steps that follow lose what a computer needs to remember it (the last batch, the snapshot, the whole state folder, a state folder from before
    // the feature, the index file), and check 5 (records-lost-or-rewound) judges what the engine does with the freed files afterwards.
    // Nothing here runs, and no random number is drawn for it, on a computer that is off.
    struct FreedRec { uint64_t tick; std::string key; uint64_t step; };
    std::map<int, std::map<std::string, FreedRec>> freedLog;  // computer index -> freed path -> when (its tick) and the bytes' key
    std::set<int> prefeatureTaken;
    uint64_t nFree = 0, nFreeCut = 0, nLoseLast = 0, nPrefeature = 0, nDeleteIndex = 0, nLoseState = 0, nLoseSnapshot = 0, nFreedChecked = 0, nPinRaised = 0;
    std::set<int> pinMustRise;  // computers whose state folder was put back to before the feature: the next start must raise the pin again
    static void copyDir(const fs::path &from, const fs::path &to) {
        std::error_code ec;
        fs::remove_all(to, ec);
        fs::copy(from, to, fs::copy_options::recursive, ec);
    }
    int forceStage = -1;  // a plant makes a complete free (3)
    bool freeAllowed(const Dev &d) const { return !d.down && !d.offline && d.onCapable && d.folderChoice && d.policySet && !d.policyRotted; }
    // The program starts again and syncs; then the freed files of this computer are judged at once (the policy may change before the next check).
    void afterLoss(Dev &d) {
        net(d, 's', Fault::None);
        if (d.down || d.offline) return;
        syncClean(d);
        syncClean(d);
        checkRecordsLost(&d);
    }
    void freeStep(Dev &d) {
        if (!freeAllowed(d)) return;
        if (!d.dev) makeDevice(d);
        syncClean(d);  // what its records say is what its disk holds
        if (d.down) return;
        DriveState ds;
        readAll(ds);
        const State drive = ds.state();
        const std::map<std::string, Facts> disk = scanVisible(d);
        std::vector<std::string> cands;
        for (const auto &kv : disk) {
            const std::string &p = kv.first;
            if (kv.second.dir || d.ledger.count(p) || isTempName(p) || isLeft(d, p) || isProgramCopyName(p) || !onRuleOff(d, p) || pathFault(p) != PathFault::None) continue;
            const auto f = drive.files.find(p);
            if (f == drive.files.end() || f->second.conflictCopy) continue;
            const std::string par = parentOf(p);
            size_t sibs = 0;
            for (const auto &o : disk)
                if (!o.second.dir && parentOf(o.first) == par) ++sibs;
            if (!par.empty() && sibs < 2) continue;  // (the folder would be left empty: the freeing removes empty folders, which this stand-in does not do)
            if (keyOfBytes(readFile(d.root / p)) != keyOfRecipe(f->second.recipe())) continue;
            cands.push_back(p);
        }
        if (cands.empty()) return;
        const std::string path = pick(cands);
        const uint64_t stage = forceStage >= 0 ? uint64_t(forceStage) : rnd(8);  // 0: stops after the plan line; 1: after the Free batch; 2: after the move, before its line; else all of it
        const FileEntry &head = drive.files.at(path);
        const std::string key = keyOfRecipe(head.recipe());
        const DeviceId eid = d.dev->id();
        const std::string id8 = toHex(eid).substr(0, 8);
        d.dev.reset();
        d.checkKnown = true;
        copyDir(d.state, opt.dir / d.name / "prefree");  // (the state folder as a backup taken just before would hold it)
        d.store->arm(0, false, 0);
        d.online = true;
        modes[d.name].everOn = true;
        ++nFree;
        std::string leaf = leafOf(path);
        if (leaf.size() > 110) leaf.resize(110);
        const std::string spare = "s" + id8 + "-" + std::to_string(++d.spareN) + "." + leaf;
        const int64_t at = kClockBase + int64_t(step) * 1000;
        SpareLine f;
        f.kind = 'F';
        f.atMs = at;
        f.path = path;
        f.version = head.version;
        f.spare = spare;
        f.recipeKey = std::string(64 - 16, '0') + [&] { char b[17]; std::snprintf(b, sizeof b, "%016llx", (unsigned long long)(step * 7919 + d.spareN)); return std::string(b); }();
        if (Status st = appendFreedIndex(d.root, eid, {f}); !st.ok()) fail("records-lost-or-rewound", path, "the simulator could not write the index: " + st.message, 1u << d.idx);
        if (stage == 0) {  // afterIndexWrite: a line for a file that stays
            ++nFreeCut;
            logDev(d, "stops after the plan line for " + path + " (afterIndexWrite)");
            afterLoss(d);
            return;
        }
        uint64_t seq = 0;
        {
            JournalReader reader(truth, cr());
            uint64_t lamport = 0;
            auto devsList = reader.devices();
            for (const DeviceId &id : devsList.value) {
                if (junkIds.count(id)) continue;
                auto got = reader.readAfter(id, 0);
                for (const Batch &b : got.value) lamport = std::max(lamport, b.lamport);
            }
            const uint64_t top = reader.highestSequence(eid).value;
            JournalWriter w(*d.store, eid, d.name, top + 1, lamport, cr());
            auto r = w.append({}, at, {}, {FreeRecord{path}});
            if (!r.ok()) fail("records-lost-or-rewound", path, "the simulator could not write the Free batch: " + r.status.message, 1u << d.idx);
            seq = r.value.sequence;
        }
        d.lastFreeSeq = seq;
        d.freeId = eid;
        if (stage == 1) {  // the batch is in the bucket and the file has not moved
            ++nFreeCut;
            logDev(d, "stops after the Free batch for " + path + ", before the move");
            afterLoss(d);
            return;
        }
        std::error_code ec;
        fs::create_directories(d.root / kReservedFolder, ec);
        const FileFacts before = fileFacts(d.root / path);
        fs::rename(d.root / path, d.root / kReservedFolder / spare, ec);
        if (ec) fail("records-lost-or-rewound", path, "the simulator could not move the file to a spare: " + ec.message(), 1u << d.idx);
        freedLog[d.idx][path] = {nextTick(d), key, step};
        if (stage == 2) {  // afterIndexWrite is the plan line; this is the crash between the move and its line
            ++nFreeCut;
            logDev(d, "frees " + path + " and stops before the move's line");
        } else {
            const FileFacts sf = fileFacts(d.root / kReservedFolder / spare);
            SpareLine m;
            m.kind = 'M';
            m.atMs = at;
            m.path = path;
            m.spare = spare;
            m.size = sf.size;
            m.mtimeMs = sf.mtimeMs;
            m.changeNs = sf.changeNs;
            m.inode = sf.inode;
            m.recipeKey = f.recipeKey;
            (void)before;
            if (Status st = appendFreedIndex(d.root, eid, {m}); !st.ok()) fail("records-lost-or-rewound", path, "the simulator could not write the index: " + st.message, 1u << d.idx);
            logDev(d, "frees " + path);
        }
        if (stage >= 3 && forceStage < 0 && chance(50)) { afterLoss(d); loseLastBatchStep(d, true); return; }
        afterLoss(d);
    }
    // The newest own batch of this computer is the one the simulator wrote for a Free (so a lost batch is the LAST one, design 8.1).
    bool lastIsFreeBatch(Dev &d, uint64_t &seq) {
        if (d.lastFreeSeq == 0) return false;
        JournalReader reader(truth, cr());
        if (reader.highestSequence(d.freeId).value != d.lastFreeSeq) return false;
        seq = d.lastFreeSeq;
        return mem.objects.count(journalKey(d.freeId, seq)) != 0;
    }
    static uint64_t snapshotLastSequence(const fs::path &state) {
        const Bytes b = readFile(state / "snapshot");
        if (b.size() < 16) return 0;
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= uint64_t(b[8 + size_t(i)]) << (8 * i);
        return v;
    }
    // Has another computer read this batch (it holds it in memory or in its cache)? A journal object is never rewritten: a batch that was
    // read elsewhere and then lost is a different loss (its sequence would be used again), so only a batch nobody else has read is taken away.
    bool othersHaveRead(const Dev &d, const DeviceId &id, uint64_t seq) {
        for (auto &dp : devs) {
            if (dp.get() == &d) continue;
            uint64_t known = 0;
            if (dp->dev && dp->dev->knownSequence(id, known) && known >= seq) return true;
            std::error_code ec;
            const std::string pre = "j-" + toHex(id);
            for (fs::directory_iterator it(dp->state / "cache", ec), end; !ec && it != end; it.increment(ec)) {
                const std::string n = it->path().filename().string();
                if (n.size() == 60 && n.compare(0, pre.size(), pre) == 0 && std::stoull(n.substr(48, 12)) >= seq) return true;
            }
        }
        return false;
    }
    void loseLastBatchStep(Dev &d, bool fresh = false) {
        uint64_t seq = 0;
        if (!freeAllowed(d) || d.indexDeleted || !lastIsFreeBatch(d, seq)) return;
        const DeviceId id = d.freeId;
        if (othersHaveRead(d, id, seq)) return;
        if (d.dev && !(d.dev->id() == id)) return;
        d.dev.reset();
        d.checkKnown = true;
        mem.objects.erase(journalKey(id, seq));
        ++truthEpoch;
        auto lower = [&](std::map<DeviceId, uint64_t> &m) { auto it = m.find(id); if (it != m.end() && it->second >= seq) it->second = seq - 1; };
        lower(lostDeleteSeq);
        lower(vanishSeq);
        lower(offSeq);
        d.lostFreeBatch = true;
        d.lastFreeSeq = 0;
        ++nLoseLast;
        // (Taking the batch away while the program's cache still holds it is left out: the program finds the difference at its next write, drops
        // its cache and snapshot, and the runs that did this ended in pull-keeps after that, also with the engine as it was before this slice.)
        static const uint64_t kinds[] = {1, 3, 4};
        const uint64_t how = kinds[rnd(fresh ? 3 : 2)];  // 1: cache removed; 3: cache and snapshot; 4: the state folder of just before the free is put back (a stale snapshot that lists the file)
        std::error_code ec;
        std::string what = "the cache still holds it";
        if (how == 4) {
            const fs::path backup = opt.dir / d.name / "prefree";
            if (readFile(backup / "device") == readFile(d.state / "device")) {
                fs::remove_all(d.state, ec); d.entries.clear(); d.away.clear(); d.entriesBlind = true;
                copyDir(backup, d.state);
                what = "and its state folder from just before the free is put back";
                d.stateLost = true;
            }
        }
        if (how == 1 || how == 3) { fs::remove_all(d.state / "cache", ec); what = "and its cache is removed"; }
        if (how == 2 || how == 3 || snapshotLastSequence(d.state) >= seq) { fs::remove(d.state / "snapshot", ec); d.entries.clear(); d.away.clear(); d.entriesBlind = true; d.stateLost = true; what += (how == 2 || how == 3 ? ", its snapshot too" : ", and its snapshot (which had seen it) goes"); }
        logDev(d, "loses its last batch (a Free) from the bucket (" + what + ")");
        afterLoss(d);
    }
    void resetPolicyMirror(Dev &d) {
        d.policySet = false;
        d.policyRotted = false;
        d.policy = Policy();
        d.pinSeen = 0;  // the pin file went back with the state folder: no longer "seen"
    }
    // A state folder backed up before the feature was ever used here is put back (pin 1, no policy, no snapshot): only the index says the feature was used.
    void restorePrefeatureStep(Dev &d) {
        if (!freeAllowed(d) || d.indexDeleted || !prefeatureTaken.count(d.idx)) return;
        const fs::path backup = opt.dir / d.name / "prefeature";
        if (fileFacts(freedIndexPath(d.root, d.dev ? d.dev->id() : d.id)).kind != FileFacts::File) return;  // nothing was ever freed here
        if (readFile(backup / "device") != readFile(d.state / "device")) return;  // (another identity since: its old file must not come back)
        d.dev.reset();
        d.checkKnown = true;
        std::error_code ec;
        fs::remove_all(d.state, ec); d.entries.clear(); d.away.clear(); d.entriesBlind = true;
        copyDir(backup, d.state);
        resetPolicyMirror(d);
        d.stateLost = true;
        pinMustRise.insert(d.idx);
        ++nPrefeature;
        logDev(d, "stops, and its state folder from before the feature was used is put back");
        afterLoss(d);
    }
    void deleteIndexStep(Dev &d) {
        if (!freeAllowed(d) || d.lostFreeBatch) return;
        const DeviceId eid = d.dev ? d.dev->id() : d.id;
        if (fileFacts(freedIndexPath(d.root, eid)).kind != FileFacts::File) return;
        d.dev.reset();
        d.checkKnown = true;
        std::error_code ec;
        fs::remove(freedIndexPath(d.root, eid), ec);
        d.indexDeleted = true;
        ++nDeleteIndex;
        logDev(d, "stops, and its index file in the reserved folder is removed");
        afterLoss(d);
    }
    // The whole state folder is lost: a new identity (chosen here, so that a replay is exact), no records. The files stay.
    void loseStateStep(Dev &d) {
        if (!freeAllowed(d) || freedLog[d.idx].empty()) return;
        if (!d.dev) makeDevice(d);
        syncClean(d);
        if (!d.ledger.empty() || d.down) return;
        d.dev.reset();
        d.checkKnown = true;
        std::error_code ec;
        fs::remove_all(d.state, ec); d.entries.clear(); d.away.clear(); d.entriesBlind = true;
        fs::create_directories(d.state, ec);
        DeviceId nid{};
        std::mt19937_64 ig(opt.seed * 104729 + uint64_t(d.idx) * 31 + (++d.newIds) * 1000003);
        for (auto &b : nid) b = uint8_t(ig() >> 16);
        d.id = nid;
        const std::string text = "JDDEVICE 1\n" + toHex(nid) + "\n" + d.name + "\n";
        std::ofstream(d.state / "device", std::ios::binary) << text;
        if (crypto) {
            DeviceId drive;
            for (size_t k = 0; k < drive.size(); ++k) drive[k] = crypto->driveId()[k];
            std::ofstream(d.state / "pin", std::ios::binary) << "JDPIN 1\nencrypted " << toHex(drive) << "\n";
        }
        resetPolicyMirror(d);
        d.stateLost = true;
        d.lastFreeSeq = 0;
        ++nLoseState;
        logDev(d, "loses its whole state folder and starts under a new identity; its files stay");
        afterLoss(d);
    }
    void loseSnapshotStep(Dev &d) {
        if (!freeAllowed(d) || freedLog[d.idx].empty()) return;
        ++nLoseSnapshot;
        stateLossStep(d);
    }
    // Check 5, records-lost-or-rewound: after any of those steps, each path a computer freed and that no person has touched since is still a file of
    // the drive, is not back on that disk by the program's own act, and is listed online-only by the program when its folder is off.
    // Has this computer read every batch of every journal in the bucket? A computer that lost its cache cannot read a batch that a flip or a rot damaged
    // after it had read it (and so nothing after it in that journal): the drive it sees is smaller than the drive the simulator reads from `truth`, and
    // what it lists as online-only can only come from the drive it sees. (Junk and forged journals are not the program's to read.)
    bool readsWholeDrive(const Dev &d) {
        JournalReader reader(truth, cr());
        for (const DeviceId &x : reader.devices().value) {
            if (junkIds.count(x)) continue;
            uint64_t known = 0;
            if (!d.dev->knownSequence(x, known)) known = 0;
            if (known < reader.highestSequence(x).value) return false;
        }
        return true;
    }
    void checkRecordsLost(Dev *only = nullptr) {
        Scope prof("checkRecordsLost");
        if (skipped("records-lost-or-rewound")) return;
        bool any = false;
        for (const auto &kv : freedLog) any = any || !kv.second.empty();
        if (!any && pinMustRise.empty()) return;
        DriveState ds;
        readAll(ds);
        const State drive = ds.state();
        for (auto &dp : devs) {
            Dev &d = *dp;
            if (only && only != &d) continue;
            auto log = freedLog.find(d.idx);
            if (log == freedLog.end()) continue;
            for (auto it = log->second.begin(); it != log->second.end();) {
                const std::string P = it->first;
                const FreedRec rec = it->second;
                bool touched = false;  // a person wrote it on this computer since
                const auto uw = userWrote[d.idx].find(P);
                if (uw != userWrote[d.idx].end())
                    for (const Wrote &w : uw->second) touched = touched || w.tick > rec.tick;
                const auto ar = arrived[d.idx].find(P);
                const bool arrivedSince = ar != arrived[d.idx].end() && ar->second > rec.tick;
                if (touched || arrivedSince) { it = log->second.erase(it); continue; }  // (a person's act, or the program's own download by a rule: not freed now)
                ++nFreedChecked;
                if (fileFacts(d.root / P).kind == FileFacts::File)
                    fail("records-lost-or-rewound", P, "records-lost-or-rewound: " + P + " was freed on " + d.name + " and is on its disk again, though no person and no pull put it there", 1u << d.idx);
                if (!drive.files.count(P)) {
                    // Gone from the drive. A Delete from another computer is a person's (check 1 judges every Delete); one of this computer's own is the
                    // lost Free (it has no file at that name to have deleted: the program journaled it from a record that forgot the Free).
                    const std::vector<HistoryEntry> h = ds.history(P);
                    if (!h.empty() && h.back().kind == Change::Delete && h.back().deviceName == d.name)
                        fail("records-lost-or-rewound", P, "records-lost-or-rewound: " + P + " was freed on " + d.name + " and no person deleted it, but " + d.name + " journaled a Delete of it", 1u << d.idx);
                    it = log->second.erase(it);
                    continue;
                }
                if (d.dev && !d.down && d.onCapable && d.policySet && !d.policyRotted && !isLeft(d, P) && onRuleOff(d, P) && drive.files.count(P) && readsWholeDrive(d)) {
                    bool listed = false;
                    const OnlineList got = d.dev->onlineList(std::string(), size_t(-1));  // (a local: a range-for over a member of the returned value would read freed memory)
                    for (const OnlineFile &f : got.files) listed = listed || f.path == P;
                    if (!listed) fail("records-lost-or-rewound", P, "records-lost-or-rewound: " + P + " was freed on " + d.name + " and its folder is off, but the program does not list it as online-only", 1u << d.idx);
                }
                ++it;
            }
        }
        for (auto pit = pinMustRise.begin(); pit != pinMustRise.end();) {
            Dev &d = *devs[size_t(*pit)];
            if ((only && only != &d) || !d.dev || d.down) { ++pit; continue; }
            pit = pinMustRise.erase(pit);
            if (pinVersionOnDisk(d) != 2) fail("records-lost-or-rewound", "", "records-lost-or-rewound: the state folder of " + d.name + " was put back to before the feature, and its pin was not raised again though its index says the feature was used", 1u << d.idx);
            ++nPinRaised;
        }
    }
    // ---- online-only S4c: `hydrate`, and check 19 (hydrate-all). A computer that keeps folders off asks for some (or every one) of the files that are
    // online-only on it. A kill at afterHLine (the lines are down, nothing renamed) or after the first rename leaves the restart to the engine; a clean one
    // is judged at once: every file asked for is on the disk with the drive's bytes, the program no longer lists it online-only, and when every one was
    // asked for the visible folder is exactly what a computer that kept everything has. The explicit set is kept in oracleHydrated.
    uint64_t nHydrate = 0, nHydrateAll = 0, nHydrateKilled = 0, nHydrateChecked = 0;
    // A byte of a hydrated file is flipped, or the file is removed (plants of check 19).
    void checkHydrateAll(Dev &d, const std::vector<std::string> &asked, bool all) {
        if (skipped("hydrate-all") || !d.dev || !readsWholeDrive(d)) return;  // (a computer that has not read every batch there is, or cannot, is not judged on what it was asked to bring)
        DriveState ds;
        readAll(ds);
        const State drive = ds.state();
        const std::map<std::string, Facts> disk = scanVisible(d);
        ++nHydrateChecked;
        for (const std::string &p : asked) {
            const auto f = drive.files.find(p);
            if (f == drive.files.end() || isLeft(d, p)) continue;
            const auto at = disk.find(p);
            if (at == disk.end() || at->second.dir)
                fail("hydrate-all", p, "hydrate-all: " + d.name + " was asked to bring " + p + " and the program said it was done, but there is no file of that name on its disk", 1u << d.idx);
            if (keyOfBytes(readFile(d.root / p)) != keyOfRecipe(f->second.recipe()))
                fail("hydrate-all", p, "hydrate-all: " + d.name + " brought " + p + " with bytes that are not the drive's", 1u << d.idx);
        }
        if (!all) return;
        // Every online-only path was asked for: the folder is what a computer that kept everything holds (the drive's files, not left out, and nothing else).
        for (const auto &kv : drive.files) {
            if (isLeft(d, kv.first) || isTempName(kv.first) || pathFault(kv.first) != PathFault::None) continue;
            const auto at = disk.find(kv.first);
            if (at == disk.end() || at->second.dir)
                fail("hydrate-all", kv.first, "hydrate-all: every online-only file of " + d.name + " was brought, and " + kv.first + " of the drive is not on its disk", 1u << d.idx);
            if (keyOfBytes(readFile(d.root / kv.first)) != keyOfRecipe(kv.second.recipe()))
                fail("hydrate-all", kv.first, "hydrate-all: every online-only file of " + d.name + " was brought, and " + kv.first + " does not hold the drive's bytes", 1u << d.idx);
        }
        for (const auto &kv : disk)
            if (!kv.second.dir && !isTempName(kv.first) && !drive.files.count(kv.first) && !d.ledger.count(kv.first) && !isLeft(d, kv.first))
                fail("hydrate-all", kv.first, "hydrate-all: " + d.name + " holds " + kv.first + ", which the drive does not have", 1u << d.idx);
        const OnlineList left = d.dev->onlineList(std::string(), 1);
        if (left.total != 0 && !left.policyLost)
            fail("hydrate-all", "", "hydrate-all: every online-only file of " + d.name + " was brought, and the program still lists " + std::to_string(left.total) + " as online-only", 1u << d.idx);
    }
    void hydrateStep(Dev &d) {
        if (d.down || d.offline || !d.onCapable || !d.folderChoice || !d.policySet || d.policyRotted) return;
        if (!d.dev) makeDevice(d);
        syncClean(d);
        if (d.down || !d.dev) return;
        DriveState ds;
        readAll(ds);
        const State drive = ds.state();
        const std::set<std::string> online = oracleOnline(d, drive, scanVisible(d));
        std::vector<std::string> cands;
        for (const std::string &p : online)
            if (pathFault(p) == PathFault::None && !isTempName(p) && !isProgramCopyName(p)) cands.push_back(p);
        if (cands.empty()) return;
        const bool all = cands.size() == online.size() && chance(35);
        std::vector<std::string> ask;
        if (all) ask = cands;
        else {
            const size_t n = 1 + size_t(rnd(std::min<size_t>(3, cands.size())));
            std::set<std::string> chosen;
            while (chosen.size() < n) chosen.insert(pick(cands));
            ask.assign(chosen.begin(), chosen.end());
        }
        const uint64_t mode = rnd(6);  // 0: killed at afterHLine; 1: killed after the first change of the disk; else clean
        for (const std::string &p : ask) hydratedPaths[d.idx].insert(p);
        hydrateAsk = ask;
        hydrated = PullSummary();
        ++nHydrate;
        if (mode == 0) { d.cutHook = "afterHLine"; d.cutCount = 1; }
        else if (mode == 1) { d.cutHook = "afterDiskChange"; d.cutCount = 1; }
        net(d, 'h', Fault::None);
        logDev(d, "hydrate asked for " + [&] { std::string t; for (const std::string &p : ask) t += (t.empty() ? "" : " ") + p; return t; }() + ": " + std::to_string(hydrated.hydrated) + " placed, " + std::to_string(hydrated.fetched) + " fetched, " + std::to_string(hydrated.onlineOnly) + " online-only, " + std::to_string(hydrated.waiting) + " waiting, " + std::to_string(hydrated.hydrateLeftOut.size()) + " left out, " + std::to_string(hydrated.leftOut) + " left out by the pull" + (hydrated.refused.empty() ? "" : ", refused: " + hydrated.refused));
        // What is on the disk now came by the program's own hand (also when the program was killed after the rename): bytes that arrived, not a person's.
        for (const std::string &p : ask) {
            if (fileFacts(d.root / p).kind != FileFacts::File) continue;
            noteArrivedPieces(d, p);
            arrived[d.idx][p] = nextTick(d);
            ownArrival[d.idx].erase(p);
        }
        if (d.down || !d.dev || mode < 2) {
            if (mode < 2) ++nHydrateKilled;
            return;
        }
        if (!(hydrated.refused.empty() && !hydrated.held)) return;
        syncClean(d);
        if (d.down || !d.dev) return;
        if (hydrated.waiting != 0 || hydrated.failed != 0 || hydrated.noRoom != 0 || hydrated.nameClashTotal != 0 || hydrated.busyTotal != 0) return;  // (not all of it could be done: not judged)
        // (a plant targets only what checkHydrateAll will judge: a computer that has not read every batch, or a path the drive lacks or this computer leaves out, is skipped
        // there, and the flipped or removed file would then be found by another check first)
        std::set<std::string> judged;
        if ((opt.plant == "hydrate-all" || opt.plant == "hydrate-all-missing") && !plantFired && !skipped("hydrate-all") && readsWholeDrive(d)) {
            DriveState pds;
            readAll(pds);
            const State pdrive = pds.state();
            for (const std::string &p : ask)
                if (pdrive.files.count(p) && !isLeft(d, p)) judged.insert(p);
        }
        if (opt.plant == "hydrate-all" && !plantFired) {  // the program's file has other bytes than the drive's
            for (const std::string &p : ask) {
                Bytes b = readFile(d.root / p);
                if (!judged.count(p) || b.empty() || fileFacts(d.root / p).kind != FileFacts::File) continue;
                b[0] ^= 1;
                std::ofstream o(d.root / p, std::ios::binary | std::ios::trunc);
                o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
                plantFired = true;
                log(~0u, "-- planted for hydrate-all: one byte of " + p + " flipped on " + d.name + " after it was brought");
                break;
            }
        } else if (opt.plant == "hydrate-all-missing" && !plantFired) {  // the file the program said it brought is not there
            std::error_code pec;
            for (const std::string &p : ask)
                if (judged.count(p) && fileFacts(d.root / p).kind == FileFacts::File && fs::remove(d.root / p, pec)) {
                    plantFired = true;
                    log(~0u, "-- planted for hydrate-all: " + p + " removed from " + d.name + " after it was brought");
                    break;
                }
        }
        if (all) ++nHydrateAll;
        checkHydrateAll(d, ask, all);
    }
    // ---- online-only S4e: `retire-identity`, `block-folder`, `unsure-delete`, and check 6 (unsure-period). The last batch of a computer, a Free nobody
    // else has read, is damaged, and its state folder from just before the free is put back (a snapshot that never saw it and lists the file): the program
    // retires its identity, the unsure marker is written, and the freed file must not be deleted (check 5 judges that at once). With `block-folder` the
    // folder of a freed file is denied during the first walk: the marker stays pending on it, a delete elsewhere (`unsure-delete`) goes out at once, and
    // when the folder reads again the file is swept, never deleted. Check 6: the marker is gone once every blocked folder was walked.
    uint64_t nRetire = 0, nBlockFolder = 0, nUnsureDelete = 0, nUnsureEnded = 0;
    void retireIdentityStep(Dev &d) {
        uint64_t seq = 0;
        if (!freeAllowed(d) || d.indexDeleted) return;
        if (!lastIsFreeBatch(d, seq)) {  // a complete free first (the step is rare otherwise: it needs a Free as the newest own batch)
            forceStage = 3;
            freeStep(d);
            forceStage = -1;
            if (!lastIsFreeBatch(d, seq)) return;
        }
        const DeviceId id = d.freeId;
        if (othersHaveRead(d, id, seq)) return;
        if (d.dev && !(d.dev->id() == id)) return;
        const fs::path backup = opt.dir / d.name / "prefree";
        if (readFile(backup / "device") != readFile(d.state / "device")) return;  // (another identity since: the old state folder must not come back)
        // A freed path of this computer under a folder with another file in it, for the block.
        std::string blockedDir;
        if (chance(50)) {
            auto log = freedLog.find(d.idx);
            if (log != freedLog.end())
                for (const auto &kv : log->second)
                    if (!parentOf(kv.first).empty() && !isLeft(d, kv.first.substr(0, kv.first.find('/')))) { blockedDir = kv.first.substr(0, kv.first.find('/')); break; }
        }
        d.dev.reset();
        d.checkKnown = true;
        // A gap, not a damaged object (the sim's own reads refuse a damaged journal): the Free batch is gone and a later batch of the same computer, with a
        // Free of a path nobody has, stands after it. Readers stop at the gap; the program's gap test finds it.
        mem.objects.erase(journalKey(id, seq));
        {
            JournalReader reader(truth, cr());
            uint64_t lamport = 0;
            for (const DeviceId &x : reader.devices().value) {
                if (junkIds.count(x)) continue;
                for (const Batch &b : reader.readAfter(x, 0).value) lamport = std::max(lamport, b.lamport);
            }
            JournalWriter w(*d.store, id, d.name, seq + 1, lamport, cr());
            if (!w.append({}, kClockBase + int64_t(step) * 1000, {}, {FreeRecord{"zz-no-such-path"}}).ok()) fail("unsure-period", "", "the simulator could not write the later batch", 1u << d.idx);
        }
        ++truthEpoch;
        auto lower = [&](std::map<DeviceId, uint64_t> &m) { auto it = m.find(id); if (it != m.end() && it->second >= seq) it->second = seq - 1; };
        lower(lostDeleteSeq);
        lower(vanishSeq);
        lower(offSeq);
        d.lostFreeBatch = true;
        d.lastFreeSeq = 0;
        std::error_code ec;
        fs::remove_all(d.state, ec); d.entries.clear(); d.away.clear(); d.entriesBlind = true;
        copyDir(backup, d.state);
        d.stateLost = true;
        ++nRetire;
        logDev(d, "its last batch (a Free) is gone behind a later one and its state folder from just before the free is put back (retire-identity)");
        if (!blockedDir.empty() && fileFacts(d.root / blockedDir).kind == FileFacts::Folder) {
            const auto open = fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec | fs::perms::others_read | fs::perms::others_exec;
            fs::permissions(d.root / blockedDir, fs::perms::none, ec);
            std::error_code probe;
            fs::directory_iterator test(d.root / blockedDir, probe);
            if (probe) {  // denied for real (a program that ignores permissions is not tested here)
                ++nBlockFolder;
                logDev(d, "the folder " + blockedDir + " is denied during the first walk (block-folder)");
                net(d, 's', Fault::None);
                if (!d.dev) makeDevice(d);
                if (d.dev && !d.down) {
                    { const auto pr = d.dev->publish(); if (pr.ok() && !pr.value.held && !pr.value.paused) dropAway(d); noteEntries(d); }
                    if (!d.dev->held() && fileFacts(d.state / "unsure").kind != FileFacts::File)
                        fail("unsure-period", blockedDir, "unsure-period: " + d.name + " retired its identity, and the folder " + blockedDir + " is denied, but no unsure marker stands", 1u << d.idx);
                    // unsure-delete: a published file elsewhere that a person deletes goes out as a Delete at once, never swept.
                    DriveState ds;
                    readAll(ds);
                    const State drive = ds.state();
                    std::vector<std::string> others;
                    for (const auto &kv : drive.files)
                        if (!under(kv.first, blockedDir) && d.ledger.count(kv.first) == 0 && !isTempName(kv.first) && !isLeft(d, kv.first) && !kv.second.conflictCopy && fileFacts(d.root / kv.first).kind == FileFacts::File &&
                            !freedLog[d.idx].count(kv.first) && keyOfBytes(readFile(d.root / kv.first)) == keyOfRecipe(kv.second.recipe()))  // (the disk holds the drive's version: a delete of an older one rightly loses to a newer put)
                            others.push_back(kv.first);
                    if (!others.empty() && !d.dev->held()) {
                        const std::string p = pick(others);
                        const auto was = filesAt(d, p);
                        fs::remove(d.root / p, ec);
                        ledgerErase(d, p);
                        logUserDeleted(d, was, "delete");
                        logDev(d, "deletes " + p + " while the unsure marker stands (unsure-delete)");
                        ++nUnsureDelete;
                        { const auto pr = d.dev->publish(); if (pr.ok() && !pr.value.held && !pr.value.paused) dropAway(d); noteEntries(d); }
                        DriveState after;
                        readAll(after);
                        if (!d.dev->held() && after.state().files.count(p) && fileFacts(d.state / "unsure").kind == FileFacts::File && !skipped("unsure-period"))
                            fail("unsure-period", p, "unsure-period: " + p + " is outside every blocked folder and a person deleted it on " + d.name + " while the unsure marker stood, but the drive still has it after a walk", 1u << d.idx);
                    }
                }
            }
            fs::permissions(d.root / blockedDir, open, ec);
        }
        if (step % 3 == 0 && d.dev && !d.down && !d.offline) {  // power is lost between the sweep's Free batch and the marker's update (no random number is drawn)
            d.cutHook = "afterSweepBatch";
            d.cutCount = 1;
            logDev(d, "the next walk loses power after its sweep batch (afterSweepBatch)");
        }
        afterLoss(d);
        if (d.dev && !d.down && !d.offline && !d.dev->held() && fileFacts(d.state / "unsure").kind == FileFacts::File && !skipped("unsure-period")) {
            afterLoss(d);  // (one more pass: a walk that was cut short by a fault or a pause is not the engine's fault)
            if (fileFacts(d.state / "unsure").kind == FileFacts::File && !d.dev->held())
                fail("unsure-period", "", "unsure-period: " + d.name + " walked every folder twice after its identity was retired, and the unsure marker still stands", 1u << d.idx);
        }
        ++nUnsureEnded;
    }
    // ---- online-only S5b: folder renames other computers made, followed by this computer's policy (design 7). The simulator's MODEL of the
    // follow, kept apart from the engine: `renameLog` holds every folder rename a person made (computer, old and new name). When the engine's
    // hook says a followed rename wrote the policy file, the rules are moved here the way the design says (the rule at the old folder and the
    // ones below it, the old folder being the topmost one with no file left, C4's keep rule) and the engine's file must be exactly that.
    struct RenameLogged { int dev; std::string from, to; bool lastFile = false; };   // lastFile: a plain move of a folder's last file (a rename only to a computer that knew nothing else under `to`)
    struct TakenOut { int dev; std::string path, key; };
    std::vector<TakenOut> restoreTakenOut;     // files a restore of the drive took out (newer than its moment): path and bytes, for the restores that put them back elsewhere
    std::vector<RenameLogged> renameLog;
    std::set<int> renameFollowedBy;           // computers whose policy followed at least one rename
    std::vector<std::string> renameBad;       // what check rename-no-false-pair found wrong (judged at the next check)
    uint64_t nRenameLogged = 0, nRenameFollowed = 0, nRenameStep = 0, nRenameNegative = 0;
    static bool samePolicy(const Policy &a, const Policy &b) { return a.defaultRule == b.defaultRule && a.byFolder == b.byFolder; }
    static Policy fromEngine(const FolderPolicy &f) {
        Policy p;
        p.defaultRule = f.defaultRule == FolderRule::Keep ? Rule::Keep : Rule::Off;
        for (const auto &kv : f.byFolder) p.byFolder[kv.first] = kv.second == FolderRule::Keep ? Rule::Keep : Rule::Off;
        return p;
    }
    // The policy after the folder `from` became `to` on another computer: nothing if `to` has a rule of its own (a rule at `to`, or above it where
    // `from` is not under it too); else the rules at and below `from` move to `to` (stay as well when this computer still holds something under
    // `from`, `keepOld`); a folder whose only rule is the one above it that arrives where the other rule applies gets its own rule there (C4,
    // and its mirror: off where this computer keeps things).
    static Policy modelFollow(const Policy &m, const std::string &from, const std::string &to, bool keepOld = false) {
        Policy p = m;
        if (m.byFolder.count(to)) return p;
        for (std::string f = parentOf(to); !f.empty(); f = parentOf(f))
            if (m.byFolder.count(f) && f != from && !under(from, f)) return p;
        const bool own = m.byFolder.count(from) != 0;
        const Rule effFrom = ruleOf(m, from, true), effTo = ruleOf(m, to, true);
        for (const auto &kv : m.byFolder)
            if (kv.first == from || under(kv.first, from)) {
                if (!keepOld) p.byFolder.erase(kv.first);
                p.byFolder.emplace(to + kv.first.substr(from.size()), kv.second);
            }
        if (!own && effFrom != effTo) p.byFolder[to] = effFrom;
        return p;
    }
    // Does this computer still hold something under `from` that the rename did not carry (the drive has nothing at `to` for it): a file on its disk,
    // a version of its own not published yet (the ledger), or a file it freed (the freed log)?
    bool heldBeyondRename(Dev &d, const std::string &from, const std::string &to, const State &drive) {
        const auto uncarried = [&](const std::string &path) { return under(path, from) && !drive.files.count(to + path.substr(from.size())); };
        for (const auto &kv : scan(d.root))
            if (!kv.second.dir && uncarried(kv.first)) return true;
        for (const auto &kv : d.ledger)
            if (uncarried(kv.first)) return true;
        auto log = freedLog.find(d.idx);
        if (log != freedLog.end())
            for (const auto &kv : log->second)
                if (uncarried(kv.first)) return true;
        return false;
    }
    // Every way the engine may have named the pair for a rename of `from` to `to`: the folder itself, and each folder above it that held
    // nothing else on the drive (the same ending of both names), deepest first.
    static std::vector<std::pair<std::string, std::string>> renameShapes(std::string from, std::string to) {
        std::vector<std::pair<std::string, std::string>> out{{from, to}};
        while (!parentOf(from).empty() && !parentOf(to).empty() && leafOf(from) == leafOf(to)) {
            from = parentOf(from);
            to = parentOf(to);
            out.push_back({from, to});
        }
        return out;
    }
    // A rule differs from `a` to `b` at a folder: does `engine` have it as `b` does?
    static bool followsChange(const Policy &a, const Policy &b, const Policy &engine) {
        std::set<std::string> keys;
        for (const auto &kv : a.byFolder) keys.insert(kv.first);
        for (const auto &kv : b.byFolder) keys.insert(kv.first);
        for (const std::string &k : keys) {
            const auto x = a.byFolder.find(k), y = b.byFolder.find(k), z = engine.byFolder.find(k);
            const bool changed = (x == a.byFolder.end()) != (y == b.byFolder.end()) || (x != a.byFolder.end() && x->second != y->second);
            if (!changed) continue;
            if ((y == b.byFolder.end()) != (z == engine.byFolder.end()) || (y != b.byFolder.end() && y->second != z->second)) return false;
        }
        return true;
    }
    // The engine wrote `engine` as the policy of `d` for followed renames. True (and the mirror moved) if logged renames of other computers
    // explain exactly that; false (and a note for check rename-no-false-pair) if not.
    // (A rename that moves the rules to exactly what the engine wrote is the one that explains it: when the first rename that fits a rule leaves another rule behind,
    // the search is made again taking only a rename whose result is the engine's file.)
    bool explainRulePair(Dev &d, const Policy &engine) {
        Policy m;
        size_t used = 0;
        bool found = explainRulePairBy(d, engine, false, m, used) || explainRulePairBy(d, engine, true, m, used);
        if (!found) {
            std::string was, now, logged;
            for (const auto &kv : d.policy.byFolder) was += " " + std::string(kv.second == Rule::Keep ? "keep " : "off ") + kv.first;
            for (const auto &kv : engine.byFolder) now += " " + std::string(kv.second == Rule::Keep ? "keep " : "off ") + kv.first;
            for (const RenameLogged &e : renameLog) logged += " [" + std::to_string(e.dev) + ": " + e.from + " > " + e.to + "]";
            renameBad.push_back(d.name + " wrote a folder policy for a followed rename that no rename of another computer explains (" + std::to_string(renameLog.size()) + " logged). Model before:" + was + " | engine wrote:" + now + " | log:" + logged);
            return false;
        }
        d.policy = m;
        if (used) renameFollowedBy.insert(d.idx);
        nRenameFollowed += used;
        return true;
    }
    bool explainRulePairBy(Dev &d, const Policy &engine, bool exactOnly, Policy &m, size_t &used) {
        m = d.policy;
        used = 0;
        bool haveDrive = false, haveKnown = false;
        State drive, known;
        // Two passes over the log: the folders named by the renames themselves first, and only then the guessed inner folders (a guess made early
        // could take the place of the rename that really explains the same rule).
        for (int pass = 0; pass < 2; ++pass)
        for (size_t i = 0; i < renameLog.size(); ++i) {
            const RenameLogged &e = renameLog[i];
            if (e.dev == d.idx) continue;
            if (e.lastFile) {   // the engine pairs a one-file move only when it knows no other file under the new folder: what this computer has read of the drive says so
                if (!haveKnown) { known = driveKnownBy(d); haveKnown = true; }
                size_t under_n = 0;
                for (auto it = known.files.lower_bound(e.to + "/"); it != known.files.end() && under(it->first, e.to); ++it) ++under_n;
                if (under_n != 1) continue;
            }
            // The renames of one computer that a pair can join: a folder renamed and, soon after, the folder around it renamed (the pair is
            // the first old name and the last new one).
            std::vector<std::pair<std::string, std::string>> cands{{e.from, e.to}};
            std::pair<std::string, std::string> cur{e.from, e.to};
            for (size_t j = i; j-- > 0 && i - j <= 8;) {
                const RenameLogged &x = renameLog[j];
                if (x.dev != e.dev) continue;
                if (x.to != cur.first && !under(x.to, cur.first)) continue;
                cur = {x.from, cur.second + x.to.substr(cur.first.size())};
                cands.push_back(cur);
            }
            // The other order: a folder renamed and, soon after, a folder inside its new place renamed (d2 to m2, then m2/d1 to m2/s0): the pair
            // the engine names is the folder as it was inside the old name, to the last new name (d2/d1 to m2/s0). Tried before the plain rename.
            for (size_t j = i; j-- > 0 && i - j <= 8;) {
                const RenameLogged &x = renameLog[j];
                if (x.dev != e.dev || !under(e.from, x.to)) continue;
                cands.insert(cands.begin(), {x.from + e.from.substr(x.to.size()), e.to});
            }
            // One rename can leave several pairs (each inner folder that left while other files stayed): each is taken in turn.
            for (int again = 0, took = 1; took && again < 16; ++again) {
            took = 0;
            for (const auto &c : cands) {
                auto shapes = renameShapes(c.first, c.second);
                // A folder inside the renamed one that left it while other files stayed behind (another computer's files that this one had not
                // seen move): the pair is named for that inner folder, and the engine's new rule says which.
                if (pass == 1)
                for (const auto &kv : engine.byFolder)
                    if (!m.byFolder.count(kv.first) && under(kv.first, c.second)) shapes.push_back({c.first + kv.first.substr(c.second.size()), kv.first});
                for (const auto &shape : shapes) {
                    if (!haveDrive) {
                        DriveState ds;
                        readAll(ds);
                        drive = ds.state();
                        haveDrive = true;
                    }
                    const bool held = heldBeyondRename(d, shape.first, shape.second, drive);
                    const Policy t = modelFollow(m, shape.first, shape.second, held);
                    if (samePolicy(t, m) || !followsChange(m, t, engine) || (exactOnly && !samePolicy(t, engine))) continue;
                    m = t;
                    ++used;
                    took = 1;
                    break;
                }
                if (took) break;
            }
            }
        }
        return samePolicy(m, engine);
    }
    // ---- online-only S5c: the folder a person renames on THIS computer (design 7, R7-5; plan C1-C3). The simulator's own model, worked out from its own
    // record of the computer (`entries`, the disk as it is now, its faults, the drive's files and the policy mirror), never from the engine and never from
    // `renameLog`: it holds for any way a folder's files leave one name and arrive under another (a folder renamed, or deleted and written again by the
    // same names). The rule: O is the topmost folder of a file that has gone that is no longer on the disk; N is a folder along the path of a put (or of an
    // unreadable name), from the topmost folder under which the drive has no file down to the put's own folder, whose relative path matches a gone
    // file's under O. The rules at and below O follow to N (the rules of another computer's rename move the same way: modelFollow) when
    //  - the evidence is strong: at least one put has the bytes of the gone file at the same relative path, at least half of O's gone files came back so,
    //    every name under N is one of them, this computer has no record under N, and nothing under N is left out; or
    //  - O is kept and N would be off (the person's kept folder never turns off by a rename, even with a name that could not be read).
    // O's own rules stay beside N's when the drive or this computer holds a file under O that the rename did not carry (C3). Nothing is written for a
    // folder that has a rule of its own (N follows its place, C2). Pairs are taken by N, then by O, each seeing what the earlier ones wrote.
    static bool ownDbg() { const char *e = getenv("JD_OWNDBG"); return e && *e; }
    struct OutOfDevice {  // the model looks at the disk as the person does, not through the faults of the system
        Sim &s;
        bool was;
        explicit OutOfDevice(Sim &sim) : s(sim), was(sim.inDevice) { s.inDevice = false; }
        ~OutOfDevice() { s.inDevice = was; }
    };
    struct OwnWalk {
        std::set<std::string> files, dirs, seenOther, blocked, leftNames, skipped;
        std::map<std::string, std::string> puts;  // path -> content key
    };
    OwnWalk modelWalk(Dev &d, const std::map<std::string, std::string> &E) {
        OwnWalk w;
        std::vector<std::string> pending{std::string()};
        while (!pending.empty()) {
            const std::string rel = pending.back();
            pending.pop_back();
            std::error_code ec;
            std::vector<fs::path> kids;
            for (fs::directory_iterator it(rel.empty() ? d.root : d.root / rel, ec), end; !ec && it != end; it.increment(ec)) kids.push_back(it->path());
            std::sort(kids.begin(), kids.end());
            size_t children = 0;
            bool broke = false;
            for (size_t i = 0; i < kids.size(); ++i) {
                if (rel == d.brokeRel && d.brokeK >= 0 && int(i) == d.brokeK) { broke = true; break; }
                const std::string name = kids[i].filename().u8string();
                const std::string childRel = join(rel, name);
                if (name.compare(0, 4, ".jd-") == 0) continue;
                if (!d.left.empty() && d.left.matches(name)) { ++children; w.leftNames.insert(childRel); continue; }
                if (pathFault(childRel) != PathFault::None) continue;
                if (d.refused.count(childRel)) { w.seenOther.insert(childRel); w.blocked.insert(childRel); continue; }
                const FileFacts f = fileFacts(kids[i]);
                if (f.kind == FileFacts::Folder) { ++children; w.dirs.insert(childRel); pending.push_back(childRel); continue; }
                if (f.kind != FileFacts::File) continue;
                ++children;
                w.files.insert(childRel);
                const auto known = E.find(childRel);
                const std::string key = known != E.end() && !d.ledger.count(childRel) ? known->second : std::string();
                if (!key.empty() && keyOfBytes(readFile(kids[i])) == key) continue;  // the record's own bytes: nothing to put
                if (d.unreadable.count(childRel)) { w.skipped.insert(childRel); continue; }
                w.puts[childRel] = keyOfBytes(readFile(kids[i]));
            }
            if (broke) w.blocked.insert(rel);
            (void)children;
        }
        return w;
    }
    // What a computer whose state was lost or put back still holds: what its own journal says it saved and did not remove.
    std::map<std::string, std::string> ownJournalEntries(Dev &d) {
        std::map<std::string, std::string> out;
        JournalReader reader(truth, cr());
        std::vector<DeviceId> ids = d.priorIds;
        ids.push_back(d.id);
        for (const DeviceId &id : ids)
            for (const Batch &b : reader.readAfter(id, 0).value) {
                for (const Change &c : b.changes) {
                    if (c.kind == Change::Put) out[c.path] = keyOfRecipe(c.recipe);
                    else out.erase(c.path);
                }
                for (const FreeRecord &f : b.freed) out.erase(f.path);
            }
        return out;
    }
    // A publish that finished handled every name that was gone, but the ones its walk did not look at: a Delete is journaled for a name the drive holds, and the
    // record of a name the drive does not hold (or holds as another version) is dropped without one. A name left out, one the system would not describe, and one
    // under a folder whose listing broke off stay in the record.
    void dropAway(Dev &d) {
        for (auto it = d.away.begin(); it != d.away.end();) {
            const std::string &p = it->first;
            bool skipped = isLeft(d, p) || d.refused.count(p) != 0;
            if (!skipped && d.brokeK >= 0 && (d.brokeRel.empty() || p == d.brokeRel || under(p, d.brokeRel))) skipped = true;
            it = skipped ? std::next(it) : d.away.erase(it);
        }
    }
    // How many Deletes of each path this computer's own journal holds (under every id it has had).
    std::map<std::string, size_t> ownDeleteCounts(Dev &d) {
        std::map<std::string, size_t> out;
        JournalReader reader(truth, cr());
        std::vector<DeviceId> ids = d.priorIds;
        ids.push_back(d.id);
        for (const DeviceId &id : ids)
            for (const Batch &b : reader.readAfter(id, 0).value)
                for (const Change &c : b.changes)
                    if (c.kind != Change::Put) ++out[c.path];
        return out;
    }
    Policy modelOwnRename(Dev &d, const State &drive, const Policy &before) {
        Policy next = before;
        if (!d.onCapable || !d.folderChoice || !d.policySet || d.policyRotted) return next;
        const std::map<std::string, std::string> E = d.entriesBlind ? ownJournalEntries(d) : d.entries;
        if (E.empty()) return next;
        {   // (cheap first: nothing is gone while every recorded file is a file of the disk)
            bool any = false;
            for (const auto &kv : E)
                if (fileFacts(d.root / kv.first).kind != FileFacts::File) { any = true; break; }
            if (!any) return next;
        }
        const OwnWalk w = modelWalk(d, E);
        if (ownDbg()) {
            std::string e;
            for (const auto &kv : E) e += " " + kv.first;
            fprintf(stderr, "OWNDBG entries:%s\n", e.c_str());
            std::string dr;
            for (const auto &kv : drive.files) dr += " " + kv.first;
            fprintf(stderr, "OWNDBG drive:%s\n", dr.c_str());
        }
        if (w.puts.empty() && w.skipped.empty()) return next;
        const auto isBlocked = [&](const std::string &p) {
            for (const std::string &b : w.blocked)
                if (b.empty() || p == b || under(p, b)) return true;
            return false;
        };
        std::map<std::string, std::string> gone;  // path -> the key this computer's record had
        for (const auto &kv : E)
            if (!w.files.count(kv.first) && !w.seenOther.count(kv.first) && !isLeft(d, kv.first) && !isBlocked(kv.first)) gone.emplace(kv.first, kv.second);
        if (fileFacts(d.state / "unsure").kind == FileFacts::File) {  // (under the unsure marker a freed file that is not there is swept: it counts as gone)
            const auto fl = freedLog.find(d.idx);
            if (fl != freedLog.end())
                for (const auto &kv : fl->second)
                    if (!w.files.count(kv.first) && !w.seenOther.count(kv.first) && !isLeft(d, kv.first) && !isBlocked(kv.first)) gone.emplace(kv.first, kv.second.key);
        }
        if (ownDbg()) {
            std::string g, pu;
            for (const auto &kv : gone) g += " " + kv.first;
            for (const auto &kv : w.puts) pu += " " + kv.first;
            fprintf(stderr, "OWNDBG model: gone:%s\n puts:%s\n", g.c_str(), pu.c_str());
            std::string r;
            for (const auto &kv : d.refused) r += " " + kv.first;
            for (const auto &kv : d.ledger) r += " L:" + kv.first;
            fprintf(stderr, " refused/ledger:%s blocked:%d\n", r.c_str(), int(w.blocked.size()));
            for (const auto &kv : w.puts) if (kv.first.find("m1/private-a.txt") != std::string::npos) fprintf(stderr, " a.txt key %s entry %s drivehas=%d\n", kv.second.c_str(), E.count(kv.first) ? E.at(kv.first).c_str() : "-", int(drive.files.count(kv.first)));
        }
        if (gone.empty()) return next;
        const auto topGone = [&](const std::string &file) {
            std::string top;
            for (std::string f = parentOf(file); !f.empty() && !w.dirs.count(f); f = parentOf(f)) top = f;
            return top;
        };
        std::map<std::string, std::map<std::string, std::string>> goneByO;
        std::map<std::string, std::set<std::string>> osOfRel;
        for (const auto &kv : gone) {
            const std::string o = topGone(kv.first);
            if (o.empty()) continue;
            const std::string rel = kv.first.substr(o.size() + 1);
            goneByO[o][rel] = kv.second;
            osOfRel[rel].insert(o);
        }
        if (goneByO.empty()) return next;
        const auto driveHasUnder = [&](const std::string &f) {
            auto it = drive.files.lower_bound(f + "/");
            return it != drive.files.end() && under(it->first, f);
        };
        struct Arrival { std::string rel, key; bool real; };
        std::map<std::string, std::vector<Arrival>> arrivals;  // N -> what came under it
        const auto arrive = [&](const std::string &path, const std::string &key, bool real) {
            std::vector<std::string> chain;  // the folders above the path, topmost first
            for (std::string f = parentOf(path); !f.empty(); f = parentOf(f)) chain.insert(chain.begin(), f);
            size_t from = chain.size();
            for (size_t i = 0; i < chain.size(); ++i)
                if (!driveHasUnder(chain[i])) { from = i; break; }
            for (size_t i = from; i < chain.size(); ++i) arrivals[chain[i]].push_back({path.substr(chain[i].size() + 1), key, real});
        };
        for (const auto &kv : w.puts) arrive(kv.first, kv.second, true);
        for (const std::string &p : w.skipped) arrive(p, std::string(), false);
        size_t pairs = 0;
        std::set<std::string> pairedO, pairedN;  // an old folder is paired once, with the topmost (and, among unrelated ones, first by name) new folder that takes it
        for (const auto &an : arrivals) {
            const std::string &n = an.first;
            bool inside = false;
            for (const std::string &q : pairedN) inside = inside || n == q || under(n, q);
            if (inside) continue;
            size_t recorded = 0;
            for (const auto &e : E) if (under(e.first, n)) ++recorded;
            bool stranger = false;  // a name left out under N
            for (const std::string &l : w.leftNames) if (l == n || under(l, n)) stranger = true;
            std::set<std::string> os;
            for (const Arrival &a : an.second) {
                const auto at = osOfRel.find(a.rel);
                if (at != osOfRel.end()) os.insert(at->second.begin(), at->second.end());
            }
            for (const std::string &o : os) {
                if (o == n || under(n, o) || under(o, n) || pairedO.count(o)) continue;
                if (++pairs > 1000) break;
                const auto &lost = goneByO[o];
                size_t byPath = 0, byBytes = 0;
                for (const Arrival &a : an.second) {
                    const auto g = lost.find(a.rel);
                    if (g == lost.end()) continue;
                    ++byPath;
                    if (a.real && a.key == g->second) ++byBytes;
                }
                if (ownDbg()) fprintf(stderr, "OWNDBG pair o=%s n=%s byPath=%zu byBytes=%zu arrivals=%zu lost=%zu recorded=%zu stranger=%d\n", o.c_str(), n.c_str(), byPath, byBytes, an.second.size(), lost.size(), recorded, int(stranger));
                if (byPath == 0) continue;
                const bool strong = byBytes >= 1 && 2 * byBytes >= lost.size() && byPath == an.second.size() && recorded == 0 && !stranger;
                const bool keepFollows = ruleOf(next, o, true) == Rule::Keep && ruleOf(next, n, true) == Rule::Off;
                if (!strong && !keepFollows) continue;
                bool keepOld = false;
                for (auto it = drive.files.lower_bound(o + "/"); !keepOld && it != drive.files.end() && under(it->first, o); ++it) keepOld = !gone.count(it->first);
                for (auto it = E.lower_bound(o + "/"); !keepOld && it != E.end() && under(it->first, o); ++it) keepOld = !gone.count(it->first);
                if (ownDbg()) {
                    std::string why;
                    for (auto it = drive.files.lower_bound(o + "/"); it != drive.files.end() && under(it->first, o); ++it) if (!gone.count(it->first)) why += " drive:" + it->first;
                    for (auto it = E.lower_bound(o + "/"); it != E.end() && under(it->first, o); ++it) if (!gone.count(it->first)) why += " entry:" + it->first;
                    fprintf(stderr, "OWNDBG follow %s -> %s keepOld=%d%s\n", o.c_str(), n.c_str(), int(keepOld), why.c_str());
                }
                next = modelFollow(next, o, n, keepOld);
                pairedO.insert(o);
                pairedN.insert(n);
            }
        }
        return next;
    }
    std::vector<std::string> ownBad;      // what check own-rename-keeps (7b) found wrong
    std::set<int> ownRenamedBy, moveOnlineBy;           // computers whose policy was written for a rename they made themselves
    uint64_t nOwnRule = 0, nOwnRuleStep = 0, nOwnPredicted = 0;
    State driveNow() {
        DriveState ds;
        readAll(ds);
        return ds.state();
    }
    // The drive as a computer knows it: its own journals whole, the others' up to the last batch it has read (a publish does not read the news first).
    State driveKnownBy(Dev &d) {
        if (!d.dev) return driveNow();
        JournalReader reader(truth, cr());
        DriveState ds;
        auto ids = reader.devices();
        if (!ids.ok()) return driveNow();
        for (const DeviceId &id : ids.value) {
            if (junkIds.count(id)) continue;
            uint64_t known = 0;
            const bool mine = id == d.dev->id() || std::find(d.priorIds.begin(), d.priorIds.end(), id) != d.priorIds.end();
            if (!mine && (!d.dev->knownSequence(id, known) || known == 0)) continue;
            auto got = reader.readAfter(id, 0, mine ? SIZE_MAX : size_t(known));
            if (!got.ok()) return driveNow();
            for (Batch &b : got.value) ds.addBatch(std::move(b));
        }
        return ds.state();
    }
    // The drive as the walk of a publish has it when it looks for a rename of its own: before the walk, the engine reads every computer's journal on from the last batch it has
    // (refresh, new computers too). What it reads is what the bucket really holds: the batches a bit flip hides (and the ones after them) and a gap stop that journal. So: the batches
    // the computer has read, then the rest as the bucket shows them (`mem`, not `truth`, which keeps the unflipped bytes). Its own journals are whole.
    State driveAtWalk(Dev &d) {
        if (!d.dev) return driveNow();
        JournalReader reader(truth, cr()), raw(mem, cr());
        DriveState ds;
        auto ids = reader.devices();
        if (!ids.ok()) return driveNow();
        for (const DeviceId &id : ids.value) {
            if (junkIds.count(id)) continue;
            uint64_t known = 0;
            const bool mine = id == d.dev->id() || std::find(d.priorIds.begin(), d.priorIds.end(), id) != d.priorIds.end();
            if (mine) {
                auto got = reader.readAfter(id, 0);
                if (!got.ok()) return driveNow();
                for (Batch &b : got.value) ds.addBatch(std::move(b));
                continue;
            }
            if (!d.dev->knownSequence(id, known)) known = 0;
            if (known > 0) {
                auto got = reader.readAfter(id, 0, size_t(known));
                if (!got.ok()) return driveNow();
                for (Batch &b : got.value) ds.addBatch(std::move(b));
            }
            auto more = raw.readAfter(id, known);  // (a damaged or missing batch ends it: the value holds the good ones before)
            for (Batch &b : more.value) ds.addBatch(std::move(b));
        }
        return ds.state();
    }
    // The engine says it wrote this computer's policy for a rename of its own.
    void onOwnRulePair(Dev &d) {
        OutOfDevice out(*this);
        FolderPolicy f;
        if (!d.onCapable || !d.folderChoice || d.policyRotted) {
            renameBad.push_back(d.name + " edited its folder policy for a rename of its own" + (d.folderChoice ? " with its policy lost" : " with the option off") + ": no rename of another computer explains it");
            return;
        }
        if (!FolderPolicy::decode(readFile(d.state / "policy"), f)) { ownBad.push_back(d.name + " wrote a policy file for its own rename that does not decode"); return; }
        const Policy engine = fromEngine(f);
        if (ownDbg()) {
            std::string was, now;
            for (const auto &kv : d.policy.byFolder) was += " " + std::string(kv.second == Rule::Keep ? "keep " : "off ") + kv.first;
            for (const auto &kv : engine.byFolder) now += " " + std::string(kv.second == Rule::Keep ? "keep " : "off ") + kv.first;
            fprintf(stderr, "OWNDBG hook step %d policy(default %d):%s\n engine(default %d):%s\n", int(step), int(d.policy.defaultRule == Rule::Keep), was.c_str(), int(engine.defaultRule == Rule::Keep), now.c_str());
        }
        const Policy t = modelOwnRename(d, driveKnownBy(d), d.policy);
        ++nOwnRule;
        if (samePolicy(t, d.policy) && ownDbg()) {
            std::string e;
            for (const auto &kv : d.entries) e += " " + kv.first;
            std::string k;
            for (const auto &kv : scan(d.root)) k += " " + kv.first + (kv.second.dir ? "/" : "");
            { std::string oj; for (const auto &kv : ownJournalEntries(d)) oj += " " + kv.first; fprintf(stderr, "OWNDBG ownjournal:%s blind=%d\n", oj.c_str(), int(d.entriesBlind)); }
            fprintf(stderr, "OWNDBG entries:%s\n disk:%s\n unsure:%d left:%d\n", e.c_str(), k.c_str(), int(fileFacts(d.state / "unsure").kind == FileFacts::File), int(!d.left.empty()));
        }
        if (samePolicy(t, d.policy)) renameBad.push_back(d.name + " wrote a folder policy for a rename of its own that no rename explains: the model finds none (no rename of another computer explains it either)");
        else if (!samePolicy(t, engine)) {
            std::string was, now, mod;
            for (const auto &kv : d.policy.byFolder) was += " " + std::string(kv.second == Rule::Keep ? "keep " : "off ") + kv.first;
            for (const auto &kv : engine.byFolder) now += " " + std::string(kv.second == Rule::Keep ? "keep " : "off ") + kv.first;
            for (const auto &kv : t.byFolder) mod += " " + std::string(kv.second == Rule::Keep ? "keep " : "off ") + kv.first;
            ownBad.push_back(d.name + " wrote a folder policy for its own rename that is not what the model gives. Before:" + was + " | engine wrote:" + now + " | model:" + mod);
        }
        d.policy = t;
        ownRenamedBy.insert(d.idx);
    }
    // The entries of the model: the disk at the end of a network step, but for what the person changed and has not published.
    void noteEntries(Dev &d) {
        if (!d.onCapable) return;
        OutOfDevice out(*this);
        std::map<std::string, std::string> now;
        std::map<std::string, std::string> own;
        bool haveDrive = false, haveDriveState = false;
        std::map<std::string, std::string> driveFiles;
        for (const auto &kv : scanVisible(d)) {
            if (kv.second.dir || isTempName(kv.first)) continue;
            const auto old = d.entries.find(kv.first);
            if (d.unreadable.count(kv.first) || isLeft(d, kv.first)) continue;  // (a left-out name is never saved: the program has no record of it)
            const std::string key = keyOfBytes(readFile(d.root / kv.first));
            if (d.ledger.count(kv.first)) {
                // A version the person made that the program may or may not have saved: this computer's own journal holding these bytes at the name says it did (a
                // publish that skipped something keeps its ledger, and saves the rest).
                if (!haveDrive) { own = ownJournalEntries(d); haveDrive = true; }
                const auto fe = own.find(kv.first);
                if (fe != own.end()) now[kv.first] = fe->second;
                else if (old != d.entries.end()) now[kv.first] = old->second;
                continue;
            }
            if (old == d.entries.end() && !d.entriesBlind) {
                // A name the record did not have, with no unpublished version of the person's: bytes that came from the drive or that a publish saved under it
                // are recorded. A file the person renamed into place is not, until a publish has saved it (a publish cut short did not).
                if (!haveDrive) { own = ownJournalEntries(d); haveDrive = true; }
                const auto fe = own.find(kv.first);
                if (fe == own.end() || fe->second != key) {
                    if (!haveDriveState) { driveFiles.clear(); for (const auto &f : driveNow().files) driveFiles[f.first] = keyOfRecipe(f.second.recipe()); haveDriveState = true; }
                    const auto df = driveFiles.find(kv.first);
                    if (df == driveFiles.end() || df->second != key) continue;
                }
            }
            now[kv.first] = key;
        }
        if (!d.away.empty()) {  // what the person took away and the program has not yet journaled as deleted is still in its record
            const std::map<std::string, size_t> deletes = ownDeleteCounts(d);
            for (auto it = d.away.begin(); it != d.away.end();) {
                const auto n = deletes.find(it->first);
                if (now.count(it->first) || fileFacts(d.root / it->first).kind == FileFacts::File || (n != deletes.end() ? n->second : size_t(0)) > it->second.deletes) it = d.away.erase(it);
                else { now.emplace(it->first, it->second.key); ++it; }
            }
        }
        d.entries = std::move(now);
        d.entriesBlind = false;
    }
    void onRulePair(Dev &d) {
        FolderPolicy f;
        if (!d.onCapable || !d.folderChoice || d.policyRotted) {
            renameBad.push_back(d.name + " edited its folder policy for a followed rename" + (d.folderChoice ? " with its policy lost" : " with the option off"));
            return;
        }
        if (!FolderPolicy::decode(readFile(d.state / "policy"), f)) { renameBad.push_back(d.name + " wrote a policy file for a followed rename that does not decode"); return; }
        explainRulePair(d, fromEngine(f));
    }
    // `folder-rename` (S5b): a person renames a whole folder, the computer publishes it as it stands, and another computer reads it.
    Dev *otherOn(Dev &d, const std::string &ruledFor = std::string()) {
        if (devs.size() < 2) return nullptr;
        if (!ruledFor.empty())  // a computer with a rule at that folder reads first: it is the one that has something to move
            for (auto &op : devs)
                if (op->idx != d.idx && op->onCapable && op->folderChoice && !op->down && !op->offline && op->policySet && !op->policyRotted && op->policy.byFolder.count(ruledFor)) return op.get();
        for (size_t k = 1; k < devs.size(); ++k) {
            Dev &o = *devs[(size_t(d.idx) + k + size_t(step) % (devs.size() - 1)) % devs.size()];
            if (o.idx != d.idx && o.onCapable && !o.down && !o.offline) return &o;
        }
        return nullptr;
    }
    std::vector<std::string> visibleDirs(Dev &d) {
        std::vector<std::string> out;
        for (const auto &kv : scan(d.root))
            if (kv.second.dir && !isTempName(kv.first)) out.push_back(kv.first);
        return out;
    }
    void folderRenameStep(Dev &d) {
        if (d.down || d.offline || !d.onCapable) return;
        if (!d.dev) makeDevice(d);
        net(d, 'p', Fault::None);  // what is not published yet goes first: the drive holds the folder as it stands
        if (d.down || !d.dev) return;
        const auto dirs = visibleDirs(d);
        if (dirs.empty()) return;
        std::vector<std::string> ruled;  // folders another computer's policy has a rule for (so that a followed rename has something to move)
        for (const std::string &f : dirs)
            for (const auto &op : devs)
                if (op->idx != d.idx && op->onCapable && op->policySet && !op->policyRotted && op->policy.byFolder.count(f)) { ruled.push_back(f); break; }
        const std::string from = pick(!ruled.empty() && step % 2 == 0 ? ruled : dirs), to = join(parentOf(from), chance(50) ? nm("m" + std::to_string(rnd(3))) : leafOf(pick(folderNames)));
        if (to == from || under(to, from) || fileFacts(d.root / to).kind != FileFacts::Missing) return;
        const auto was = filesAt(d, from);
        if (was.empty()) return;
        std::error_code ec;
        fs::rename(d.root / from, d.root / to, ec);
        if (ec) return;
        ledgerMove(d, from, to);
        logUserDeleted(d, was, "folder-rename-away");
        logUserMoved(d, was, from, to);
        logDev(d, "renames folder " + from + " to " + to + " and publishes it (folder-rename)");
        renameLog.push_back({d.idx, from, to});
        ++nRenameLogged;
        ++nRenameStep;
        net(d, 'p', Fault::None);
        if (Dev *o = otherOn(d, from)) net(*o, 'g', Fault::None);
    }
    // `rename-negative` (S5b): changes that look a little like a rename and are not: files moved into a folder that has files, a delete beside a
    // put of the same bytes under another name, a copy and then a delete. No rule may move for any of them.
    uint64_t negSeq = 0;
    void renameNegativeStep(Dev &d) {
        if (d.down || d.offline || !d.onCapable) return;
        if (!d.dev) makeDevice(d);
        net(d, 'p', Fault::None);
        if (d.down || !d.dev) return;
        std::map<std::string, std::vector<std::string>> top;  // folder -> its files directly in it
        for (const auto &kv : scan(d.root))
            if (!kv.second.dir && !isTempName(kv.first) && !isCopyName(kv.first) && !parentOf(kv.first).empty()) top[parentOf(kv.first)].push_back(kv.first);
        if (top.empty()) return;
        std::vector<std::string> names;
        for (const auto &kv : top) names.push_back(kv.first);
        const uint64_t how = rnd(3);
        const std::string a = pick(names);
        std::error_code ec;
        auto remove = [&](const std::string &p) {
            const auto was = filesAt(d, p);
            fs::remove(d.root / p, ec);
            ledgerErase(d, p);
            logUserDeleted(d, was, "delete");
        };
        // (a publish that was skipped leaves the folder unpublished, and the next one then shows what follows as a rename: the step needs them on the drive)
        auto onDrive = [&](const std::vector<std::string> &paths) {
            DriveState now;
            readAll(now);
            const State st = now.state();
            for (const std::string &p : paths)
                if (!st.files.count(p)) return false;
            return true;
        };
        if (how == 0) {  // everything in `a` moves into another folder that has files of its own
            const std::string b = pick(names);
            if (a == b || !onDrive(top[a]) || !onDrive(top[b])) return;
            for (const std::string &p : top[a]) {
                const std::string q = join(b, leafOf(p));
                if (fileFacts(d.root / q).kind != FileFacts::Missing) continue;
                const auto was = filesAt(d, p);
                fs::rename(d.root / p, d.root / q, ec);
                if (ec) continue;
                ledgerMove(d, p, q);
                logUserDeleted(d, was, "move-away");
                logUserMoved(d, was, p, q);
            }
            logDev(d, "moves the files of " + a + " into " + b + " (rename-negative)");
        } else if (how == 1) {  // a delete, and the same bytes under another name
            const std::string p = pick(top[a]);
            const Bytes b = readFile(d.root / p);
            const std::string q = join(a, "neg-" + leafOf(p));
            if (fileFacts(d.root / q).kind != FileFacts::Missing) return;
            remove(p);
            if (!writeUser(d, q, b, false)) return;
            logDev(d, "deletes " + p + " and writes its bytes as " + q + " (rename-negative)");
        } else {  // a copy of the folder's files, published, and then the files are deleted
            const std::string n = join(parentOf(a), "cp" + std::to_string(++negSeq));
            if (fileFacts(d.root / n).kind != FileFacts::Missing) return;
            for (const std::string &p : top[a]) (void)writeUser(d, join(n, leafOf(p)), readFile(d.root / p), false);
            net(d, 'p', Fault::None);
            if (d.down || !d.dev) return;
            std::vector<std::string> copied;
            for (const std::string &p : top[a]) copied.push_back(join(n, leafOf(p)));
            if (!onDrive(copied)) return;  // the copy is not on the drive: deleting now would make the one batch look like a rename
            for (const std::string &p : top[a]) remove(p);
            logDev(d, "copies the files of " + a + " to " + n + ", publishes, and deletes the originals (rename-negative)");
        }
        ++nRenameNegative;
        net(d, 'p', Fault::None);
        if (Dev *o = otherOn(d)) net(*o, 'g', Fault::None);
    }
    // Checks 7a (rename-followed) and 8 (rename-no-false-pair), at a settle. 8: every policy write for a followed rename was explained by a
    // rename a person made on another computer. 7a: a computer that followed has exactly the policy the model gives it, key by key (the old
    // folder's rule is gone, the new one is there, the rules below moved), and not only rules that probe the same (check settings).
    void checkRenames() {
        Scope prof("checkRenames");
        if (!renameBad.empty()) fail("rename-no-false-pair", "", "rename-no-false-pair: " + renameBad.front(), ~0u);
        if (!ownBad.empty()) fail("own-rename-keeps", "", "own-rename-keeps: " + ownBad.front(), ~0u);
        for (int idx : ownRenamedBy) {  // 7b, the policy of a computer that renamed a folder itself is the rules its own rename gives, key by key
            Dev &d = *devs[size_t(idx)];
            if (!d.dev || !d.onCapable || !d.policySet || d.policyRotted) continue;
            if (!(d.dev->folderPolicy() == toEngine(d.policy)))
                fail("own-rename-keeps", "", "own-rename-keeps: " + d.name + " renamed a folder itself and its policy is not the rules the rename gives (" + std::to_string(d.dev->folderPolicy().byFolder.size()) + " rule lines, the model has " + std::to_string(d.policy.byFolder.size()) + ")", 1u << d.idx);
        }
        for (int idx : moveOnlineBy) {
            Dev &d = *devs[size_t(idx)];
            FolderPolicy f;
            if (!d.dev || !d.onCapable || !d.policySet || d.policyRotted || !FolderPolicy::decode(readFile(d.state / "policy"), f)) continue;
            if (!(f == toEngine(d.policy)))
                fail("move-online", "", "move-online: " + d.name + " renamed an online-only folder on the drive and its policy is not the rules the rename gives (" + std::to_string(f.byFolder.size()) + " rule lines, the model has " + std::to_string(d.policy.byFolder.size()) + ")", 1u << d.idx);
        }
        if (!keptBad.empty()) fail("own-rename-keeps", "", "own-rename-keeps: " + keptBad.front(), ~0u);
        for (int idx : renameFollowedBy) {
            Dev &d = *devs[size_t(idx)];
            if (!d.dev || !d.onCapable || !d.policySet || d.policyRotted) continue;
            if (!(d.dev->folderPolicy() == toEngine(d.policy)))
                fail("rename-followed", "", "rename-followed: " + d.name + " followed a folder rename and its policy is not the rules the rename gives (" + std::to_string(d.dev->folderPolicy().byFolder.size()) + " rule lines, the model has " + std::to_string(d.policy.byFolder.size()) + ")", 1u << d.idx);
        }
    }

    // ---- online-only S7a: "remove from the drive" (design 4.8, C9). A person picks online-only files of this computer and removes them from the drive;
    // the program journals a Delete of each, based on the version it listed. A person's act: check 1 is told (userDeleted, "delete-online"), and a freed
    // file removed so is no lost Free (check 5). Killed at the batch (before, after) now and then. Nothing here runs, and no random number is drawn for it,
    // on a computer that is off.
    uint64_t nDeleteOnline = 0, nDeleteOnlineFiles = 0, nDeleteOnlineKilled = 0;
    void deleteOnlineStep(Dev &d) {
        if (d.down || d.offline || !d.onCapable || !d.folderChoice || !d.policySet || d.policyRotted) return;
        if (!d.dev) makeDevice(d);
        syncClean(d);
        if (d.down || !d.dev || d.dev->held() || fileFacts(d.state / "unsure").kind == FileFacts::File) return;
        DriveState ds;
        readAll(ds);
        const State drive = ds.state();
        const std::set<std::string> online = oracleOnline(d, drive, scanVisible(d));
        std::vector<std::string> cands;
        for (const std::string &p : online)
            if (pathFault(p) == PathFault::None && !isTempName(p) && !isProgramCopyName(p) && !isLeft(d, p) && !d.ledger.count(p)) cands.push_back(p);
        if (cands.empty()) return;
        const OnlineList listed = d.dev->onlineList(std::string(), size_t(-1));
        std::map<std::string, VersionId> versionOf;
        for (const OnlineFile &f : listed.files) versionOf[f.path] = f.version;
        const size_t n = 1 + size_t(rnd(std::min<size_t>(3, cands.size())));
        std::set<std::string> chosen;
        while (chosen.size() < n) chosen.insert(pick(cands));
        deleteAsk.clear();
        std::map<std::string, std::string> keyOf;
        for (const std::string &p : chosen) {
            const auto v = versionOf.find(p);
            const auto f = drive.files.find(p);
            if (v == versionOf.end() || f == drive.files.end()) continue;
            deleteAsk.push_back({p, v->second});
            keyOf[p] = keyOfRecipe(f->second.recipe());
        }
        if (deleteAsk.empty()) return;
        const uint64_t mode = rnd(6);  // 0: killed before the batch; 1: killed after it; else clean
        if (mode == 0) { d.cutHook = "beforeDeleteOnlineBatch"; d.cutCount = 1; }
        else if (mode == 1) { d.cutHook = "afterDeleteOnlineBatch"; d.cutCount = 1; }
        const DeviceId idBefore = d.id;
        uint64_t seqBefore = 0;
        {
            JournalReader reader(truth, cr());
            auto top = reader.highestSequence(idBefore);
            if (top.ok()) seqBefore = top.value;
        }
        ++nDeleteOnline;
        deletedOnline = DeleteOnlineSummary();
        net(d, 'x', Fault::None);
        // The Deletes now in this computer's own journal are the ones the person asked for: they are what check 1 is told about (the summary of a call
        // that was cut off is lost, the journal is not).
        JournalReader reader(truth, cr());
        std::string said;
        for (const Batch &b : reader.readAfter(idBefore, seqBefore).value)
            for (const Change &c : b.changes) {
                if (c.kind != Change::Delete || c.base.none()) continue;
                const auto k = keyOf.find(c.path);
                if (k == keyOf.end()) continue;
                userDeleted[d.idx][c.path] = "delete-online";
                removedKeys.insert({c.path, k->second});
                freedLog[d.idx].erase(c.path);
                goneSinceSettle.push_back(c.path);  // (a plan step: the vanish check accounts for the file)
                said += (said.empty() ? "" : " ") + c.path;
                ++nDeleteOnlineFiles;
            }
        if (mode < 2 && d.hookFired) ++nDeleteOnlineKilled;
        logDev(d, "removed from the drive: " + (said.empty() ? std::string("nothing") : said) + (deletedOnline.refused.empty() ? "" : ", refused: " + deletedOnline.refused));
    }
    // ---- online-only S5c, the steps: a person renames, on this computer, a folder this computer keeps. Variants: 0 the folder is renamed (to a place no rule covers);
    // 1 one of its files cannot be read while the program looks; 2 a folder kept only by a rule above it is moved to the top, where nothing keeps it. The
    // simulator's own promise 7b is judged at once: the new folder is kept (the program's rule says keep) and every file is still on the disk. The model
    // of the policy is the one above (onOwnRulePair, modelOwnRename); a power cut after the policy file (afterOwnRulePair) is tried now and then.
    std::vector<std::string> keptBad;
    uint64_t ownSeq = 0;
    void ownRenameStep(Dev &d) {
        if (d.down || d.offline || !d.onCapable || !d.folderChoice || !d.policySet || d.policyRotted) return;
        if (!d.dev) makeDevice(d);
        syncClean(d);
        if (d.down || !d.dev || d.dev->held() || fileFacts(d.state / "unsure").kind == FileFacts::File || !d.refused.empty() || !d.ledger.empty()) return;
        const uint64_t variant = rnd(3);
        const auto covered = [&](const std::string &f) {
            for (const auto &kv : d.policy.byFolder)
                if (kv.first == f || under(f, kv.first)) return true;
            return false;
        };
        std::vector<std::string> cands;
        for (const std::string &f : visibleDirs(d)) {
            if (isLeft(d, f) || ruleOf(d.policy, f, true) != Rule::Keep || filesAt(d, f).empty()) continue;
            if (variant == 2 && (d.policy.byFolder.count(f) || parentOf(f).empty())) continue;
            cands.push_back(f);
        }
        if (cands.empty()) return;
        const std::string from = pick(cands);
        const std::string to = variant == 2 ? "o" + std::to_string(++ownSeq) : join(parentOf(from), "r" + std::to_string(++ownSeq));
        if (covered(to) || ruleOf(d.policy, to, true) != Rule::Off || fileFacts(d.root / to).kind != FileFacts::Missing) return;
        const State before = driveNow();
        if (before.files.lower_bound(to + "/") != before.files.end() && under(before.files.lower_bound(to + "/")->first, to)) return;  // (a folder the drive has files in is no new folder)
        const auto was = filesAt(d, from);
        for (const auto &w : was)
            if (!d.entries.count(w.first) || isTempName(w.first) || isLeft(d, w.first)) return;  // (only what the program has published)
        std::error_code ec;
        fs::rename(d.root / from, d.root / to, ec);
        if (ec) return;
        ledgerMove(d, from, to);
        logUserDeleted(d, was, "folder-rename-away");
        logUserMoved(d, was, from, to);
        renameLog.push_back({d.idx, from, to});
        ++nRenameLogged;
        ++nOwnRuleStep;
        std::string locked;
        fs::perms keepPerms{};
        #ifdef _WIN32
        const bool isRoot = true;
#else
        const bool isRoot = geteuid() == 0;
#endif
        if (variant == 1 && !isRoot && !was.empty()) {
            locked = to + was[size_t(rnd(was.size()))].first.substr(from.size());
            keepPerms = fs::status(d.root / locked, ec).permissions();
            fs::permissions(d.root / locked, fs::perms::none, ec);
            if (ec) locked.clear();
            else d.unreadable.insert(locked);
        }
        logDev(d, "renames the kept folder " + from + " to " + to + (locked.empty() ? "" : ", one file of it cannot be read (" + locked + ")") + " (own-rename)");
        const bool cutIt = chance(20);
        if (cutIt) { d.cutHook = "afterOwnRulePair"; d.cutCount = 1; }
        net(d, 'p', Fault::None);
        const bool judge = !cutIt || !d.hookFired;
        if (!locked.empty()) {
            fs::permissions(d.root / locked, keepPerms, ec);
            d.unreadable.erase(locked);
        }
        if (judge && !d.down && d.dev && d.refused.empty() && !d.dev->held()) {
            // 7b: the rename kept its rule and its files
            const FolderPolicy now = d.dev->folderPolicy();
            if (now.ruleFor(to, true) != FolderRule::Keep)
                keptBad.push_back(d.name + " renamed the kept folder " + from + " to " + to + " and the new folder is not kept by its policy");
            for (const auto &w : was)
                if (fileFacts(d.root / (to + w.first.substr(from.size()))).kind != FileFacts::File)
                    keptBad.push_back(d.name + " renamed the kept folder " + from + " to " + to + " and " + to + w.first.substr(from.size()) + " is not on its disk");
        }
        if (d.down || !d.dev) return;
        net(d, 'p', Fault::None);
        if (Dev *o = otherOn(d, from)) net(*o, 'g', Fault::None);
    }

    // ---- online-only S5d: "rename" of an off folder (design 4.8, C5, C6). A person renames, in the program, a folder none of whose files is on this
    // computer: the program journals a Delete at each old name and a Put of the same recipe at the new one, in one batch, no bytes. The simulator picks the
    // folder and the new name, shows the program the versions it listed, and expects (from the drive's own heads, never from the engine) which files move:
    // those whose head is the listed version. A person's act for check 1; the puts are exempt from check 3 by (computer, new path, bytes). The policy is
    // worked out here: the new folder gets the old folder's rules (nothing if a rule of its own covers it) and an off rule of its own unless it has a rule;
    // the old rules go only when nothing is left under the old folder on the drive. A power cut before or after the batch is tried now and then.
    uint64_t nMoveOnline = 0, nMoveOnlineFiles = 0, nMoveOnlineKilled = 0, nMoveOnlinePartial = 0, moveSeq = 0;
    // The rules after `from` became `to` by a rename of an off folder: its rules copied (not when a rule covers `to` by itself), and `to` off if no rule of its own is there.
    static Policy modelMoved(const Policy &m, const std::string &from, const std::string &to, bool &copied) {
        Policy p = m;
        copied = true;
        if (m.byFolder.count(to)) copied = false;
        for (std::string f = parentOf(to); copied && !f.empty(); f = parentOf(f))
            if (m.byFolder.count(f) && f != from && !under(from, f)) copied = false;
        if (copied)
            for (const auto &kv : m.byFolder)
                if (kv.first == from || under(kv.first, from)) p.byFolder.emplace(to + kv.first.substr(from.size()), kv.second);
        if (ruleOf(p, to, true) != Rule::Off && !p.byFolder.count(to)) p.byFolder[to] = Rule::Off;
        return p;
    }
    void moveOnlineStep(Dev &d) {
        if (d.down || d.offline || !d.onCapable || !d.folderChoice || !d.policySet || d.policyRotted) return;
        if (!d.dev) makeDevice(d);
        syncClean(d);
        if (d.down || !d.dev || d.dev->held() || fileFacts(d.state / "unsure").kind == FileFacts::File) return;
        const State drive = driveNow();
        const auto disk = scanVisible(d);
        {
            FolderPolicy f0;
            if (FolderPolicy::decode(readFile(d.state / "policy"), f0) && !(f0 == toEngine(d.policy)))
                fail("move-online", "", "move-online: " + d.name + " has a policy that is not the model's before the step starts (" + std::to_string(f0.byFolder.size()) + " rule lines, the model has " + std::to_string(d.policy.byFolder.size()) + ")" + (ownBad.empty() ? "" : "; earlier: " + ownBad.front()) + (renameBad.empty() ? "" : "; earlier: " + renameBad.front()), 1u << d.idx);
        }
        const std::set<std::string> online = oracleOnline(d, drive, disk);
        std::set<std::string> folders;  // the folders every drive file under which is online-only here (and none is a copy or left out)
        std::set<std::string> bad;
        for (const auto &kv : drive.files)
            for (std::string f = parentOf(kv.first); !f.empty(); f = parentOf(f)) {
                if (!online.count(kv.first) || disk.count(kv.first) || d.ledger.count(kv.first) || !kv.second.conflictOf.empty() || isLeft(d, kv.first) || isTempName(kv.first) || isProgramCopyName(kv.first) || pathFault(kv.first) != PathFault::None) bad.insert(f);
                folders.insert(f);
            }
        std::vector<std::string> cands;
        for (const std::string &f : folders)
            if (!bad.count(f) && !disk.count(f) && !isLeft(d, f)) cands.push_back(f);
        if (cands.empty()) return;
        const std::string from = pick(cands);
        std::string to;
        const uint64_t where = rnd(4);
        if (where == 0) to = "mv" + std::to_string(++moveSeq);
        else if (where == 1 && !d.policy.byFolder.empty()) to = join(d.policy.byFolder.begin()->first, "mv" + std::to_string(++moveSeq));
        else to = join(parentOf(from), "mv" + std::to_string(++moveSeq));
        if (to == from || under(to, from) || under(from, to) || pathFault(to) != PathFault::None || fileFacts(d.root / to).kind != FileFacts::Missing || drive.files.count(to) || drive.folders.count(to)) return;
        for (const auto &kv : drive.files)
            if (under(kv.first, to)) return;
        const OnlineList listed = d.dev->onlineList(std::string(), size_t(-1));
        std::map<std::string, VersionId> versionOf;
        for (const OnlineFile &f : listed.files) versionOf[f.path] = f.version;
        std::vector<std::string> names;
        for (const auto &kv : drive.files)
            if (under(kv.first, from)) names.push_back(kv.first);
        if (names.empty() || names.size() > 12) return;
        for (const std::string &p : names) {
            const std::string dest = to + p.substr(from.size());
            if (pathFault(dest) != PathFault::None) return;
            bool taken = false;
            for (size_t at = dest.find('/'); !taken && at != std::string::npos; at = dest.find('/', at + 1)) taken = drive.files.count(dest.substr(0, at)) != 0;
            if (taken) return;
        }
        moveAsk.clear();
        std::string omitted;
        for (const std::string &p : names) {
            const auto v = versionOf.find(p);
            if (v == versionOf.end()) return;  // (the program's list and the oracle disagree: check 18 says so)
            if (names.size() > 1 && omitted.empty() && chance(15)) { omitted = p; continue; }
            moveAsk.push_back({p, v->second});
        }
        // Another computer edits one of the files after the person looked: its head moves.
        std::string edited;
        if (chance(30)) {
            for (auto &op : devs) {
                if (op.get() == &d || op->down || op->offline || op->ledger.size() > 0 || !op->dev) continue;
                for (const std::string &p : names)
                    if (edited.empty() && fileFacts(op->root / p).kind == FileFacts::File && !isLeft(*op, p) && !isProgramCopyName(p)) {
                        if (!writeUser(*op, p, someContent(), false)) continue;
                        net(*op, 'p', Fault::None);
                        edited = p;
                    }
                if (!edited.empty()) break;
            }
        }
        DriveState nowState;
        readAll(nowState);
        const State now = nowState.state();  // the heads as the program will find them
        std::map<std::string, std::string> keyOf;
        std::vector<std::string> expectMoved;
        for (const std::string &p : names) {
            const auto fe = now.files.find(p);
            if (fe == now.files.end()) continue;
            keyOf[p] = keyOfRecipe(fe->second.recipe());
            const auto asked = std::find_if(moveAsk.begin(), moveAsk.end(), [&](const OnlineDelete &a) { return a.path == p; });
            if (asked != moveAsk.end() && asked->version == fe->second.version && fe->second.conflictOf.empty() && nowState.liveHeads(p) == 1 && !isLeft(d, to + p.substr(from.size()))) expectMoved.push_back(p);  // (a new name on the Leave Out list is skipped)
        }
        const bool all = expectMoved.size() == names.size();
        for (const std::string &p : expectMoved) oracleMoveOnline(d, to + p.substr(from.size()), keyOf[p]);
        const uint64_t mode = rnd(6);  // 0: killed before the batch; 1: killed after it; else clean
        if (mode == 0) { d.cutHook = "beforeMoveOnlineBatch"; d.cutCount = 1; }
        else if (mode == 1) { d.cutHook = "afterMoveOnlineBatch"; d.cutCount = 1; }
        const DeviceId idBefore = d.id;
        uint64_t seqBefore = 0;
        {
            JournalReader reader(truth, cr());
            auto top = reader.highestSequence(idBefore);
            if (top.ok()) seqBefore = top.value;
        }
        moveFrom = from;
        moveTo = to;
        movedOnline = MoveOnlineResult();
        ++nMoveOnline;
        net(d, 'm', Fault::None);
        const bool killedBefore = d.hookFired && mode == 0, killedAfter = d.hookFired && mode == 1;
        JournalReader reader(truth, cr());
        std::string said;
        for (const Batch &b : reader.readAfter(idBefore, seqBefore).value)
            for (const Change &c : b.changes) {
                if (c.kind != Change::Delete || c.base.none()) continue;
                const auto k = keyOf.find(c.path);
                if (k == keyOf.end()) continue;
                userDeleted[d.idx][c.path] = "move-online";
                removedKeys.insert({c.path, k->second});
                freedLog[d.idx].erase(c.path);
                goneSinceSettle.push_back(c.path);
                said += (said.empty() ? "" : " ") + c.path;
                ++nMoveOnlineFiles;
            }
        if (killedBefore || killedAfter) ++nMoveOnlineKilled;
        if (!movedOnline.refused.empty()) {
            logDev(d, "renames the online-only folder " + from + " to " + to + " on the drive: refused (" + movedOnline.refused + ")");
            return;
        }
        // What the drive holds now: each file the model says moved is at its new name with the same bytes, the others are where they were.
        const State after = driveNow();
        std::string said2 = " [the program moved " + std::to_string(movedOnline.moved) + ", skipped " + std::to_string(movedOnline.skipped.size()) + ", the model expects " + std::to_string(expectMoved.size()) + " of " + std::to_string(names.size()) + ", mode " + std::to_string(mode) + (d.hookFired ? " (hook fired)" : "");
        for (const auto &sk : movedOnline.skipped) said2 += "; " + sk.path + ": " + sk.reason;
        said2 += "]";
        const bool batchDone = !killedBefore && !expectMoved.empty();
        for (const std::string &p : names) {
            const bool moved = batchDone && std::find(expectMoved.begin(), expectMoved.end(), p) != expectMoved.end();
            const std::string dest = to + p.substr(from.size());
            const auto at = after.files.find(p), nw = after.files.find(dest);
            if (moved) {
                if (at != after.files.end()) fail("move-online", p, "move-online: " + d.name + " moved " + p + " on the drive and the old name is still there" + said2, 1u << d.idx);
                if (nw == after.files.end() || keyOfRecipe(nw->second.recipe()) != keyOf[p])
                    fail("move-online", dest, "move-online: " + d.name + " moved " + p + " on the drive and the new name does not hold its bytes", 1u << d.idx);
            } else {
                if (nw != after.files.end() && !killedBefore) fail("move-online", dest, "move-online: " + d.name + " put a file at " + dest + " that the model says is not moved (head moved, not shown, or copy)", 1u << d.idx);
                if (at == after.files.end()) fail("move-online", p, "move-online: " + d.name + " took " + p + " off the drive and the model says it is not moved", 1u << d.idx);
            }
        }
        // The policy: the new rule is written before the batch; the old rules go after it, only when every file moved and nothing is left under the old folder.
        if (!expectMoved.empty()) {
            bool copied = false;
            Policy next = modelMoved(d.policy, from, to, copied);
            if (!killedBefore && !killedAfter && all) {
                // the old folder's own rule goes; a rule below it goes only where the new folder has its counterpart (copied, or there before): one a
                // rule at the new place kept from being copied stays (nothing is lost to a rename)
                const Policy kept = next;
                for (auto it = kept.byFolder.lower_bound(from); it != kept.byFolder.end() && it->first.compare(0, from.size(), from) == 0; ++it) {
                    if (it->first.size() != from.size() && it->first[from.size()] != '/') continue;
                    if (it->first.size() == from.size() || kept.byFolder.count(to + it->first.substr(from.size()))) next.byFolder.erase(it->first);
                }
            }
            d.policy = next;
            moveOnlineBy.insert(d.idx);
            if (!killedBefore && !killedAfter && all) {
                renameLog.push_back({d.idx, from, to});
                ++nRenameLogged;
            }
            if (!all) ++nMoveOnlinePartial;
            FolderPolicy f;
            if (!FolderPolicy::decode(readFile(d.state / "policy"), f) || !(f == toEngine(d.policy)))
                fail("move-online", "", "move-online: " + d.name + " renamed the online-only folder " + from + " to " + to + " and its policy is not the rules the rename gives (" + std::to_string(f.byFolder.size()) + " rule lines, the model has " + std::to_string(d.policy.byFolder.size()) + ")" + [&] {
                    std::string t = "; engine:";
                    for (const auto &kv : f.byFolder) t += std::string(" ") + (kv.second == FolderRule::Keep ? "keep " : "off ") + kv.first;
                    t += "; model:";
                    for (const auto &kv : d.policy.byFolder) t += std::string(" ") + (kv.second == Rule::Keep ? "keep " : "off ") + kv.first;
                    return t + said2;
                }(), 1u << d.idx);
        }
        logDev(d, "renamed the online-only folder " + from + " to " + to + " on the drive: " + std::to_string(movedOnline.moved) + " moved, " + std::to_string(movedOnline.skipped.size()) + " skipped" +
                      (edited.empty() ? "" : ", " + edited + " edited elsewhere meanwhile") + (omitted.empty() ? "" : ", " + omitted + " not shown") + (killedBefore ? ", stopped before the batch" : killedAfter ? ", stopped after the batch" : ""));
        if (!killedBefore && !killedAfter && !d.down && d.dev && movedOnline.moved != expectMoved.size())
            fail("move-online", "", "move-online: " + d.name + " moved " + std::to_string(movedOnline.moved) + " file(s) of " + from + " and the model says " + std::to_string(expectMoved.size()), 1u << d.idx);
        if (Dev *o = otherOn(d)) net(*o, 'g', Fault::None);
    }
    // ---- online-only S7b: "restore a version" of an online-only name (design 4.8, C12; kinds 0 and 3 of the restore step). A person restores one version
    // of a file this computer keeps online-only, over its name (kind 0; kind 3, a copy under a new name, is not run: two computers' copies of one name made the no-stale-put check fire on a late publish, see the report). The program downloads that version, as a hydrate
    // does (C11: promise 22 allows it, so the path joins oracleHydrated), writes the H line, places the file and records it as an edit based on the drive's
    // head: after the settle the drive's head at the name has the restored bytes, no conflict copy was made, no version was lost, and every computer
    // agrees (the settle's own checks). A person's act (restoreWatchEnd logs the written file). Killed at a point now and then; the program starts again and
    // the retry finishes it. Kinds 1 and 2 stay held. Nothing here runs, and no random number is drawn for it, on a computer that is off.
    uint64_t nRestoreOnline = 0, nRestoreOnlineKilled = 0, nRestoreOnlineChecked = 0;
    void restoreOnlineStep(Dev &d) {
        if (d.down || d.offline || !d.onCapable || !d.folderChoice || !d.policySet || d.policyRotted) return;
        NoFlag flag(d);
        if (skipped("restore")) return;
        healFlips();
        if (!converge()) return;
        if (!d.dev) makeDevice(d);
        if (d.down || !d.dev || !d.dev->open().ok() || d.dev->held() || fileFacts(d.state / "unsure").kind == FileFacts::File) return;
        DriveState ds;
        readAll(ds);
        const State drive = ds.state();
        if (!(d.dev->knownDriveState() == drive)) return;  // this computer is not (yet) seeing every journal: it cannot be asked to look back
        std::set<std::string> conflicted, pendingElsewhere;
        for (const auto &kv : drive.files)
            if (!kv.second.conflictOf.empty()) conflicted.insert(kv.second.conflictOf);
        for (auto &dp : devs)
            if (dp.get() != &d)
                for (const auto &kv : dp->ledger) pendingElsewhere.insert(kv.first);  // another computer's unpublished change there would be a conflict of its own
        std::vector<std::string> cands;
        for (const std::string &p : oracleOnline(d, drive, scanVisible(d)))
            if (pathFault(p) == PathFault::None && !isTempName(p) && !isProgramCopyName(p) && !isLeft(d, p) && !d.ledger.count(p) && !conflicted.count(p) && !pendingElsewhere.count(p) &&
                !drive.files.at(p).conflictOf.size())
                cands.push_back(p);
        if (cands.empty()) return;
        const std::string target0 = pick(cands);
        std::vector<VersionRef> puts;
        for (const VersionRef &v : ds.versionRefs(target0))
            if (v.kind == Change::Put) puts.push_back(v);
        if (puts.empty()) return;
        const VersionRef ver = pick(puts);
        std::string saveAs;
        const std::string wrote = saveAs.empty() ? target0 : saveAs;
        const int interrupt = chance(55) ? int(1 + rnd(2)) : 0;  // 1 killed at a point, 2 connection lost
        static const char *const kPoints[6] = {"fetched", "staged", "settled", "hline", "placed", "adopted"};
        const std::string point = kPoints[rnd(saveAs.empty() ? 6 : 3)];
        const VersionKeys before = versionKeys();
        size_t conflictsBefore = 0;
        for (const auto &kv : drive.files) if (kv.second.conflictOf == target0) ++conflictsBefore;
        std::map<std::string, std::string> beforeDisk;
        for (const auto &kv : scanVisible(d))
            if (!kv.second.dir && !isTempName(kv.first)) beforeDisk[kv.first] = keyOfBytes(readFile(d.root / kv.first));
        hydratedPaths[d.idx].insert(target0);  // C11: restoring a single file of an online-only name downloads that version
        History h(*d.dev);
        HistoryOptions ho;
        ho.retentionMs = 0;
        h.setOptions(ho);
        logDev(d, "restores a version of " + target0 + (saveAs.empty() ? " over its online-only name" : " as a copy " + saveAs) +
                      (interrupt ? " (interrupted, kind " + std::to_string(interrupt) + (interrupt == 1 ? " at " + point : std::string()) + ")" : ""));
        ++nRestoreOnline;
        RestoreOutcome outcome;
        if (interrupt == 1) h.killAt = [&](const std::string &where, const std::string &) { return where == point; };
        if (interrupt == 2) d.store->arm(1 + int(rnd(6)), chance(40), 0);
        outcome = h.restoreVersion(target0, ver.version, saveAs, RestoreControl());
        d.store->disarm();
        h.killAt = nullptr;
        const bool killed = outcome.result == RestoreResult::Killed;
        if (killed) ++nRestoreOnlineKilled;
        if (killed || outcome.result == RestoreResult::Failed || outcome.result == RestoreResult::Cancelled) {
            // The program starts again on the same folders; whatever is on the disk is whole, nothing is left over, and no name holds other bytes.
            d.dev.reset();
            makeDevice(d);
            d.checkKnown = true;
            d.dev->open();
            std::set<std::string> okKeys;
            for (const auto &kv : beforeDisk) okKeys.insert(kv.second);
            okKeys.insert(keyOfRecipe(ver.change().recipe));
            for (const auto &kv : scanVisible(d)) {
                if (kv.second.dir) continue;
                if (isTempName(kv.first)) fail("restore", kv.first, "a temporary file is left after a stopped restore of an online-only name, and the program started again");
                if (!okKeys.count(keyOfBytes(readFile(d.root / kv.first))))
                    fail("restore", kv.first, "a file is neither an old version nor the restored one after a stopped restore of an online-only name");
            }
            History again(*d.dev);
            again.setOptions(ho);
            outcome = again.restoreVersion(target0, ver.version, saveAs, RestoreControl());
        }
        const bool placed = outcome.result == RestoreResult::Restored || outcome.result == RestoreResult::AlreadyThere;
        if (!placed && outcome.result != RestoreResult::MissingPiece && outcome.result != RestoreResult::InTheWay && outcome.result != RestoreResult::NameNotAllowed &&
            outcome.result != RestoreResult::OutsideFolder)
            fail("restore", target0, "a restore of an online-only name that nothing stopped did not finish: result " + std::to_string(int(outcome.result)) + " " + outcome.detail, 1u << d.idx);
        if (outcome.result == RestoreResult::MissingPiece && !rotEver && !lostBy(ver))
            fail("restore", target0, "a version said a piece is missing, and no step lost one: " + outcome.detail, 1u << d.idx);
        const bool converged = lightConverge();  // (restoreWatchEnd: the file the restore wrote is logged as the person's)
        if (!converged || !placed || !rotAllLost(rotted, lost) || lostBy(ver)) return;
        ++nRestoreOnlineChecked;
        if (fileFacts(d.root / wrote).kind != FileFacts::File || keyOfBytes(readFile(d.root / wrote)) != keyOfRecipe(ver.change().recipe))
            fail("restore", wrote, d.name + " does not hold the restored bytes of an online-only name after the settle (result " + std::to_string(int(outcome.result)) + ", interrupt " + std::to_string(interrupt) + " at " + point + ")", 1u << d.idx);
        DriveState later;
        readAll(later);
        const State st = later.state();
        const auto head = st.files.find(wrote);
        if (head == st.files.end() || keyOfRecipe(head->second.recipe()) != keyOfRecipe(ver.change().recipe))
            fail("restore", wrote, "the drive's file does not have the bytes that " + d.name + " restored over an online-only name (a restore is an edit of the head)", 1u << d.idx);
        size_t conflictsAfter = 0;
        for (const auto &kv : st.files) if (kv.second.conflictOf == target0) ++conflictsAfter;
        if (conflictsAfter > conflictsBefore)
            fail("restore", target0, "a restore of an online-only name made a conflict copy; it must be one new version based on the drive's head (interrupt " + std::to_string(interrupt) + " at " + point + ")", 1u << d.idx);
        for (const auto &kv : scanVisible(d))
            if (!kv.second.dir && !beforeDisk.count(kv.first) && kv.first != wrote && isProgramCopyName(kv.first))
                fail("restore", kv.first, d.name + " kept a copy beside an online-only name it restored: nothing unpublished was there", 1u << d.idx);
        const VersionKeys after = versionKeys();
        for (const auto &v : before)
            if (!after.count(v)) fail("restore", v.first, "a version that existed before a restore of an online-only name is missing afterward");
    }
    void restoreOnlineStepWatched(Dev &d) {
        if (d.down || d.offline || !d.onCapable || !d.folderChoice || !d.policySet || d.policyRotted || skipped("restore")) return;  // (nothing watched when nothing is tried)
        restoreWatch = &d;
        restoreOnlineStep(d);
        if (restoreWatch) restoreWatchEnd();
    }
    // ---- online-only S7c: a restore of a deleted file (kind 1) or of the drive to a day (kind 2) while some computer keeps folders off its disk. The oracle is
    // restoreStepShadow's with the online arms: (a) a newer file that is online-only here and whose bytes the drive holds is taken out of the drive (a Delete, no
    // download), so it joins the files that must be gone everywhere, listed as deleted, with its bytes in a version; (b) a computer that keeps the name's folder
    // off need not hold a restored file it never had; (c) the reserved folder is not part of what a restore is judged on (scanVisible); (d) a restore that would put
    // an older version at, or bring back, a name of a folder this computer keeps off its disk is NOT run (S7d keeps those online-only; downloading them would
    // fill the disk): counted as held. The old restoreStep and its twin are not edited.
    uint64_t nRestoreOnlineRemoved = 0;
    // Can the sim say what every computer's disk should hold after a restore? Not while a policy is lost or not asked yet, or the unsure marker stands.
    bool restoreMirrorable() const {
        for (const auto &dp : devs) {
            const Dev &x = *dp;
            if (!x.onCapable) continue;
            if (x.policyRotted || (!x.policySet && x.folderChoice)) return false;
            if (fileFacts(x.state / "unsure").kind == FileFacts::File) return false;
        }
        return true;
    }
    void restoreStepOnlineDay(Dev &d) {
        NoFlag flag(d);
        Scope prof("restoreStep");
        shadowStepActive = false;
        if (skipped("restore")) return;
        if (!restoreMirrorable()) { ++nRestoreOnlineHeld; return; }
        ++nRestore;
        healFlips();  // a bit flipped in a journal batch stays in the bucket until a check: verify() would rightly see a checkpoint ahead of the journals
        if (!converge()) return;
        if (!d.dev) makeDevice(d);
        const VersionKeys before = versionKeys();
        DriveState ds;
        readAll(ds);
        const State driveNow = ds.state();
        std::set<std::string> onlineNow = oracleOnline(d, driveNow, scanVisible(d));   // what the program should call online-only here, from the sim's own mirror
        for (auto it = onlineNow.begin(); it != onlineNow.end();)   // (a folder standing at the name is no file, but the name is not "missing" either: the program leaves it)
            it = fileFacts(d.root / *it).kind == FileFacts::Missing ? std::next(it) : onlineNow.erase(it);
        std::map<int, std::set<std::string>> diskHad;   // every computer's files before the restore: a name an off computer never had stays off it
        for (auto &dp : devs)
            for (const auto &kv : scanVisible(*dp))
                if (!kv.second.dir) diskHad[dp->idx].insert(kv.first);
        {
            // The computer must know what the journals say before it is asked to look back.
            if (!d.dev->open().ok()) return;
            State truthState = ds.state();
            if (!(d.dev->knownDriveState() == truthState)) return;  // this computer is not (yet) seeing every journal: it cannot be asked to look back
        }
        std::vector<std::string> paths;
        ds.forEachPathTail([&](const PathTail &t) { if (t.hasPut) paths.push_back(*t.path); });
        if (paths.empty()) return;
        std::sort(paths.begin(), paths.end());
        History h(*d.dev);
        HistoryOptions ho;
        ho.retentionMs = 0;
        h.setOptions(ho);
        const uint64_t kind = 1 + rnd(2);   // 1 a deleted file, 2 a day (kinds 0 and 3 of an online-only name are restoreOnlineStep)
        const int interrupt = chance(55) ? int(1 + rnd(3)) : 0;  // 1 killed at a point, 2 connection lost, 3 cancelled after a file
        // A restore of the drive to a moment takes out, about half the time, the files that did not exist then (engine/history.h).
        const bool removeNewer = kind == 2 && chance(50);
        static const char *const kPoints[7] = {"fetched", "staged", "aside", "kept", "placed", "removing", "removed"};
        const std::string point = kPoints[rnd(removeNewer ? 7 : 5)];
        std::string target0 = pick(paths);
        if (kind == 1) {
            auto page = h.deleted("", DeletedCursor(), 40);
            if (!page.ok() || page.value.items.empty()) return;
            target0 = pick(page.value.items).path;
            if (onRuleOff(d, target0)) { ++nRestoreOnlineHeld; return; }   // a file of a folder this computer keeps off its disk would be downloaded: S7d
        }
        std::vector<VersionRef> refs = ds.versionRefs(target0);
        std::vector<VersionRef> puts;
        for (const VersionRef &v : refs) if (v.kind == Change::Put) puts.push_back(v);
        if (puts.empty()) return;
        // A deleted file comes back as its last version; any version otherwise.
        const VersionRef ver = kind == 1 ? puts.back() : pick(puts);
        std::string saveAs;
        std::map<std::string, std::string> expect;   // path -> key every computer must hold afterward
        std::map<std::string, std::pair<std::string, std::string>> derived;   // name -> (the path it is a copy of, key): names in `expect` that the moment's state only rendered, from a file shadowed by another's folder entries
        std::string keptBytesKey, kept;
        std::string plan;
        int64_t moment = 0;
        std::set<std::string> newerBefore;
        std::map<std::string, std::string> newerSafe;     // removeNewer: path -> key of its bytes, for each newer file whose bytes are in the drive
        std::map<std::string, std::string> headAtPlan;
        std::map<std::string, std::string> onlineKeyOf;     // removeNewer: path -> key of the head, for each newer file that is online-only here
        std::map<std::string, std::string> newerOnlineDel;  // of those: the ones the program must take out of the drive (no conflict, no unpublished change elsewhere, no lost piece)
        std::set<std::string> editedKeys;                 // removeNewer: keys of those edits
        std::map<std::string, std::string> newerUnsafe;   // removeNewer: path -> key of the unpublished bytes the person put there since
        if (kind == 3) {
            saveAs = join(parentOf(target0), "Copy of " + leafOf(target0));
        }
        if (kind != 2 && (isLeft(d, target0) || (!saveAs.empty() && isLeft(d, saveAs)))) {
            // A name on this computer's list is refused, whatever else is asked: nothing is put on the disk, and nothing changes.
            const std::string at = saveAs.empty() ? target0 : saveAs;
            const FileFacts f0 = fileFacts(d.root / at);
            const Bytes b0 = f0.kind == FileFacts::File ? readFile(d.root / at) : Bytes();
            RestoreOutcome refused;
            if (kind == 0 || kind == 3) refused = h.restoreVersion(target0, ver.version, saveAs);
            else refused = h.restoreDeleted(target0, std::string());
            if (refused.result != RestoreResult::LeftOut)
                fail("restore", at, d.name + " restored a name that is on its Leave Out list (result " + std::to_string(int(refused.result)) + ")", 1u << d.idx);
            const FileFacts f1 = fileFacts(d.root / at);
            if (f1.kind != f0.kind || (f0.kind == FileFacts::File && (f1.size != f0.size || readFile(d.root / at) != b0)))
                fail("restore", at, d.name + " changed a file on its Leave Out list while refusing to restore it", 1u << d.idx);
            ++nLeaveOutRefused;
            return;
        }
        std::map<std::string, Bytes> beforeDisk;  // d's own files before, to see "whole, old or new" afterward
        for (const auto &kv : scanVisible(d))
            if (!kv.second.dir && !isTempName(kv.first)) beforeDisk[kv.first] = readFile(d.root / kv.first);
        // An unpublished edit of the very file, now and then.
        const bool editFirst = kind != 2 && chance(30) && fileFacts(d.root / (saveAs.empty() ? target0 : saveAs)).kind == FileFacts::File;
        Bytes mine;
        if (editFirst) {
            mine = someContent();
            const std::string at = saveAs.empty() ? target0 : saveAs;
            if (!writeUser(d, at, mine, false)) return;
            keptBytesKey = keyOfBytes(mine);
        }
        const std::string wrote = saveAs.empty() ? target0 : saveAs;
        // The call.
        RestoreOutcome outcome;
        FolderRestore many;
        bool killed = false;
        int filesDone = 0;
        if (kind == 2) {
            // The plan first, as a person would see it; the files that are newer must stay.
            moment = kClockBase + int64_t(rnd(uint64_t(step) + 1)) * 1000;
            bool offWant = false;
            std::map<std::string, bool> markedOnline;
            auto plan2 = h.diffAsOf(moment, "", true, [&](const DiffItem &i) {
                if (i.kind == DiffItem::Newer) { newerBefore.insert(i.path); markedOnline[i.path] = i.onlineOnly; }
                else if (onRuleOff(d, i.path)) offWant = true;
                return true;
            });
            if (!plan2.ok()) fail("restore", "", "the plan could not be made: " + plan2.status.message);
            // The plan's online-only mark is the program's own word for it: it must be the sim's (and never "unsaved").
            for (const std::string &n : newerBefore)
                if (markedOnline[n] != (onlineNow.count(n) != 0) && !isLeft(d, n))
                    fail("restore", n, std::string("the plan of a restore to a moment ") + (markedOnline[n] ? "calls" : "does not call") + " a newer file online-only, and the mirror says the opposite", 1u << d.idx);
            // Going back to an older version of a file of a folder this computer keeps off its disk would download it (and a whole folder's files, with a day): S7d keeps them online-only.
            if (offWant) { ++nRestoreOnlineHeld; return; }
            if (removeNewer) {
                std::set<std::string> pendingElsewhere;
                // A path whose versions are in a conflict has a head and a loser kept as a copy: taking the head out lets the loser be the file.
                std::set<std::string> conflicted;
                for (const auto &kv : ds.state().files)
                    if (!kv.second.conflictOf.empty()) conflicted.insert(kv.second.conflictOf);
                for (auto &dp : devs)
                    if (dp.get() != &d)
                        for (const auto &kv : dp->ledger) pendingElsewhere.insert(kv.first);
                // Now and then the person has changed one newer file since the last sync (its bytes are in no version).
                std::vector<std::string> cands;
                for (const std::string &n : newerBefore)
                    if (fileFacts(d.root / n).kind == FileFacts::File && !isTempName(n) && !isCopyName(n)) cands.push_back(n);
                for (int i = 0; i < 2 && !cands.empty() && chance(40); ++i) {
                    const size_t at = size_t(rnd(cands.size()));
                    const std::string n = cands[at];
                    cands.erase(cands.begin() + long(at));
                    const Bytes edit = someContent();
                    if (writeUser(d, n, edit, false)) { newerUnsafe[n] = keyOfBytes(edit); editedKeys.insert(newerUnsafe[n]); }
                }
                // Safe when the bytes on this computer (an edit too: it may happen to equal an old version) are bytes some version of the path already has.
                for (const std::string &n : newerBefore) {
                    if (isTempName(n) || isCopyName(n)) continue;
                    newerUnsafe.erase(n);
                    if (conflicted.count(n)) continue;
                    if (pendingElsewhere.count(n)) continue;   // another computer holds an unpublished change there: it may bring the file back
                    bool plain = true;
                    for (size_t at = n.find('/'); at != std::string::npos; at = n.find('/', at + 1))
                        if (fileFacts(d.root / n.substr(0, at)).kind != FileFacts::Folder) plain = false;
                    if (!plain || fileFacts(d.root / n).kind != FileFacts::File) continue;
                    const std::string key = keyOfBytes(readFile(d.root / n));
                    bool inHistory = false;
                    for (const VersionRef &v : ds.versionRefs(n))
                        if (v.kind == Change::Put && keyOfRecipe(v.change().recipe) == key) inHistory = true;
                    { const State st = ds.state(); auto h = st.files.find(n); headAtPlan[n] = h == st.files.end() ? std::string("none") : keyOfRecipe(h->second.recipe()); }
                    if (inHistory) newerSafe[n] = key;
                    else newerUnsafe[n] = key;
                }
                for (const std::string &n : newerBefore) {   // the online-only ones: no file here to look at; the drive's head is what goes
                    const auto hd = driveNow.files.find(n);
                    if (!onlineNow.count(n) || hd == driveNow.files.end()) continue;
                    onlineKeyOf[n] = keyOfRecipe(hd->second.recipe());
                    if (isTempName(n) || isCopyName(n) || conflicted.count(n) || pendingElsewhere.count(n) || !hd->second.conflictOf.empty()) continue;
                    bool lostPiece = false;
                    for (const RecipePiece &p : hd->second.recipe().pieces) lostPiece = lostPiece || lost.count(p.fp);
                    if (!lostPiece) newerOnlineDel[n] = onlineKeyOf[n];
                }
            }
        }
        const DeviceId idBefore = d.id;
        uint64_t seqBefore = 0;
        {
            JournalReader reader(truth, cr());
            auto top = reader.highestSequence(idBefore);
            if (top.ok()) seqBefore = top.value;
        }
        {
            // A restore that takes files out from under O, with a restore (this one or a later one of the same computer) putting the same relative
            // paths with the same bytes under N, reads to another computer's pair finder as O renamed to N (S5b): it counts as a possible rename,
            // logged before the restore runs (the other computers follow it while it is settled). Only that case is logged.
            if (removeNewer) {
                for (const auto &g : newerSafe) restoreTakenOut.push_back({d.idx, g.first, g.second});
                for (const auto &g : newerOnlineDel) restoreTakenOut.push_back({d.idx, g.first, g.second});
            }
            if (restoreTakenOut.size() > 400) restoreTakenOut.erase(restoreTakenOut.begin(), restoreTakenOut.end() - 400);
            std::map<std::string, std::string> puts;   // what the restore will put: path -> bytes
            if (kind == 2) {
                for (const auto &kv : ds.stateAsOf(moment).files)
                    if (!isTempName(kv.first) && !isLeft(d, kv.first)) puts[kv.first] = keyOfRecipe(kv.second.recipe());
            } else puts[wrote] = keyOfRecipe(ver.change().recipe);
            std::set<std::pair<std::string, std::string>> logged;
            for (const auto &gone : restoreTakenOut) {
                if (gone.dev != d.idx) continue;
                for (const auto &put : puts) {
                    if (put.second != gone.key || put.first == gone.path) continue;
                    std::string o = gone.path, n = put.first;
                    while (!parentOf(o).empty() && !parentOf(n).empty() && leafOf(o) == leafOf(n)) { o = parentOf(o); n = parentOf(n); }
                    if (o == gone.path || o.empty() || n.empty() || o == n || under(o, n) || under(n, o)) continue;   // (the names share the file's own name, below two different folders)
                    if (logged.insert({o, n}).second) { renameLog.push_back({d.idx, o, n}); ++nRenameLogged; }
                }
            }
        }
        const int64_t keep = moment;
        if (removeNewer) restoredSinceSettle.push_back(moment);
        auto first = [&]() {
            const bool interrupted = interrupt != 0;
            RestoreControl rc;
            rc.onFile = [&](const RestoreOutcome &) { ++filesDone; };
            if (interrupted && interrupt == 3) rc.cancelled = [&]() { return filesDone >= 1; };
            if (interrupted && interrupt == 1) h.killAt = [&](const std::string &where, const std::string &) { return where == point; };
            if (interrupted && interrupt == 2) d.store->arm(1 + int(rnd(6)), chance(40), 0);
            if (kind == 0 || kind == 3) outcome = h.restoreVersion(target0, ver.version, saveAs, rc);
            else if (kind == 1) outcome = h.restoreDeleted(target0, std::string(), rc);
            else {
                ApplyOptions ao;
                ao.removeNewer = removeNewer;
                many = h.applyAsOf(keep, "", ao, rc);
            }
            d.store->disarm();
            h.killAt = nullptr;
            killed = outcome.result == RestoreResult::Killed;
        };
        logDev(d, std::string("restores ") + (kind == 0 ? "a version of " : kind == 1 ? "the deleted " : kind == 3 ? "a copy of a version of " : "the drive to a moment, ") + target0 +
                       (interrupt ? " (interrupted, kind " + std::to_string(interrupt) + (interrupt == 1 ? " at " + point : std::string()) + ")" : "") + (removeNewer ? ", newer files move" : ""));
        ++nRestoreReached;
        first();
        const bool stopped = killed || (kind == 2 ? many.cancelled || !many.status.ok() : outcome.result == RestoreResult::Failed || outcome.result == RestoreResult::Cancelled);
        if (killed) ++nRestoreKilled;
        if (stopped) ++nRestoreStopped;
        if (stopped) {
            // The program starts again on the same folders; whatever is on the disk is whole.
            d.dev.reset();
            makeDevice(d);
            d.checkKnown = true;
            d.dev->open();
            // The name of a file that was there is never empty, at whatever point the program stopped.
            if (editFirst && fileFacts(d.root / wrote).kind != FileFacts::File)
                fail("restore", wrote, "the name of an existing file was empty after a stopped restore (point " + point + ", interrupt " + std::to_string(interrupt) + ")");
            std::set<std::string> okKeys;
            for (const auto &kv : beforeDisk) okKeys.insert(keyOfBytes(kv.second));
            if (editFirst) okKeys.insert(keyOfBytes(mine));  // the unpublished bytes: in place, or moved to the name that keeps them
            okKeys.insert(keyOfRecipe(ver.change().recipe));
            for (const std::string &k : editedKeys) okKeys.insert(k);   // the person's edit of a newer file, made after the plan
            if (kind == 2) {
                const State then = ds.stateAsOf(moment);
                for (const auto &kv : then.files) okKeys.insert(keyOfRecipe(kv.second.recipe()));
            }
            for (const auto &kv : scanVisible(d)) {
                if (kv.second.dir) continue;
                if (isTempName(kv.first)) fail("restore", kv.first, "a temporary file is left after a stopped restore, and the program started again");
                if (!okKeys.count(keyOfBytes(readFile(d.root / kv.first))) && !(kv.first == wrote && beforeDisk.count(kv.first)))
                    fail("restore", kv.first, "a file is neither an old version nor a restored one after a stopped restore");
            }
            History again(*d.dev);
            again.setOptions(ho);
            RestoreControl rc;
            if (kind == 0 || kind == 3) outcome = again.restoreVersion(target0, ver.version, saveAs, rc);
            else if (kind == 1) outcome = again.restoreDeleted(target0, std::string(), rc);
            else {
                ApplyOptions ao;
                ao.removeNewer = removeNewer;
                many = again.applyAsOf(keep, "", ao, rc);
            }
        }
        if (!onlineKeyOf.empty()) {   // the Deletes of online-only names are in this computer's own journal already: they are the person's act (check 1), as for deleteOnlineStep
            JournalReader reader(truth, cr());
            for (const Batch &bt : reader.readAfter(idBefore, seqBefore).value)
                for (const Change &c : bt.changes) {
                    if (c.kind != Change::Delete || c.base.none()) continue;
                    const auto k = onlineKeyOf.find(c.path);
                    if (k == onlineKeyOf.end()) continue;
                    userDeleted[d.idx][c.path] = "restore-removal";
                    removedKeys.insert({c.path, k->second});
                    freedLog[d.idx].erase(c.path);
                    goneSinceSettle.push_back(c.path);
                    ++nRestoreOnlineRemoved;
                }
        }
        ++nRestoreFinished;
        if (kind == 2 && !many.status.ok()) fail("restore", "", "applying the plan failed: " + many.status.message);
        if (kind == 2 && many.leftOut != 0 && d.left.empty()) fail("restore", "", d.name + " counted left-out files with an empty Leave Out list", 1u << d.idx);
        const bool placedOne = kind != 2 && (outcome.result == RestoreResult::Restored || outcome.result == RestoreResult::AlreadyThere);
        if (editFirst) {
            // However often it was stopped and tried again, the unpublished bytes were kept once, never twice.
            int copies = 0;
            for (const auto &kv : scanVisible(d))
                if (!kv.second.dir && kv.first != wrote && !beforeDisk.count(kv.first) && !isTempName(kv.first) && keyOfBytes(readFile(d.root / kv.first)) == keptBytesKey &&
                    (kv.first.find(" (changed on ") != std::string::npos || kv.first.find(" (kept copy ") != std::string::npos))
                    ++copies;
            if (copies > 1) fail("restore", wrote, "the unpublished bytes were kept " + std::to_string(copies) + " times (point " + point + ", interrupt " + std::to_string(interrupt) + ")");
        }
        if (kind != 2 && !placedOne && outcome.result != RestoreResult::MissingPiece && outcome.result != RestoreResult::InTheWay &&
            outcome.result != RestoreResult::NameNotAllowed && outcome.result != RestoreResult::OutsideFolder)
            fail("restore", target0, "a restore that nothing stopped did not finish: result " + std::to_string(int(outcome.result)) + " " + outcome.detail);
        if (kind != 2 && outcome.result == RestoreResult::MissingPiece && !rotEver && !lostBy(ver))
            fail("restore", target0, "a version said a piece is missing, and no step lost one: " + outcome.detail);
        if (placedOne) {
            expect[wrote] = keyOfRecipe(ver.change().recipe);
            if (!outcome.keptAs.empty()) {
                kept = outcome.keptAs;
                if (!editFirst) fail("restore", wrote, "bytes were kept as a copy, but nothing unpublished was there");
                ledgerMove(d, wrote, kept);
            } else if (editFirst && keyOfBytes(mine) != expect[wrote]) {
                // A stopped restore may already have moved the edit to its kept name: the second call finds the file placed
                // and says nothing of it. The bytes must then be on the disk under another name, and every computer must get them.
                if (stopped)
                    for (const auto &kv : scanVisible(d))
                        if (kept.empty() && !kv.second.dir && kv.first != wrote && !beforeDisk.count(kv.first) && !isTempName(kv.first) && keyOfBytes(readFile(d.root / kv.first)) == keptBytesKey) kept = kv.first;
                if (!kept.empty()) ledgerMove(d, wrote, kept);
                else ledgerErase(d, wrote);
                if (kept.empty() && !inJournals(wrote, keptBytesKey)) {
                    std::string where = "nowhere on disk";
                    for (const auto &kv : scanVisible(d))
                        if (!kv.second.dir && !beforeDisk.count(kv.first) && keyOfBytes(readFile(d.root / kv.first)) == keptBytesKey) where = kv.first;
                    fail("restore", wrote, "an unpublished edit was overwritten and is in no version (interrupt " + std::to_string(interrupt) + " at " + point + ", stopped " + std::to_string(stopped) + ", result " + std::to_string(int(outcome.result)) + "; the bytes are " + where + ")");
                }
            }
        }
        if (kind == 2) {
            const State then = ds.stateAsOf(moment);
            for (const auto &kv : then.files) {
                const FileFacts f = fileFacts(d.root / kv.first);
                if (f.kind == FileFacts::File && !isTempName(kv.first) && !isLeft(d, kv.first)) expect[kv.first] = keyOfRecipe(kv.second.recipe());
                if (expect.count(kv.first) && !shadowOrigin(then, kv.first).empty()) { derived[kv.first] = {shadowOrigin(then, kv.first), expect[kv.first]}; shadowStepActive = true; }
            }
            if (!removeNewer)
                for (const std::string &n : newerBefore)
                    if (beforeDisk.count(n) && fileFacts(d.root / n).kind == FileFacts::Missing) fail("restore", n, "a file that is newer than the moment was removed by a restore to a moment");
            if (removeNewer) {
                // What was safe in the drive has left this folder; what was not is still here with its bytes.
                nNewerMoved += many.movedToDeleted;
                nNewerKept += many.newerKept;
                // The engine says which it kept (a file this computer has no record of syncing stays: taking it out would journal nothing).
                for (const RestoreOutcome &o : many.failures)
                    if (o.result == RestoreResult::NewerKept && newerSafe.count(o.path)) {
                        newerUnsafe[o.path] = newerSafe[o.path];
                        newerSafe.erase(o.path);
                    }
                for (const RestoreOutcome &o : many.failures)
                    if (o.result == RestoreResult::NewerKept && newerOnlineDel.count(o.path))
                        fail("restore", o.path, "an online-only newer file whose bytes are in the drive was kept by a restore to a moment: " + o.detail, 1u << d.idx);
                for (const auto &kv : newerOnlineDel) newerSafe[kv.first] = kv.second;   // from here the same oracle: gone from the drive, listed as deleted everywhere, bytes in a version
                for (const auto &kv : newerSafe) {
                    // Taken out: Missing, or a folder the moment has there (the restore itself made it where the file stood).
                    const FileFacts now = fileFacts(d.root / kv.first);
                    if (now.kind != FileFacts::Missing && !(now.kind == FileFacts::Folder && then.folders.count(kv.first)))
                        fail("restore", kv.first, "a newer file whose bytes are in the drive was not taken out by a restore to a moment (moved " + std::to_string(many.movedToDeleted) + ", kept " + std::to_string(many.newerKept) + ", interrupt " + std::to_string(interrupt) + ")");
                }
                for (const auto &kv : newerUnsafe) {
                    const FileFacts f = fileFacts(d.root / kv.first);
                    if (f.kind != FileFacts::File || keyOfBytes(readFile(d.root / kv.first)) != kv.second)
                        fail("restore", kv.first, "a newer file with bytes that are in no version was removed or changed by a restore to a moment (now " + std::to_string(int(f.kind)) + " " + (f.kind == FileFacts::File ? keyOfBytes(readFile(d.root / kv.first)).substr(0, 20) : std::string()) + ", was " + kv.second.substr(0, 20) + ", moved " + std::to_string(many.movedToDeleted) + ", kept " + std::to_string(many.newerKept) + ", stopped " + std::to_string(stopped) + ")");
                }
            }
            // Only what really came back is expected everywhere; a path that a folder or a link blocked is left out.
            for (auto it = expect.begin(); it != expect.end();)
                it = (fileFacts(d.root / it->first).kind == FileFacts::File && keyOfBytes(readFile(d.root / it->first)) == it->second) ? std::next(it) : expect.erase(it);
        }
        // A rotted piece may still be in the bucket until a check heals it: a computer may then be unable to rebuild a
        // file, for a reason that has nothing to do with the restore. The history check below does not depend on that.
        // A piece the sim has destroyed for good (in `lost`) stays rotted forever and is not a reason to skip: only a restore of what
        // needed it is set aside; damage that a check can still repair blocks full verification as before.
        const bool repairable = !rotAllLost(rotted, lost);
        const bool converged = lightConverge();
        const bool needsLost = converged && kind != 2 && lostBy(ver);
        if (converged && kind == 2 && !lost.empty()) {
            // A whole day: a file that needed a lost piece is set aside, every other file is checked.
            const State then = ds.stateAsOf(moment);
            for (const auto &kv : then.files)
                for (const RecipePiece &p : kv.second.recipe().pieces)
                    if (lost.count(p.fp)) { if (expect.erase(kv.first)) ++nRestoreAsideFiles; break; }
        }
        const bool sound = converged && !repairable && !needsLost;
        if (!sound) {
            const VersionKeys later = versionKeys();
            for (const auto &v : before)
                if (!later.count(v)) fail("restore", v.first, "a version that existed before a restore is missing afterward");
            if (!repairable && (needsLost || !converged)) ++nRestoreAside;
            return;
        }  // a file of the drive needs a piece lost for good: the folders may differ for that reason
        if (!derived.empty()) settleDerived(derived, expect);
        for (const auto &e : expect) {
            for (auto &dp : devs) {
                if (isLeft(*dp, e.first)) continue;   // that computer leaves the name out: it neither got the restored file nor lost its own
                const FileFacts f = fileFacts(dp->root / e.first);
                if (f.kind == FileFacts::Folder && folderHoldsLeftOutFile(diskFiles(dp->root), dp->left, e.first)) continue;   // a folder that holds the computer's own left-out files stays, and the drive's file waits
                if (f.kind == FileFacts::Missing && onRuleOff(*dp, e.first) && !diskHad[dp->idx].count(e.first)) continue;   // online-only there: a name that computer never had stays off its disk
                if (f.kind != FileFacts::File) {
                    std::string hist;
                    {
                        DriveState dbg;
                        readAll(dbg);
                        for (const HistoryEntry &he : dbg.history(e.first))
                            hist += std::string("\n    ") + (he.kind == Change::Put ? "put " : he.kind == Change::Delete ? "delete " : "folder ") + he.deviceName + " clock " + std::to_string(he.lamport) + " " + keyOfRecipe(he.recipe).substr(0, 20);
                        const State st = dbg.state();
                        hist += "\n    state has it: " + std::to_string(st.files.count(e.first)) + ", folder: " + std::to_string(st.folders.count(e.first));
                    }  // a later conflict or folder swap during the settle may have moved it
                    fail("restore", e.first, dp->name + " has no file where a restore put one (restored on " + d.name + ", result " + std::to_string(int(outcome.result)) + ", interrupt " + std::to_string(interrupt) + ", edited first " + std::to_string(editFirst) + ", on the restoring computer: " + std::to_string(int(fileFacts(d.root / e.first).kind)) + ")" + hist, 1u << dp->idx);
                }
                if (keyOfBytes(readFile(dp->root / e.first)) != e.second) {
                    std::string hist;
                    DriveState dbg;
                    readAll(dbg);
                    for (const HistoryEntry &he : dbg.history(e.first))
                        hist += std::string("\n    ") + (he.kind == Change::Put ? "put " : he.kind == Change::Delete ? "delete " : "folder ") + he.deviceName + " clock " + std::to_string(he.lamport) + " " + keyOfRecipe(he.recipe).substr(0, 20);
                    fail("restore", e.first, dp->name + " does not hold exactly the restored bytes after a full sync (wanted " + e.second.substr(0, 20) + ", has " +
                                                 keyOfBytes(readFile(dp->root / e.first)).substr(0, 20) + ", restored on " + d.name + ", result " + std::to_string(int(outcome.result)) + ", interrupt " + std::to_string(interrupt) + ")" + hist, 1u << dp->idx);
                }
            }
        }
        if (kind == 2 && removeNewer) {
            // After a full sync every computer lacks each file that was taken out, lists it as deleted, and has its bytes. A path with more
            // than one live version is never taken out (it is kept), so a path that was taken out must not come back as a file at all.
            std::set<std::string> cameBack;
            {
                DriveState later;
                readAll(later);
                const State st = later.state();
                for (const auto &kv : newerSafe) {
                    auto h = st.files.find(kv.first);
                    if (h == st.files.end()) {
                        if (st.folders.count(kv.first)) cameBack.insert(kv.first);   // the name is a folder now: it is not listed as a deleted file
                        continue;
                    }
                    std::string hist;
                    for (const HistoryEntry &he : later.history(kv.first))
                        hist += std::string("\n    ") + (he.kind == Change::Put ? "put " : he.kind == Change::Delete ? "delete " : "folder ") + he.deviceName + " clock " + std::to_string(he.lamport) + " " + keyOfRecipe(he.recipe).substr(0, 20);
                    fail("restore", kv.first, "a file that a restore to a moment moved to Deleted Files is a file of the drive again after a full sync (moved " + std::to_string(many.movedToDeleted) + ", kept " + std::to_string(many.newerKept) + ", stopped " + std::to_string(stopped) + ", on " + d.name + " now: " + std::to_string(int(fileFacts(d.root / kv.first).kind)) + ")" + hist);
                }
            }
            for (const auto &kv : newerSafe) {
                if (cameBack.count(kv.first)) continue;
                if (!inJournals(kv.first, kv.second)) fail("restore", kv.first, "the bytes of a file taken out by a restore to a moment are in no version");
                for (auto &dp : devs) {
                    if (isLeft(*dp, kv.first)) continue;   // it leaves the name out: its own file there is not touched
                    ++nNewerChecked;
                    if (fileFacts(dp->root / kv.first).kind == FileFacts::File)
                    {
                        std::string hist;
                        DriveState dbg;
                        readAll(dbg);
                        for (const HistoryEntry &he : dbg.history(kv.first))
                            hist += std::string("\n    ") + (he.kind == Change::Put ? "put " : he.kind == Change::Delete ? "delete " : "folder ") + he.deviceName + " clock " + std::to_string(he.lamport) + " " + keyOfRecipe(he.recipe).substr(0, 20);
                        fail("restore", kv.first, dp->name + " still has a file that a restore to a moment took out, after a full sync (" + dp->name + " has " + keyOfBytes(readFile(dp->root / kv.first)).substr(0, 20) + ", it held " + kv.second.substr(0, 20) + ", moved " + std::to_string(many.movedToDeleted) + ", stopped " + std::to_string(stopped) + ", the head at the plan " + headAtPlan[kv.first].substr(0, 20) + ", the drive's head " + (dbg.state().files.count(kv.first) ? keyOfRecipe(dbg.state().files.at(kv.first).recipe()).substr(0, 20) : std::string("none")) + ")" + hist, 1u << dp->idx);
                    }
                }
            }
            if (!newerSafe.empty()) {
                for (auto &dp : devs) {
                    if (!dp->dev) continue;
                    History hd(*dp->dev);
                    std::set<std::string> listed;
                    DeletedCursor cur;
                    for (;;) {
                        auto page = hd.deleted("", cur, 500);
                        if (!page.ok()) break;
                        for (const DeletedFile &x : page.value.items) listed.insert(x.path);
                        if (!page.value.more) break;
                        cur = page.value.next;
                    }
                    for (const auto &kv : newerSafe)
                        if (!cameBack.count(kv.first) && !listed.count(kv.first)) fail("restore", kv.first, dp->name + " does not list a file that a restore to a moment took out as deleted", 1u << dp->idx);
                }
            }
        }
        if (!kept.empty()) {
            for (auto &dp : devs) {
                if (isLeft(*dp, kept)) continue;
                if (fileFacts(dp->root / kept).kind != FileFacts::File || keyOfBytes(readFile(dp->root / kept)) != keptBytesKey)
                    fail("restore", kept, dp->name + " lost the unpublished bytes that a restore kept as a copy", 1u << dp->idx);
            }
        }
        const VersionKeys after = versionKeys();
        for (const auto &v : before)
            if (!after.count(v)) fail("restore", v.first, "a version that existed before a restore is missing afterward");
        ++nRestoreVerified;  // every computer was looked at, after a full sync that ended with verify
        if (anyOn()) checkSameOnline(); else checkSame();
        if (anyOn()) checkTempOnline(); else checkTemp();
    }
    void restoreStepOnlineDayWatched(Dev &d) {
        restoreWatch = &d;
        const uint64_t lostBefore = nConvergeLost;
        try {
            restoreStepOnlineDay(d);
        } catch (const Fail &f) {
            if (!restoreHoldRoute(d, f)) throw;
        }
        if (nConvergeLost != lostBefore) ++nRestoreLost;
        if (restoreWatch) restoreWatchEnd();
    }
    bool onStep(Dev &d) {
        const uint64_t r = rnd(1000);
        if (r < 10) policyStep(d);
        else if (r < 14) policyRotStep(d);
        else if (r < 18) featureOffRestartStep(d);
        else if (r < 24) setFolderOffStep(d);
        else if (r < 54) freeStep(d);
        else if (r < 64) loseLastBatchStep(d);
        else if (r < 72) restorePrefeatureStep(d);
        else if (r < 77) deleteIndexStep(d);
        else if (r < 83) loseStateStep(d);
        else if (r < 91) loseSnapshotStep(d);
        else if (r < 110) hydrateStep(d);
        else if (r < 122) retireIdentityStep(d);
        else if (r < 160) folderRenameStep(d);
        else if (r < 172) renameNegativeStep(d);
        else if (r < 184) deleteOnlineStep(d);
        else if (r < 194) ownRenameStep(d);
        else if (r < 206) moveOnlineStep(d);
        else return false;
        return true;
    }

    // A computer loses its records: the program stops, its snapshot is removed (and sometimes the doubt marker and the placing record
    // too), and the program starts again on the same folders: every file is still there, and nothing says who wrote it. What it
    // does with a file that the drive deleted meanwhile is judged by "no-comeback" (see noteJournalPut).
    void stateLossStep(Dev &d) {
        std::error_code ec;
        d.dev.reset();
        d.checkKnown = true;
        fs::remove(d.state / "snapshot", ec);
        d.entries.clear(); d.away.clear(); d.entriesBlind = true;
        // The doubt marker stays (only the snapshot is lost): a marker from an earlier, unfinished doubt window lists paths as "put or
        // pulled since", and the engine must not trust that list for a snapshot lost a second time (it drops it).
        const bool placingToo = chance(25);
        if (placingToo) fs::remove(d.state / "placing", ec);
        d.stateLost = true;
        ++nStateLoss;
        logDev(d, std::string("loses its snapshot and state") + (placingToo ? " (and the placing record)" : "") + "; its files stay");
        net(d, "sprg"[rnd(4)], Fault::None);
    }
    // A checkpoint in the bucket is damaged, removed, copied under another name, or forged: a checkpoint of
    // the wrong kind for the drive, one with huge counts, and one that is ahead of a journal (it holds a batch
    // that the journal does not have). Every computer that joins must skip it and read the journals, and end
    // exactly where one that never saw a checkpoint ends (checkJoin). Nothing here is ever put back.
    // `atJoin`: made just before a computer joins, to be the newest name in the bucket (the first one tried) and
    // taken away again after it: a forged copy of the newest real checkpoint under another writer, one that is
    // ahead of a journal by up to 30 batches, one of the wrong kind, or one with huge counts.
    void checkpointRotStep(bool atJoin = false) {
        std::vector<std::string> keys;
        for (const auto &kv : mem.objects)
            if (kv.first.compare(0, 11, "checkpoint/") == 0 && !(atJoin && forgedCkpt.count(kv.first))) keys.push_back(kv.first);
        if (keys.empty()) return;
        const std::string key = atJoin ? keys.back() : pick(keys);
        uint64_t total = 0;
        DeviceId writer{};
        if (!parseCheckpointKey(key, total, writer)) return;
        DeviceId fake{};
        for (auto &b : fake) b = atJoin ? uint8_t(0xFF) : uint8_t(g() >> 20);
        const bool sameTotal = atJoin || chance(40);  // another writer's name, or a total that does not add up
        const std::string fakeKey = checkpointKey(sameTotal ? total : total + 1 + rnd(3), fake);
        Bytes &o = mem.objects[key];
        const unsigned how = atJoin ? unsigned(3 + rnd(4)) : unsigned(rnd(7));
        auto made = [&](const std::string &k) { forgedCkpt.insert(k); if (atJoin) tempForged.push_back(k); };
        ckptRotEver = true;
        ++nCkptRot;
        if (how == 0) {
            o[size_t(rnd(o.size()))] ^= uint8_t(1u << rnd(8));
            forgedCkpt.insert(key);
            log(~0u, "a bit flips in the checkpoint " + key.substr(11, 12));
        } else if (how == 1) {
            o.resize(o.size() / 2);
            forgedCkpt.insert(key);
            log(~0u, "the checkpoint " + key.substr(11, 12) + " is cut in half");
        } else if (how == 2) {
            mem.objects.erase(key);
            log(~0u, "the checkpoint " + key.substr(11, 12) + " is removed");
        } else if (how == 3) {  // the same bytes under another name: the total no longer adds up (and on an encrypted drive the name is sealed in)
            const Bytes copy = o;
            mem.objects[fakeKey] = copy;
            if (plantKeys.count(key)) plantKeys.insert(fakeKey);  // a copy of the sim's own unsealed checkpoint
            if (atJoin) tempForged.push_back(fakeKey);
            if (forgedCkpt.count(key) || encrypted || !sameTotal) forgedCkpt.insert(fakeKey);  // a plain drive's copy of a good one under another writer is the same bytes
            log(~0u, "the checkpoint " + key.substr(11, 12) + " is copied to the name " + fakeKey.substr(11, 12));
        } else if (how == 4 || how == 5 || how == 6) {
            auto content = decodeCheckpoint(o, key, cr());
            if (!content.ok()) return;
            std::vector<CheckpointSource> src;
            size_t at = 0;
            for (const auto &p : content.value.positions) {
                CheckpointSource cs;
                cs.device = p.first;
                for (uint64_t i = 0; i < p.second; ++i) cs.batches.push_back(std::make_shared<const Batch>(content.value.batches[at++]));
                src.push_back(std::move(cs));
            }
            if (how == 4) {  // ahead of a journal: one more batch than the computer has written, with a folder nobody made
                CheckpointSource &victim = src[size_t(rnd(src.size()))];
                for (uint64_t k = atJoin ? 1 + rnd(30) : 1; k > 0; --k) {
                    Batch extra = *victim.batches.back();
                    extra.sequence += 1;
                    extra.lamport += 1;
                    extra.changes.clear();
                    Change c;
                    c.kind = Change::Folder;
                    c.path = "zz forged folder " + std::to_string(rnd(1000));
                    extra.changes.push_back(c);
                    extra.packs.clear();
                    victim.batches.push_back(std::make_shared<const Batch>(std::move(extra)));
                }
                uint64_t t = 0;
                for (const auto &cs : src) t += cs.batches.size();
                const std::string k2 = checkpointKey(t, fake);
                auto obj = encodeCheckpoint(src, k2, cr());
                if (!obj.ok()) return;
                mem.objects[k2] = obj.value;
                made(k2);
                log(~0u, "a checkpoint with a batch the journal of " + toHex(victim.device).substr(0, 8) + " does not have is forged");
            } else if (how == 5) {  // the wrong kind for the drive
                auto other = OwnedCrypto::make(DriveKey::generate());
                const std::string k2 = checkpointKey(total, fake);
                auto obj = encodeCheckpoint(src, k2, encrypted ? nullptr : other->crypto());
                if (!obj.ok()) return;
                mem.objects[k2] = obj.value;
                made(k2);
                if (encrypted) plantKeys.insert(k2);  // unsealed, with names in it: the secrecy check leaves the sim's own plants alone
                log(~0u, std::string("a checkpoint of the wrong kind (") + (encrypted ? "plain" : "sealed") + ") is forged");
            } else {  // counts in the millions
                Bytes b = {'J', 'D', 'C', 'K', 'P', 'T', 0x1A, '\n', 1, 0, 0, 0};
                const uint32_t n = 0xFFFFFFF0u - uint32_t(rnd(1000));
                for (int i = 0; i < 4; ++i) b.push_back(uint8_t(n >> (8 * i)));
                const std::string k2 = checkpointKey(total + 1, fake);
                mem.objects[k2] = encrypted ? seal(*crypto->crypto()->key, Purpose::Journals, b, checkpointAssociated(k2)) : b;
                made(k2);
                log(~0u, "a checkpoint with a billion computers is forged");
            }
        }
    }
    // A file changes in place, keeping its size and its modification time.
    void quietEditStep(Dev &d) {
        std::vector<std::string> files;
        for (const auto &kv : scan(d.root))
            if (!kv.second.dir && kv.second.size > 0 && !isTempName(kv.first)) files.push_back(kv.first);
        if (files.empty()) return;
        const std::string p = pick(files);
        const FileFacts before = fileFacts(d.root / p);
        Bytes b = readFile(d.root / p);
        const Bytes original = b;
        b[size_t(rnd(b.size()))] ^= uint8_t(1 + rnd(255));
        {
            std::ofstream o(d.root / p, std::ios::binary | std::ios::trunc);
            o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
            if (!o) return;
        }
        setModifiedTime(d.root / p, before.mtimeMs);
        // With the pretend clock nothing counts as changed just now, so the change time must differ.
        for (int tries = 0; before.changeNs != 0 && fileFacts(d.root / p).changeNs == before.changeNs && tries < 500; ++tries) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            setModifiedTime(d.root / p, before.mtimeMs);
        }
        if (before.changeNs != 0 && fileFacts(d.root / p).changeNs == before.changeNs) {
            // The system never moved the change time (a coarse clock, or a time set that does not count): no program could
            // see this edit, so it is taken back: the old bytes and the old time.
            std::ofstream o(d.root / p, std::ios::binary | std::ios::trunc);
            o.write(reinterpret_cast<const char *>(original.data()), std::streamsize(original.size()));
            o.close();
            setModifiedTime(d.root / p, before.mtimeMs);
            return;
        }
        ledgerNote(d, p, b, before.executable);
        logUserWrote(d, p, keyOfBytes(b));
        ++nQuiet;
        logDev(d, "changes " + p + " in place, keeping its size and time");
    }
    // A byte of the data area of a stored pack changes, as a failing disk or a careless tool would do.
    void rotStep() {
        Scope prof("rotStep");
        // Mostly a piece a computer holds in a file now (so the repair has someone to come from);
        // sometimes any pack at all (old pieces nobody needs, or the only copy of a deleted file's).
        std::string key;
        uint64_t at = 0;
        bool found = false;
        if (chance(75)) {
            Dev &d = *devs[size_t(rnd(devs.size()))];
            std::vector<std::string> files;
            for (const auto &kv : scan(d.root))
                if (!kv.second.dir && kv.second.size > 0 && !isTempName(kv.first)) files.push_back(kv.first);
            if (!files.empty()) {
                auto cut = cutRecipe(d.root / pick(files), cr());
                PieceIndex index;
                if (cut.ok() && !cut.value.pieces.empty() && index.rebuild(mem, nullptr, cr()).ok()) {
                    PieceLocation where;
                    if (index.find(pick(cut.value.pieces).fp, where)) {
                        key = where.packKey;
                        at = where.offset + rnd(where.length);
                        found = true;
                    }
                }
            }
        }
        if (!found) {
            std::vector<std::string> packs;
            for (const auto &kv : mem.objects)
                if (kv.first.compare(0, 6, kPackPrefix) == 0) packs.push_back(kv.first);
            if (packs.empty()) return;
            key = pick(packs);
        }
        auto idx = readPackIndex(mem, key, cr());
        if (!idx.ok() || idx.value.empty()) return;
        Bytes &obj = mem.objects[key];
        PackTrailer tr;
        const uint64_t keep = std::min<uint64_t>(obj.size(), kPackTrailerSize);
        if (!parseTrailer(Bytes(obj.end() - long(keep), obj.end()), obj.size(), tr, cr()).ok() || tr.indexOffset == 0) return;
        if (!found) at = rnd(tr.indexOffset);
        obj[size_t(at)] ^= uint8_t(1 + rnd(255));
        for (const PackEntry &e : idx.value)
            if (at >= e.offset && at < e.offset + e.length) { rotted.insert({key, e.fp}); everRotted.insert({key, e.fp}); nlpGood.erase({key, e.fp}); }
        rotEver = true;
        ++nRot;
        log(~0u, "a stored pack rots at byte " + std::to_string(at) + ": " + key.substr(6, 12));
    }
    // The computers the roster names to a reader that walks it from number 1 (it stops at the first missing number).
    std::set<DeviceId> rosterNamed(uint64_t above = 0) {
        std::set<DeviceId> out;
        for (uint64_t n = 1;; ++n) {
            auto it = mem.objects.find(rosterKey(n));
            if (it == mem.objects.end()) break;
            auto e = decodeRosterEntry(it->second, n, cr());
            if (e.ok() && n > above) out.insert(e.value);
        }
        return out;
    }
    // After an entry is lost or overwritten, a name written at a number a reader has already passed is not
    // seen by it: only entries above this number are promised.
    uint64_t rosterHoleBelow = 0;
    uint64_t rosterTop() {
        uint64_t n = 0;
        while (mem.objects.count(rosterKey(n + 1))) ++n;
        return n;
    }
    bool hasBatches(const DeviceId &id) {
        JournalReader reader(truth, cr());
        auto top = reader.highestSequence(id);
        return top.ok() && top.value > 0;
    }
    void noteOwed(Dev &d) {
        if (!rosterNamed(rosterHoleBelow).count(d.dev->id()) || !hasBatches(d.dev->id())) return;
        for (auto &q : devs)
            if (q.get() != &d && !q->down) owed[q->idx].insert(d.dev->id());
    }
    void countNamesWithNoJournal(Dev &d) {
        for (const DeviceId &n : rosterNamed())
            if (n != d.dev->id() && !hasBatches(n)) ++asksOfNameWithNoJournal[{d.idx, n}];
    }
    void checkOwed(Dev &d) {
        std::set<DeviceId> due;
        due.swap(owed[d.idx]);
        for (const DeviceId &p : due) {
            uint64_t seq;
            if (p == d.dev->id() || d.dev->knownSequence(p, seq)) { ++nRosterOwed; continue; }
            auto it = asksOfNameWithNoJournal.find({d.idx, p});
            if (it != asksOfNameWithNoJournal.end() && it->second >= int(kRosterProbationAsks)) continue;  // dropped before it had a journal: the list brings it
            fail("roster-missed", "", d.name + " polled without a search, but does not know " + toHex(p).substr(0, 8) + ", which published and is named in the roster", 1u << d.idx);
        }
    }
    // The roster is only a hint, so anything may happen to it: an entry is removed (a lost write), a bit flips,
    // an entry is cut short, an entry names a computer that does not exist, junk stands at the next number, or
    // one computer's reads of it are stale for a few asks. Every computer must still find every other, by the
    // list, and publish and read exactly as without it.
    void rosterStep(Dev &d) {
        std::vector<std::string> keys;
        for (const auto &kv : mem.objects)
            if (kv.first.compare(0, 7, "roster/") == 0) keys.push_back(kv.first);
        ++nRoster;
        const unsigned how = unsigned(rnd(7));
        owed.clear();  // a damaged roster delays discovery to the next list
        if (how == 0 || how == 6) rosterHoleBelow = std::max(rosterHoleBelow, rosterTop() + 1);
        if (how == 6 && !keys.empty() && d.dev) {
            // The computer starts again on a store that ignores "only if absent" and shows it no entries: its
            // name goes over an entry that is there.
            d.dev.reset();
            d.checkKnown = true;
            d.store->staleRoster = 1000;
            d.store->ignoreCondition = true;
            log(~0u, "a roster put overwrites an existing entry (" + d.name + " starts again)");
            net(d, 'p', Fault::None);
            d.store->staleRoster = 0;
            d.store->ignoreCondition = false;
            return;
        }
        if (how >= 5 || keys.empty()) {
            d.store->staleRoster = 1 + int(rnd(3));
            logDev(d, "its next reads of the roster are stale");
            net(d, "sprg"[rnd(4)], Fault::None);
            d.store->staleRoster = 0;
            return;
        }
        const std::string key = pick(keys);
        if (how == 0) {
            mem.objects.erase(key);
            log(~0u, "the roster entry " + key.substr(7) + " is lost");
        } else if (how == 1) {
            Bytes &o = mem.objects[key];
            o[size_t(rnd(o.size()))] ^= uint8_t(1u << rnd(8));
            log(~0u, "a bit flips in the roster entry " + key.substr(7));
        } else if (how == 2) {
            Bytes &o = mem.objects[key];
            o.resize(size_t(rnd(o.size())));
            log(~0u, "the roster entry " + key.substr(7) + " is cut short");
        } else {
            uint64_t n = 1;
            while (mem.objects.count(rosterKey(n))) ++n;
            const DeviceId ghost = freshJunkId();
            mem.objects[rosterKey(n)] = how == 3 ? encodeRosterEntry(ghost, n, cr()) : Bytes(size_t(1 + rnd(60)), uint8_t(rnd(256)));
            log(~0u, how == 3 ? "the roster names a computer that does not exist, at " + rosterKey(n).substr(7)
                              : "junk stands in the roster at " + rosterKey(n).substr(7));
        }
    }
    // An object in a journal folder of a computer that does not exist.
    void junkStep() {
        DeviceId id{};
        for (auto &b : id) b = uint8_t(rnd(256));
        junkIds.insert(id);
        Bytes junk(size_t(1 + rnd(40)));
        for (auto &b : junk) b = uint8_t(rnd(256));
        mem.put(chance(70) ? journalKey(id, 1 + rnd(3)) : std::string(kJournalPrefix) + toHex(id) + "/notabatch", junk);
        ++nJunk;
        log(~0u, "junk object in the journal folder of " + toHex(id).substr(0, 8));
    }
    // ---- the faults of an encrypted drive
    DeviceId freshJunkId() {
        DeviceId id{};
        for (auto &b : id) b = uint8_t(rnd(256));
        junkIds.insert(id);
        return id;
    }
    // A journal object of a real computer that nothing has damaged yet.
    std::vector<std::string> realJournalKeys() {
        std::vector<std::string> keys;
        for (const auto &kv : mem.objects) {
            DeviceId id;
            uint64_t seq;
            if (kv.first.compare(0, std::strlen(kJournalPrefix), kJournalPrefix) == 0 && parseJournalKey(kv.first, id, seq) &&
                !junkIds.count(id) && !truth.over.count(kv.first))
                keys.push_back(kv.first);
        }
        return keys;
    }
    // Journal bits that were flipped are put back (the next check, or a probe, wants every computer to be able to read).
    void healFlips() {
        for (const auto &kv : truth.over) mem.objects[kv.first] = kv.second;
        if (!truth.over.empty()) log(~0u, "the flipped journal batches are put back");
        truth.over.clear();
    }
    // Everything brought back and settled; false if a file of the drive needs a piece that is lost for good.
    bool converge() {
        bool convergence = true;
        if (rotEver) {
            wake();
            verifyAll();
        }
        settleAndCheck();
        if (rotEver) {
            verifyAll();  // a computer that only just got the file can now give its pieces back
            settleAndCheck();
            convergence = checkRot();
        } else {
            verifyAll();  // nothing is damaged: it must find nothing
        }
        if (restoreWatch) restoreWatchStart();
        if (!convergence) ++nConvergeLost;
        return convergence;
    }
    // The cheap form of converge, for the planted-batch faults: everybody back and settled, with no
    // verify() and no rot accounting (the next check does those). False if a file of the drive needs a
    // piece that a rot or flip made unreadable and that no verify() has stored again yet: then the
    // folders may differ for a reason that has nothing to do with the planted batch.
    bool lightConverge() {
        const bool converged = lightConvergeBody();
        if (plantRestoreDev) plantRestore(*plantRestoreDev);
        return converged;
    }
    bool lightConvergeBody() {
        if (restoreWatch) restoreWatchEnd();
        settleAndCheck();
        if (!rotEver) verifyAll();  // nothing is damaged: it must find nothing
        if (rotted.empty()) return true;
        DriveState ds;
        readAll(ds);
        std::set<Fingerprint> bad;
        for (const auto &r : rotted) bad.insert(r.second);
        for (const auto &kv : ds.state().files)
            for (const RecipePiece &p : kv.second.recipe().pieces)
                if (bad.count(p.fp)) return false;
        return true;
    }
    // An object was planted in a journal folder: no reader may take it for a batch, and after every
    // computer has had its turn the drive must be what the sim knows it to be, with nothing deleted.
    void probe(const std::string &key, const Bytes &bytes, const std::string &deleted, bool before) {
        DeviceId id;
        uint64_t seq;
        parseJournalKey(key, id, seq);
        if (decodeBatch(bytes, key, cr()).ok()) fail("planted", key, "a planted or moved batch was accepted as a batch");
        {
            JournalReader reader(mem, cr());
            auto got = reader.readAfter(id, 0);
            if (!got.value.empty()) fail("planted", key, "a journal reader returned a planted or moved batch");
        }
        const bool after = lightConverge();
        if (!before || !after) return;
        if (!deleted.empty())
            for (auto &dp : devs)
                if (!isLeft(*dp, deleted) && !onRuleOff(*dp, deleted) && fileFacts(dp->root / deleted).kind != FileFacts::File) {   // (a computer that leaves the name out never held the drive's file, nor does one that keeps its folder off)
                    if (fileFacts(dp->root / deleted).kind == FileFacts::Folder && folderHoldsLeftOutFile(diskFiles(dp->root), dp->left, deleted)) continue;   // its folder of left-out files stays, and the drive's file waits
                    fail("planted", deleted, "a file was deleted by a planted batch on " + dp->name, 1u << dp->idx);
                }
        if (anyOn()) { checkSameOnline(); checkStateOnline(); }
        else { checkSame(); checkState(); }
    }
    // A sealed batch of a real computer, copied into the journal folder of another computer.
    void movedStep() {
        Scope prof("movedStep");
        healFlips();
        const bool before = lightConverge();
        std::vector<std::string> keys = realJournalKeys();
        if (keys.empty()) return;
        const std::string from = pick(keys);
        const DeviceId id = freshJunkId();
        const std::string to = journalKey(id, 1);
        const Bytes b = mem.objects[from];
        mem.put(to, b);
        ++nMoved;
        log(~0u, "a sealed batch " + from.substr(from.size() - 12) + " of " + from.substr(8, 8) + " is copied to the folder of " + toHex(id).substr(0, 8));
        probe(to, b, "", before);
    }
    // An unsealed batch that deletes a real current file.
    void plainPlantStep() {
        Scope prof("plainPlant");
        healFlips();
        const bool before = lightConverge();
        DriveState ds;
        readAll(ds);
        State st = ds.state();
        std::vector<std::string> cand;
        for (const auto &kv : st.files)
            if (!kv.second.conflictCopy) cand.push_back(kv.first);
        if (cand.empty()) return;
        const std::string path = pick(cand);
        Batch b;
        b.device = freshJunkId();
        b.deviceName = "Planter";
        b.sequence = 1;
        b.lamport = ds.maxLamport() + 1;
        b.timeMs = kClockBase;
        Change c;
        c.kind = Change::Delete;
        c.path = path;
        c.base = st.files[path].version;
        b.changes.push_back(c);
        auto enc = encodeBatch(b);
        if (!enc.ok()) fail("plain-plant", path, "the sim could not encode its batch: " + enc.status.message);
        const std::string key = journalKey(b.device, 1);
        mem.put(key, enc.value);
        plantKeys.insert(key);
        ++nPlain;
        log(~0u, "an unsealed batch deleting " + path + " is planted in the folder of " + toHex(b.device).substr(0, 8));
        probe(key, enc.value, path, before);
    }
    // One bit changes in a sealed journal batch (put back at the next check) or in a sealed pack's index.
    void flipStep() {
        Scope prof("flipStep");
        if (chance(70)) {
            std::vector<std::string> keys = realJournalKeys();
            if (keys.empty()) return;
            const std::string key = pick(keys);
            truth.over[key] = mem.objects[key];
            Bytes &o = mem.objects[key];
            o[size_t(rnd(o.size()))] ^= uint8_t(1u << rnd(8));
            if (decodeBatch(o, key, cr()).ok()) fail("flip", key, "a journal batch with a changed bit was accepted");
            ++nFlipJournal;
            log(~0u, "a bit flips in the sealed batch " + key.substr(key.size() - 12) + " of " + key.substr(8, 8));
            return;
        }
        std::vector<std::string> packs;
        for (const auto &kv : mem.objects)
            if (kv.first.compare(0, 6, kPackPrefix) == 0 && !flippedPacks.count(kv.first)) packs.push_back(kv.first);
        if (packs.empty()) return;
        const std::string key = pick(packs);
        auto idx = readPackIndex(mem, key, cr());
        if (!idx.ok() || idx.value.empty()) return;
        Bytes &obj = mem.objects[key];
        PackTrailer tr;
        const uint64_t keep = std::min<uint64_t>(obj.size(), kPackTrailerSize);
        if (!parseTrailer(Bytes(obj.end() - long(keep), obj.end()), obj.size(), tr, cr()).ok() || tr.indexBytes == 0) return;
        const uint64_t at = tr.indexOffset + rnd(tr.indexBytes);
        obj[size_t(at)] ^= uint8_t(1u << rnd(8));
        if (readPackIndex(mem, key, cr()).ok()) fail("flip", key, "a pack index with a changed bit was accepted");
        for (const PackEntry &e : idx.value) { rotted.insert({key, e.fp}); everRotted.insert({key, e.fp}); nlpGood.erase({key, e.fp}); }
        flippedPacks.insert(key);
        rotEver = true;
        ++nFlipPack;
        log(~0u, "a bit flips in the sealed index of the pack " + key.substr(6, 12));
    }
    // No object of the bucket, in its name or its bytes, holds a name the seed has used.
    // `final`: the last check, which looks at every object again; the others look only at objects that
    // are new or changed since the check before (an object that was clean stays clean, apart from a name
    // the seed first used since, and the final check covers that).
    std::map<std::string, std::pair<size_t, uint64_t>> secrecySeen;  // object -> (size, hash) when last looked at
    static uint64_t quickHash(const Bytes &b) {
        uint64_t h = 0x9E3779B97F4A7C15ULL ^ b.size();
        size_t i = 0;
        for (; i + 8 <= b.size(); i += 8) {
            uint64_t w;
            std::memcpy(&w, b.data() + i, 8);
            h = (h ^ w) * 0xFF51AFD7ED558CCDULL;
            h ^= h >> 32;
        }
        for (; i < b.size(); ++i) h = (h ^ b[i]) * 0x100000001B3ULL;
        return h;
    }
    void checkSecrecy(bool final) {
        Scope prof("secrecy");
        if (!encrypted) return;
        ++nSecrecy;
        std::set<std::string> names = usedNames;
        for (auto &dp : devs) {
            names.insert(dp->name);
            for (const auto &kv : scan(dp->root))
                for (size_t at = 0; at < kv.first.size();) {
                    size_t e = kv.first.find('/', at);
                    if (e == std::string::npos) e = kv.first.size();
                    names.insert(kv.first.substr(at, e - at));
                    at = e + 1;
                }
        }
        for (auto it = names.begin(); it != names.end();) it = it->size() < 6 ? names.erase(it) : std::next(it);
        for (const auto &kv : mem.objects) {
            if (plantKeys.count(kv.first)) continue;  // the sim's own unsealed batch
            const std::pair<size_t, uint64_t> stamp{kv.second.size(), quickHash(kv.second)};
            auto seen = secrecySeen.find(kv.first);
            const bool same = seen != secrecySeen.end() && seen->second == stamp;
            secrecySeen[kv.first] = stamp;
            if (same && !final) continue;
            const std::string_view bytes(reinterpret_cast<const char *>(kv.second.data()), kv.second.size());
            for (const std::string &n : names) {
                if (kv.first.find(n) != std::string::npos) fail("secrecy", kv.first, "the name of an object holds \"" + n + "\"");
                if (bytes.find(n) != std::string_view::npos) fail("secrecy", kv.first, "an object holds the name \"" + n + "\"");
            }
        }
    }

    // Every computer reads the pieces its files need and stores again any that has no good copy.
    void verifyAll() {
        Scope prof("verifyAll");
        for (auto &dp : devs) {
            Dev &d = *dp;
            if (!d.dev) makeDevice(d);
            d.store->arm(0, false, 0);
            NoFlag flag(d);
            auto v = d.dev->verify();
            if (!v.ok()) fail("verify", "", d.name + " verify failed with nothing to blame: " + v.status.message, 1u << d.idx);
            // With no rot or flip ever made, every piece is good: nothing may be condemned.
            else if (!rotEver && v.value.piecesBad != 0)
                fail("verify", "", d.name + " verify condemned " + std::to_string(v.value.piecesBad) + " good piece(s)", 1u << d.idx);
            // A checkpoint is the journals' own batches: with none forged or damaged, verify finds the newest the same.
            else if (!ckptRotEver && v.value.checkpointMismatches != 0)
                fail("verify", "", d.name + " verify found the newest checkpoint different from the journals: " + v.value.checkpointDetail, 1u << d.idx);
            // Never more bad pieces than the damage the sim made (each damaged piece in each pack, once per computer).
            else if (rotEver && v.value.piecesBad > everRotted.size())
                fail("verify", "", d.name + " verify condemned " + std::to_string(v.value.piecesBad) + " pieces, only " + std::to_string(everRotted.size()) + " were damaged", 1u << d.idx);
        }
    }
    // After every computer has checked: a rotted piece must be readable from some pack again if any
    // computer still holds a file that has it (cut from the disk, so this does not depend on the
    // engine's own records). A piece nobody holds is `lost`, and is allowed to stay unreadable; so are
    // the files that need it. Returns false if a file of the drive's current state needs a lost piece,
    // so the checks that compare whole folders are left out for this round.
    bool checkRot() {
        Scope prof("checkRot");
        std::set<Fingerprint> wanted;
        for (const auto &r : rotted) wanted.insert(r.second);
        std::set<Fingerprint> held;
        for (auto &dp : devs)
            for (const auto &kv : scan(dp->root)) {
                if (kv.second.dir || isTempName(kv.first)) continue;
                if (isLeft(*dp, kv.first)) continue;   // a left-out file is not looked at: it is not a source for the drive's pieces
                auto cut = cutRecipe(dp->root / kv.first, cr());
                if (!cut.ok()) continue;
                for (const RecipePiece &p : cut.value.pieces)
                    if (wanted.count(p.fp)) held.insert(p.fp);
            }
        PieceIndex index;
        if (!index.rebuild(mem, nullptr, cr()).ok()) fail("rot", "", "cannot read the packs");
        lost.clear();
        for (const auto &r : removedLastCopy) lost.insert(r.first);  // (taken by the cleaner while nothing needed it; no-lost-piece judges those)
        for (auto it = rotted.begin(); it != rotted.end();) {
            bool readable = false;
            for (const PieceLocation &w : index.locations(it->second))
                if (readPiece(mem, w, it->second, cr()).ok()) { readable = true; break; }
            if (readable) { it = rotted.erase(it); continue; }
            if (held.count(it->second))
                fail("rot", toHex(it->second).substr(0, 12), "a rotted piece that a computer still holds was not stored again by verify()");
            lost.insert(it->second);
            ++it;
        }
        if (lost.empty()) return true;
        DriveState ds;
        readAll(ds);
        for (const auto &kv : ds.state().files)
            for (const RecipePiece &p : kv.second.recipe().pieces)
                if (lost.count(p.fp)) return false;
        return true;
    }

    // ---- a whole step
    void doStep() {
        Scope prof("doStep");
        ++step;
        // time passes for computers that are off
        for (auto &dp : devs) {
            Dev &d = *dp;
            if (d.down && --d.downLeft <= 0) {
                d.down = false;
                logDev(d, "starts again");
            }
            if (d.offline && --d.offlineLeft <= 0) {
                d.offline = false;
                logDev(d, "is back online");
            }
        }
        std::vector<Dev *> up;
        for (auto &dp : devs) if (!dp->down) up.push_back(dp.get());
        if (up.empty()) return;
        Dev &d = *up[size_t(rnd(up.size()))];
        if (opt.retention && retentionStep(d)) return;  // (no draw at all without the option)
        if (opt.folderChoice && d.onCapable && onStep(d)) return;  // (no draw at all on a computer that is off)
        if (anyFaultOn()) {
            // Each fault is rare: out of 1000 steps about 8, 8, 12, 4, 2, 25 (cache-rot), 12 (checkpoint-rot), and on an encrypted drive 3, 3, and 6.
            // The last is not a fault: a computer's Leave Out list changes (about 6 in 1000 steps).
            // state-loss (about 10 in 1000, only with Options::stateLoss, so that no other run draws differently): a computer loses its
            // snapshot and state, and its files stay.
            static const char *const names[14] = {"unknown", "listing", "quiet-edit", "rot", "junk", "moved", "plain-plant", "flip", "cache-rot", "checkpoint-rot", "roster", "restore", "leave-out", "state-loss"};
            static const uint64_t weight[14] = {8, 8, 12, 4, 2, 3, 3, 6, 25, 12, 14, 5, 6, 10};
            const uint64_t restoreWeight = opt.restoreHeavy ? 150 : weight[11];
            uint64_t w[14];
            for (int k = 0; k < 14; ++k) w[k] = faultOn(names[k]) && (k < 5 || k >= 8 || encrypted) && (k != 13 || opt.stateLoss) ? (k == 11 ? restoreWeight : weight[k]) : 0;
            uint64_t f = rnd(1000);
            for (int k = 0; k < 14; ++k) {
                if (f < w[k]) {
                    if (k == 0) unknownStep(d);
                    else if (k == 1) listingStep(d);
                    else if (k == 2) quietEditStep(d);
                    else if (k == 3) rotStep();
                    else if (k == 4) junkStep();
                    else if (k == 5) movedStep();
                    else if (k == 6) plainPlantStep();
                    else if (k == 7) flipStep();
                    else if (k == 8) cacheRotStep(d);
                    else if (k == 9) checkpointRotStep();
                    else if (k == 10) rosterStep(d);
                    else if (k == 12) leaveOutStep(d);
                    else if (k == 13) stateLossStep(d);
                    else if (onlineRestoreHeld()) {
                        // Online-only files may exist: kinds 0 and 3 (a version over an online-only name, S7b) and kinds 1 and 2 (a deleted file, a day, S7c) run
                        // through the steps that know of them. Nothing is skipped here any more; restoreStepOnlineDay holds only what S7d keeps online-only.
                        if (rnd(3) == 0) restoreOnlineStepWatched(d);
                        else restoreStepOnlineDayWatched(d);
                    } else {
                        if (!opt.plant.empty()) plantRestoreStart(d);
                        restoreStepWatched(d);
                        if (!opt.plant.empty()) plantRestoreEnd();
                    }
                    return;
                }
                f -= w[k];
            }
        }
        uint64_t r = rnd(100);
        if (r < 63) { ++nUser; userStep(d); personChoosesDeleteAllIfEmptied(d); return; }
        r -= 63;
        ++nSync;
        if (r < 12) net(d, 's', Fault::None);
        else if (r < 16) net(d, 'p', Fault::None);
        else if (r < 24) net(d, 'g', Fault::None);
        else if (r < 27) net(d, 'r', Fault::None);
        else if (r < 29) {
            ++nOffline;
            d.offline = true;
            d.offlineLeft = 3 + int(rnd(80));
            logDev(d, "goes offline for " + std::to_string(d.offlineLeft) + " steps");
        } else if (r < 31) {
            std::vector<Dev *> off;
            for (Dev *x : up) if (x->offline) off.push_back(x);
            if (off.empty()) return;
            Dev &o = *off[size_t(rnd(off.size()))];
            o.offline = false;
            logDev(o, "comes back");
            net(o, rnd(2) ? 's' : 'r', Fault::None);
        } else if (r < 34) net(d, "sprg"[rnd(4)], Fault::Connection);
        else if (r < 36) net(d, "sprg"[rnd(4)], Fault::Power);
        else if (r < 37) net(d, "sprg"[rnd(4)], Fault::Disk);
    }

    // ---- planted faults (drivesim --plant CHECK): ONE edit to a disk or to the bucket, made after the last settle and
    // just before the named check, chosen so that this old check fails with its own message. Everything here is
    // skipped, with no random draw and no log line, unless --plant is given.
    bool plantArmed = false, plantFired = false;
    std::string plantFile() {  // a file every computer holds and none leaves out
        for (const auto &kv : scan(devs[0]->root)) {
            if (kv.second.dir || kv.second.size == 0) continue;
            bool all = true;
            for (auto &dp : devs)
                if (isLeft(*dp, kv.first) || fileFacts(dp->root / kv.first).kind != FileFacts::File) all = false;
            if (all) return kv.first;
        }
        return std::string();
    }
    std::string plantBatchKey(bool first) {  // the first (or last) journal object of the computer with most batches
        JournalReader reader(truth, cr());
        auto ds0 = reader.devices();
        std::string best;
        size_t most = 0;
        if (ds0.ok())
            for (const DeviceId &id : ds0.value) {
                if (junkIds.count(id)) continue;
                const uint64_t top = reader.highestSequence(id).value;
                if (top > most) { most = size_t(top); best = journalKey(id, first ? 1 : top); }
            }
        return best;
    }
    // The first journal object of a computer whose batches alone put a file that the previous settle showed: with it gone, that
    // file is gone from the drive (the first computer that has one; else as plantBatchKey).
    std::string plantVanishKey() {
        JournalReader reader(truth, cr());
        auto ds0 = reader.devices();
        if (!ds0.ok()) return std::string();
        std::vector<std::pair<DeviceId, std::vector<Batch>>> all;
        for (const DeviceId &id : ds0.value) {
            if (junkIds.count(id)) continue;
            auto got = reader.readAfter(id, 0);
            if (got.ok() && !got.value.empty()) all.push_back({id, std::move(got.value)});
        }
        for (size_t skip = 0; skip < all.size(); ++skip) {
            DriveState ds;
            for (size_t i = 0; i < all.size(); ++i)
                if (i != skip) for (const Batch &b : all[i].second) ds.addBatch(Batch(b));
            const State now = ds.state();
            for (const auto &kv : vanishShown) {
                if (now.files.count(kv.first)) continue;
                bool excused = false;  // a plan step since the settle deleted or moved it: that is a reason to vanish
                for (const std::string &g : goneSinceSettle) excused = excused || kv.first == g || under(kv.first, g);
                for (const std::string &g : renamedSinceSettle) excused = excused || kv.first == g || under(kv.first, g);
                if (!excused) return journalKey(all[skip].first, 1);
            }
        }
        return plantBatchKey(true);
    }
    // Every computer's batches, as a plant reads them (the computers that made no junk).
    std::vector<std::pair<DeviceId, std::vector<Batch>>> plantBatches() {
        std::vector<std::pair<DeviceId, std::vector<Batch>>> all;
        JournalReader reader(truth, cr());
        auto ds0 = reader.devices();
        if (!ds0.ok()) return all;
        for (const DeviceId &id : ds0.value) {
            if (junkIds.count(id)) continue;
            auto got = reader.readAfter(id, 0);
            if (got.ok() && !got.value.empty()) all.push_back({id, std::move(got.value)});
        }
        return all;
    }
    static DriveState plantWithout(const std::vector<std::pair<DeviceId, std::vector<Batch>>> &all, size_t skip) {
        DriveState ds;
        for (size_t i = 0; i < all.size(); ++i)
            if (i != skip) for (const Batch &b : all[i].second) ds.addBatch(Batch(b));
        return ds;
    }
    // The first journal object of a computer whose batches alone make the drive state differ for a file that some computer does not
    // leave out (a gap at batch 1 hides all of that computer's batches from every reader): the state check must then see it.
    std::string plantStateKey() {
        const auto all = plantBatches();
        DriveState full;
        for (const auto &e : all) for (const Batch &b : e.second) full.addBatch(Batch(b));
        const State fs0 = full.state();
        for (size_t skip = 0; skip < all.size(); ++skip) {
            const State now = plantWithout(all, skip).state();
            std::set<std::string> names;
            for (const auto &kv : fs0.files) names.insert(kv.first);
            for (const auto &kv : now.files) names.insert(kv.first);
            for (const std::string &n : names) {
                auto a = fs0.files.find(n), b = now.files.find(n);
                if (a != fs0.files.end() && b != now.files.end() && keyOfRecipe(a->second.recipe()) == keyOfRecipe(b->second.recipe())) continue;
                for (auto &dp : devs)
                    if (!isLeft(*dp, n)) return journalKey(all[skip].first, 1);
            }
        }
        return std::string();
    }
    // The first journal object of a computer whose batches alone hold a version that finished saving, that is not what the first
    // computer's folder holds now, and that is in no other computer's history of the path: the history check must then see it.
    std::string plantHistoryKey() {
        const auto all = plantBatches();
        for (size_t skip = 0; skip < all.size(); ++skip) {
            DriveState ds = plantWithout(all, skip);
            for (const auto &pv : published) {
                if (isCopyName(pv.first)) continue;  // the check also looks in every journal for these
                auto f = fileFacts(devs[0]->root / pv.first);
                if (f.kind == FileFacts::File && keyOfBytes(readFile(devs[0]->root / pv.first)) == pv.second) continue;
                bool found = false;
                for (const HistoryEntry &h : ds.history(pv.first))
                    if (h.kind == Change::Put && keyOfRecipe(h.recipe) == pv.second) { found = true; break; }
                if (!found) return journalKey(all[skip].first, 1);
            }
        }
        return std::string();
    }
    std::string plantWhy;  // when nothing was planted: why (printed by drivesim)
    void plantAt(const char *check) {
        if (opt.plant.empty() || !plantArmed || plantFired || opt.plant != check) return;
        const std::string what = opt.plant;
        std::string did;
        if (what == "same") {
            const std::string f = plantFile();
            if (!f.empty()) {
                Bytes b = readFile(devs[0]->root / f);
                b[0] ^= 1;
                std::ofstream o(devs[0]->root / f, std::ios::binary | std::ios::trunc);
                o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
                did = "one byte of " + f + " flipped on " + devs[0]->name;
            }
        } else if (what == "no-lost-piece-head" || what == "no-lost-piece-version" || what == "no-lost-piece-jump" || what == "no-lost-piece-plan") {
            did = plantNoLostPiece(what);
        } else if (what == "same-online") {
            // A file that two computers both hold (neither leaves it out): one byte of it is flipped on the first.
            for (size_t i = 0; i < devs.size() && did.empty(); ++i)
                for (const auto &kv : scan(devs[i]->root)) {
                    if (kv.second.dir || kv.second.size == 0 || isLeft(*devs[i], kv.first)) continue;
                    bool other = false;
                    for (size_t j = 0; j < devs.size(); ++j)
                        if (j != i && !isLeft(*devs[j], kv.first) && fileFacts(devs[j]->root / kv.first).kind == FileFacts::File) other = true;
                    if (!other) continue;
                    Bytes b = readFile(devs[i]->root / kv.first);
                    b[0] ^= 1;
                    std::ofstream o(devs[i]->root / kv.first, std::ios::binary | std::ios::trunc);
                    o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
                    did = "one byte of " + kv.first + " flipped on " + devs[i]->name;
                    break;
                }
        } else if (what == "state-online-list") {
            // A file that is online-only on one computer is put on its disk (with the bytes another computer holds): the program's list still names it.
            DriveState ds;
            readAll(ds);
            const State drive = ds.state();
            for (auto &dp : devs) {
                if (!did.empty()) break;
                const std::map<std::string, Facts> disk = scanVisible(*dp);
                for (const std::string &p : oracleOnline(*dp, drive, disk)) {
                    for (auto &ep : devs) {
                        if (ep.get() == dp.get() || fileFacts(ep->root / p).kind != FileFacts::File) continue;
                        fs::create_directories((dp->root / p).parent_path());
                        std::error_code cec;
                        fs::copy_file(ep->root / p, dp->root / p, fs::copy_options::overwrite_existing, cec);
                        if (cec) continue;
                        did = p + " put on the disk of " + dp->name + ", which keeps it online-only";
                        break;
                    }
                    if (!did.empty()) break;
                }
            }
            if (did.empty()) plantWhy = "no file is online-only on one computer and held by another";
        } else if (what == "join-online") {
            if (!plantJoinDir.empty()) {
                std::ofstream(plantJoinDir / "plant-join.txt", std::ios::binary) << "a file";
                did = "a file made on the new computer that has every folder off";
            } else plantWhy = "the final check did not reach the join of a computer with every folder off";
        } else if (what == "quiet-online") {
            for (auto &kv : quietBefore.lists) {
                kv.second.insert("plant-quiet-online.txt");  // the list the check holds as the one before the quiet round
                did = "the list of " + kv.first + " before the quiet round given a file it does not have";
                break;
            }
            if (did.empty()) plantWhy = "no computer has the feature";
        } else if (what == "temp-online") {
            for (auto &dp : devs)
                if (!allOff({dp->name})) {
                    fs::create_directories(dp->root / kReservedFolder);
                    std::ofstream(dp->root / kReservedFolder / "plant-temp", std::ios::binary) << "x";
                    did = "a name that does not belong made in the reserved folder of " + dp->name;
                    break;
                }
            if (did.empty()) plantWhy = "no computer is on";
        } else if (what == "off-means-off") {
            // The program's own observer is told of a file placed in an off folder with no bytes ever there before (the observer is the one the
            // check relies on, so a broken wiring shows).
            for (auto &dp : devs) {
                if (!did.empty()) break;
                if (!dp->onCapable || !dp->policySet || !dp->dev || !dp->dev->observer.applied) continue;
                std::vector<std::string> names = folderNames;
                names.push_back("");
                for (const std::string &f : names) {
                    const std::string cand = (f.empty() ? "" : f + "/") + "plant-off.txt";
                    if (!onRuleOff(*dp, cand)) continue;
                    dp->dev->observer.applied(cand, Device::Note::Added, "", "", 1, 1700000000000LL);
                    did = cand + " reported as placed on " + dp->name + ", in a folder it keeps off, with no record of it";
                    break;
                }
            }
            if (did.empty()) plantWhy = "no computer keeps a folder off";
        } else if (what == "off-fetch") {
            // A computer asks the bucket for one piece of a file of a folder it keeps off (a range read through its own store, so the request log sees it)
            // and puts nothing on its disk, so the placement half cannot see it.
            for (auto &dp : devs) {
                if (!did.empty()) break;
                if (!dp->onCapable || !dp->folderChoice || !dp->policySet) continue;  // (a run with the option off is not judged)
                for (const auto &ar : arrived[dp->idx]) noteArrivedPieces(*dp, ar.first);  // (what the check will know of this computer's records)
                for (const auto &kv : mem.objects) {
                    if (kv.first.compare(0, 6, kPackPrefix) != 0) continue;
                    const std::vector<PackEntry> *es = entriesOf(kv.first);
                    if (!es) continue;
                    for (const PackEntry &e : *es)
                        if (pieceState(*dp, e.fp) == 1 && (e.offset > 0 || e.length < kv.second.size())) {  // (one piece, not a read of the whole pack)
                            dp->store->disarm();
                            (void)dp->store->getRange(kv.first, e.offset, e.length);
                            did = "one piece of a file of a folder kept off read from the bucket by " + dp->name + ", and not placed";
                            break;
                        }
                    if (!did.empty()) break;
                }
            }
            if (did.empty()) plantWhy = "no computer keeps a folder off whose files have a piece in the bucket";
        } else if (what == "state" || what == "state-online" || what == "history" || what == "vanish") {
            const std::string k = what == "vanish" ? plantVanishKey() : (what == "state" || what == "state-online") ? plantStateKey() : plantHistoryKey();
            if (!k.empty() && mem.objects.erase(k)) did = "the first journal batch of one computer removed from the bucket";
        } else if (what == "no-lost-delete") {
            // After a settle, a file every computer holds goes off the first computer's disk with no person's act and no log entry; the sync that follows
            // journals its delete.
            const std::string f = plantFile();
            if (!f.empty() && !devs[0]->ledger.count(f)) {
                std::error_code pec;
                fs::remove(devs[0]->root / f, pec);
                if (!pec) did = "the file " + f + " removed from the disk of " + devs[0]->name + " with no person's act";
            }
        } else if (what == "no-stale-put") {
            // After a settle, a computer's file goes back to older bytes of the same path (bytes some person wrote there once, and that no
            // person wrote there since the last time bytes arrived there), with no log entry; the sync that follows journals them as a put.
            for (auto &dp : devs) {
                if (!did.empty()) break;
                for (const auto &kv : scan(dp->root)) {
                    const std::string &f = kv.first;
                    if (kv.second.dir || isTempName(f) || isCopyName(f) || dp->ledger.count(f) || isLeft(*dp, f) || !plantOld.count(f)) continue;
                    const std::string now = diskKey(*dp, f);
                    const auto ar = arrived[dp->idx].find(f);
                    const uint64_t last = ar == arrived[dp->idx].end() ? 0 : ar->second;
                    for (const Bytes &old : plantOld[f]) {
                        const std::string k = keyOfBytes(old);
                        bool fresh = false;
                        for (const Wrote &w : userWrote[dp->idx][f]) fresh = fresh || (w.key == k && w.tick > last);
                        if (k == now || fresh) continue;
                        const DriveAtPath there = driveAtPath(f, DeviceId{}, 0);
                        if (repeatsDriveFile(there, k, kv.second.exec) || hiddenExempt(f, DeviceId{}, 0, there)) continue;  // that put would be exempt
                        std::ofstream o(dp->root / f, std::ios::binary | std::ios::trunc);
                        o.write(reinterpret_cast<const char *>(old.data()), std::streamsize(old.size()));
                        o.close();
                        stamp(dp->root / f);
                        did = "older bytes of " + f + " put back on the disk of " + dp->name + " with no person's act";
                        break;
                    }
                    if (!did.empty()) break;
                }
            }
        } else if (what == "journal") {
            const std::string k = plantBatchKey(false);
            if (!k.empty() && mem.objects.count(k) && !mem.objects[k].empty()) {
                Bytes &o = mem.objects[k];
                if (encrypted) o[o.size() / 2] ^= 1;  // sealed: any flipped byte is found
                else o.resize(o.size() / 2);          // plain batches carry no check of their own: a cut one cannot be read
                did = encrypted ? "one byte of a journal batch flipped in the bucket" : "a journal batch cut in half in the bucket";
            }
        } else if (what == "pieces") {
            for (const auto &kv : mem.objects)
                if (kv.first.compare(0, 6, kPackPrefix) == 0 && !flippedPacks.count(kv.first)) {
                    mem.objects[kv.first].resize(4);
                    did = "a pack cut to 4 bytes in the bucket";
                    break;
                }
        } else if (what == "temp") {
            std::ofstream(devs[0]->root / ".jd-plant", std::ios::binary) << "x";
            did = "a leftover temporary name made on " + devs[0]->name;
        } else if (what == "quiet") {
            for (const char *n : {"plant-quiet", "plant-quiet.dat", "plant-quiet.txt", "plant-quiet.bin", "plant-quiet.log"}) {
                if (isLeft(*devs[0], n)) continue;  // a computer never uploads a name it leaves out
                std::ofstream(devs[0]->root / n, std::ios::binary) << "a new file";
                stamp(devs[0]->root / n);
                did = std::string("a new file made on ") + devs[0]->name;
                break;
            }
        } else if (what == "join") {
            PieceIndex index;
            if (index.rebuild(mem, nullptr, cr()).ok()) {
                DriveState ds;
                readAll(ds);
                for (const auto &kv : ds.state().files) {
                    // a file the first computer holds, with a piece that is not already lost: the new computer cannot make it
                    if (isLeft(*devs[0], kv.first) || fileFacts(devs[0]->root / kv.first).kind != FileFacts::File) continue;
                    for (const RecipePiece &p : kv.second.recipe().pieces) {
                        if (lost.count(p.fp)) continue;
                        const std::vector<PieceLocation> where = index.locations(p.fp);
                        if (where.empty()) continue;
                        for (const PieceLocation &w : where) mem.objects.erase(w.packKey);
                        did = "the pack of a piece of " + kv.first + " removed from the bucket";
                        break;
                    }
                    if (!did.empty()) break;
                }
            }
        } else if (what == "records-lost" || what == "records-lost-back") {
            // A path a computer freed (and nobody touched since). records-lost: a Delete of it is journaled, as a program that forgot the Free would
            // (the drive loses the file). records-lost-back: the file's bytes are put on that disk with no act of a person or a pull.
            forceStage = 3;  // (a free of its own, in case the run left none that nobody touched)
            for (auto &dp : devs) {
                bool have = false;
                for (const auto &kv : freedLog[dp->idx]) have = have || fileFacts(dp->root / kv.first).kind == FileFacts::Missing;
                if (have || dp->down || dp->offline || !dp->onCapable || !dp->folderChoice || !dp->policySet) continue;
                if (!dp->dev) makeDevice(*dp);
                Policy off;
                off.defaultRule = Rule::Off;  // every folder off, so that a resident file may be freed
                dp->store->arm(0, false, 0);
                if (!dp->dev->setPolicy(toEngine(off)).ok()) continue;
                dp->policy = off;
                dp->policyRotted = false;  // (the program wrote it again)
                freeStep(*dp);
            }
            forceStage = -1;
            DriveState ds;
            readAll(ds);
            const State drive = ds.state();
            for (auto &dp : devs) {
                if (!did.empty()) break;
                for (const auto &fk : freedLog[dp->idx]) {
                    const std::string &P = fk.first;
                    const auto f = drive.files.find(P);
                    if ( f == drive.files.end() || fileFacts(dp->root / P).kind != FileFacts::Missing) continue;
                    {   // (a name with another live head or a conflict copy keeps a file when this head is deleted: the Delete would not take the file from the drive)
                        bool shared = !f->second.conflictOf.empty();
                        for (const auto &ck : drive.files) shared = shared || ck.second.conflictOf == P;
                        if (shared) continue;
                    }
                    {   // (a path the check no longer holds as freed: a person wrote it since, or a pull or a rule brought it back)
                        bool touched = false;
                        const auto uw = userWrote[dp->idx].find(P);
                        if (uw != userWrote[dp->idx].end())
                            for (const Wrote &w : uw->second) touched = touched || w.tick > fk.second.tick;
                        const auto ar = arrived[dp->idx].find(P);
                        if (touched || (ar != arrived[dp->idx].end() && ar->second > fk.second.tick)) continue;
                    }
                    if (what == "records-lost") {
                        JournalReader reader(truth, cr());
                        const DeviceId id = dp->dev ? dp->dev->id() : dp->id;
                        uint64_t lamport = 0;
                        for (const DeviceId &x : reader.devices().value)
                            for (const Batch &b : reader.readAfter(x, 0).value) lamport = std::max(lamport, b.lamport);
                        JournalWriter w(mem, id, dp->name, reader.highestSequence(id).value + 1, lamport, cr());
                        Change c;
                        c.kind = Change::Delete;
                        c.path = P;
                        c.base = f->second.version;
                        if (!w.append({c}, kClockBase + int64_t(step) * 1000).ok()) continue;
                        ++truthEpoch;
                        did = "a Delete of the freed file " + P + " journaled for " + dp->name;
                    } else {
                        fs::create_directories((dp->root / P).parent_path());
                        const Bytes b = makeBytes(300);
                        std::ofstream o(dp->root / P, std::ios::binary | std::ios::trunc);
                        o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
                        o.close();
                        stamp(dp->root / P);
                        did = "the freed file " + P + " put back on the disk of " + dp->name + " with no act of a person or a pull";
                    }
                    break;
                }
            }
            if (did.empty()) plantWhy = "no freed file that nobody touched is on the drive and absent from its computer";
        } else if (what == "off-is-today") {
            // A computer that is off grows the reserved folder with a file in it (the first computer, which is off in this run).
            for (auto &dp : devs) {
                if (!allOff({dp->name})) continue;
                fs::create_directories(dp->root / kReservedFolder);
                std::ofstream(dp->root / kReservedFolder / "index.00000000", std::ios::binary) << "JDSPARE 1\n";
                did = "the reserved folder made on " + dp->name + ", which is off";
                break;
            }
            if (did.empty()) plantWhy = "every computer is on";
        } else if (what == "settings") {
            // A computer whose policy was written has its pin put back to 1 (a lowered pin).
            for (auto &dp : devs) {
                if (!dp->onCapable || !dp->policySet || !dp->dev || pinVersionOnDisk(*dp) != 2) continue;
                Bytes b = readFile(dp->state / "pin");
                if (b.size() < 8) continue;
                b[6] = '1';
                std::ofstream o(dp->state / "pin", std::ios::binary | std::ios::trunc);
                o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
                did = "the pin of " + dp->name + " lowered from 2 to 1";
                break;
            }
            if (did.empty()) plantWhy = "no computer has a policy and a pin of 2";
        } else if (what == "settings-order" || what == "settings-policy-lost" || what == "settings-policy-silent" || what == "settings-rule") {
            // Check 17's other parts. order: the program's own observer is told of a file applied while the policy is not yet written (the
            // observer is the one the check relies on, so a broken wiring shows). policy-lost: the policy file goes while the program runs
            // again, and the mirror is not told. policy-silent: the mirror says the policy was damaged and the file is whole.
            // rule: the mirror's rules are flipped.
            for (auto &dp : devs) {
                if (!dp->onCapable || !dp->policySet || !dp->dev || dp->policyRotted) continue;
                if (what == "settings-order") {
                    const bool was = dp->policySet;
                    dp->policySet = false;
                    if (dp->dev->observer.applied) dp->dev->observer.applied("plant.txt", Device::Note::Added, "", "", 1, 1700000000000LL);
                    dp->policySet = was;
                    did = "a file applied on " + dp->name + " before its policy was written";
                } else if (what == "settings-policy-lost") {
                    std::error_code pec;
                    dp->dev.reset();
                    if (!fs::remove(dp->state / "policy", pec)) continue;
                    makeDevice(*dp);
                    (void)dp->dev->open();
                    did = "the policy file of " + dp->name + " removed, and its program started again, with no word to the check";
                } else if (what == "settings-policy-silent") {
                    dp->policyRotted = true;
                    did = dp->name + " recorded as having a damaged policy file while the file is whole";
                } else {
                    dp->policy.defaultRule = dp->policy.defaultRule == Rule::Keep ? Rule::Off : Rule::Keep;
                    for (auto &kv : dp->policy.byFolder) kv.second = kv.second == Rule::Keep ? Rule::Off : Rule::Keep;
                    did = "the rules of " + dp->name + " flipped in the check's copy of its policy";
                }
                break;
            }
            if (did.empty()) plantWhy = "no computer has a policy and a pin of 2";
        } else if (what == "rename-followed") {
            // 7a: the model's policy of a computer that followed a rename gains a rule the engine's file does not have
            for (int idx : renameFollowedBy) {
                Dev &d = *devs[size_t(idx)];
                if (!d.dev || !d.onCapable || !d.policySet || d.policyRotted) continue;
                ownRenamedBy.erase(idx); moveOnlineBy.erase(idx);   // (the planted rule is for this check alone: the checks of its own rename and of a move on the drive come first and would fail on it)
                d.policy.byFolder["planted-rule"] = Rule::Keep;
                did = "a rule added to the model's policy of " + d.name + ", which followed a rename";
                break;
            }
            if (did.empty()) plantWhy = "no computer followed a rename";
        } else if (what == "own-rename-keeps") {
            // 7b: the model's policy of a computer that renamed a folder itself gains a rule the engine's file does not have
            for (int idx : ownRenamedBy) {
                Dev &d = *devs[size_t(idx)];
                if (!d.dev || !d.onCapable || !d.policySet || d.policyRotted) continue;
                d.policy.byFolder["planted-rule"] = Rule::Keep;
                did = "a rule added to the model's policy of " + d.name + ", which renamed a folder itself";
                break;
            }
            if (did.empty()) plantWhy = "no computer renamed a folder itself and had its policy written for it";
        } else if (what == "move-online") {
            // the model's policy of a computer that renamed an online-only folder on the drive gains a rule the engine's file does not have
            for (int idx : moveOnlineBy) {
                Dev &d = *devs[size_t(idx)];
                if (!d.dev || !d.onCapable || !d.policySet || d.policyRotted) continue;
                ownRenamedBy.erase(idx);   // (the planted rule is for this check alone: the check of its own rename comes first and would fail on it)
                d.policy.byFolder["planted-rule"] = Rule::Keep;
                did = "a rule added to the model's policy of " + d.name + ", which renamed an online-only folder on the drive";
                break;
            }
            if (did.empty()) plantWhy = "no computer renamed an online-only folder on the drive";
        } else if (what == "rename-no-false-pair") {
            // 8: the engine's policy file of a computer gains a rule no rename explains, as a false pair would write it
            for (auto &dp : devs) {
                Dev &d = *dp;
                if (!d.onCapable || !d.policySet || d.policyRotted || !d.folderChoice) continue;
                Policy forged = d.policy;
                forged.byFolder["planted-rule"] = Rule::Off;
                const Policy keep = d.policy;
                (void)explainRulePair(d, forged);
                d.policy = keep;
                did = "a policy write that no rename explains, offered to the model of " + d.name;
                break;
            }
            if (did.empty()) plantWhy = "no computer has a policy";
        } else if (what == "secrecy" && !encrypted) {
            plantWhy = "a plain drive keeps no names secret";
        } else if (what == "secrecy") {
            for (const auto &kv : scan(devs[0]->root)) {
                size_t at = 0;
                while (at < kv.first.size() && did.empty()) {
                    size_t e = kv.first.find('/', at);
                    if (e == std::string::npos) e = kv.first.size();
                    if (e - at >= 6) { mem.objects["plant/" + kv.first.substr(at, e - at)] = Bytes{1}; did = "an object named for a file name put in the bucket"; }
                    at = e + 1;
                }
                if (!did.empty()) break;
            }
        }
        if (did.empty()) {  // nothing to plant: the run goes on, and drivesim says "no target"
            if (plantWhy.empty()) plantWhy = "nothing in the drive to edit for this check";
            return;
        }
        plantFired = true;
        log(~0u, "-- planted for " + what + ": " + did);
    }
    // The restore step: after the settle that comes before its comparisons, one byte of a file that the restore published is flipped on the
    // restoring computer's disk, so the comparison finds a file that is not the restored bytes. (The hook is in lightConverge, which
    // the step calls once, so that the body of the restore step is not edited.)
    Dev *plantRestoreDev = nullptr;
    uint64_t plantRestoreSeq = 0;
    uint64_t plantTop(Dev &d) {
        JournalReader reader(truth, cr());
        return reader.highestSequence(d.dev ? d.dev->id() : d.id).value;
    }
    // A restore step that ends without failing (set aside, or nothing to compare) did not reach its comparison: the file is put
    // back as it was (a flipped byte is an ordinary edit if a sync saw it), and the plant waits for the next restore step.
    fs::path undoFile;
    Bytes undoBytes;
    int64_t undoMtime = 0;
    bool undoExec = false;
    void plantRestoreEnd() {
        plantRestoreDev = nullptr;
        if (undoFile.empty()) return;
        {
            std::ofstream o(undoFile, std::ios::binary | std::ios::trunc);
            if (!undoBytes.empty()) o.write(reinterpret_cast<const char *>(undoBytes.data()), std::streamsize(undoBytes.size()));
        }
        setExecutable(undoFile, undoExec);
        setModifiedTime(undoFile, undoMtime);
        undoFile.clear();
        plantFired = false;
        log(~0u, "-- the restore step did not reach its comparison: the planted removal is undone");
    }
    void plantRestoreStart(Dev &d) {
        if ((opt.plant != "restore" && opt.plant != "restore-shadow") || plantFired) return;
        plantRestoreDev = &d;
        plantRestoreSeq = plantTop(d);
    }
    void plantRestore(Dev &d) {
        if (plantFired || plantTop(d) <= plantRestoreSeq) return;  // the step has published nothing: no restore to spoil
        JournalReader reader(truth, cr());
        auto got = reader.readAfter(d.dev ? d.dev->id() : d.id, plantRestoreSeq);
        if (!got.ok()) return;
        // The file the step restores is named in its log line ("... restores a version of PATH (...)"); a whole-day restore names none.
        const bool shadowPlant = opt.plant == "restore-shadow";   // a restore to a moment that has a shadow copy name: one restored file is taken away
        if (shadowPlant && !shadowStepActive) return;
        std::string said;
        for (auto it = lines.rbegin(); !shadowPlant && it != lines.rend() && said.empty(); ++it)
            if (it->text.compare(0, d.name.size() + 9, d.name + " restores") == 0) said = it->text;
        for (const Batch &b : got.value)
            for (const Change &c : b.changes) {
                if (!said.empty() && said.find("version of " + c.path + " (") == std::string::npos) continue;
                if (c.kind != Change::Put || isLeft(d, c.path) || fileFacts(d.root / c.path).kind != FileFacts::File) continue;
                undoBytes = readFile(d.root / c.path);
                undoFile = d.root / c.path;
                undoMtime = fileFacts(undoFile).mtimeMs;
                undoExec = fileFacts(undoFile).executable;
                if (undoBytes.empty()) continue;
                if (shadowPlant) {
                    std::error_code ec;
                    fs::remove(undoFile, ec);
                } else {
                    Bytes flipped = undoBytes;
                    flipped[0] ^= 1;
                    std::ofstream o(undoFile, std::ios::binary | std::ios::trunc);
                    o.write(reinterpret_cast<const char *>(flipped.data()), std::streamsize(flipped.size()));
                }
                plantFired = true;
                log(~0u, shadowPlant ? "-- planted for restore-shadow: " + c.path + " taken away on " + d.name : "-- planted for restore: one byte of " + c.path + " flipped on " + d.name);
                return;
            }
    }

    // ---- checks
    // Everything is brought back and every computer syncs until two full
    // rounds change nothing.
    void wake() {
        for (auto &dp : devs) {
            Dev &d = *dp;
            d.down = false;
            d.offline = false;
            d.refused.clear();
            disarm(d);
            d.hookFired = false;
        }
        plantAt("vanish");
    }
    void settle() {
        Scope prof("settle");
        wake();
        log(~0u, "-- settle");
        int quiet = 0, rounds = 0;
        while (quiet < 2) {
            if (++rounds > 8) {
                if (skipped("settle")) break;
                fail("settle", "", "still changing after 8 rounds of syncing");
            }
            uint64_t changed = 0;
            for (auto &dp : devs) changed += syncClean(*dp);
            quiet = changed ? 0 : quiet + 1;
        }
        checkVanish();
    }
    // A settle, then the check of the deletes it journaled (see userDeleted).
    void settleAndCheck() {
        settle();
        if (plantArmed && !plantFired && (opt.plant == "no-lost-delete" || opt.plant == "no-stale-put")) {
            plantAt(opt.plant.c_str());  // after a settle, so that every computer holds the drive's head of the file it changes or removes
            if (plantFired) settle();    // the sync that journals the delete, or the old bytes
        }
        checkNoLostDelete();
        checkNoComeback();
        checkNoStalePut();
        checkNoLostPiece();
    }
    // Every Delete with a base journaled since the previous check is in userDeleted of the computer that journaled it.
    void checkNoLostDelete() {
        Scope prof("checkNoLostDelete");
        if (skipped("no-lost-delete")) return;
        JournalReader reader(truth, cr());
        auto ds0 = reader.devices();
        if (!ds0.ok()) return;
        std::map<DeviceId, uint64_t> seq;
        std::vector<std::tuple<DeviceId, std::string, uint64_t, std::string, VersionId>> deletes;  // journal, computer name, batch, path, base
        for (const DeviceId &id : ds0.value) {
            if (junkIds.count(id)) continue;
            const uint64_t had = lostDeleteSeq.count(id) ? lostDeleteSeq[id] : 0;
            auto got = reader.readAfter(id, had);
            if (!got.ok()) return;  // a flipped batch is still in the bucket: the next check looks again, from this one's list
            uint64_t top = had;
            for (const Batch &b : got.value) {
                top = std::max(top, b.sequence);
                for (size_t i = 0; i < b.changes.size(); ++i) {
                    const Change &c = b.changes[i];
                    if (c.kind == Change::Put) putKey[VersionId{b.device, b.sequence, uint32_t(i)}] = keyOfRecipe(c.recipe);
                    else if (c.kind == Change::Delete && !c.base.none()) deletes.emplace_back(id, b.deviceName, b.sequence, c.path, c.base);
                }
            }
            seq[id] = top;
        }
        for (const auto &dl : deletes) {
            Dev *who = nullptr;
            for (auto &dp : devs)
                if (dp->name == std::get<1>(dl) || dp->id == std::get<0>(dl) || (dp->dev && dp->dev->id() == std::get<0>(dl))) who = dp.get();
            const std::string &path = std::get<3>(dl);
            const std::string batch = "batch " + std::to_string(std::get<2>(dl)) + " of journal " + toHex(std::get<0>(dl)).substr(0, 8);
            if (!who)
                fail("no-lost-delete", path, "no-lost-delete: a delete of " + path + " in " + batch + " was journaled by a computer the simulator does not know (" + std::get<1>(dl) + ")");
            auto it = userDeleted.find(who->idx);
            if (it != userDeleted.end() && it->second.count(path)) continue;  // a person on this computer removed the path since its previous settle
            // The base version's bytes: the key of the put that is the base (none if the base is not a put the journals hold).
            const auto pk = putKey.find(std::get<4>(dl));
            if (pk != putKey.end() && removedKeys.count({path, pk->second})) continue;  // a person, on any computer, removed those bytes at this path
            fail("no-lost-delete", path, "no-lost-delete: " + who->name + " journaled a delete of " + path + " in " + batch + ", and no person removed that version of the file on any computer", 1u << who->idx);
        }
        for (const auto &kv : seq) lostDeleteSeq[kv.first] = kv.second;
        userDeleted.clear();
    }
    // Spec S5. A file shown at its own path at the previous settle and gone now is allowed only if a plan step since then
    // deleted it, renamed or moved it (or a folder above it), restored the drive to a moment before it existed, or a delete
    // journaled since names the then-shown put as its base or among its replaces. Conflict copies are not in the list.
    void checkVanish() {
        for (auto &dp : devs) resolveAway(*dp);  // a computer that has not published since: judged by its list now
        Scope prof("checkVanish");
        if (skipped("vanish")) return;
        DriveState ds;
        std::map<DeviceId, uint64_t> seq;
        std::vector<std::pair<std::string, Change>> deletes;  // every put and delete journaled since the previous settle
        {
            JournalReader reader(truth, cr());
            auto ds0 = reader.devices();
            if (!ds0.ok()) return;
            for (const DeviceId &id : ds0.value) {
                if (junkIds.count(id)) continue;
                auto got = reader.readAfter(id, 0);
                if (!got.ok()) return;  // a flipped batch is still in the bucket: the next settle looks again, from this one's list
                const uint64_t had = vanishSeq.count(id) ? vanishSeq[id] : 0;
                seq[id] = got.value.size();
                for (Batch &b : got.value) {
                    if (b.sequence > had)
                        for (const Change &c : b.changes)
                            if (c.kind == Change::Delete || c.kind == Change::Put) deletes.push_back({c.path, c});
                    ds.addBatch(std::move(b));
                }
            }
        }
        State now = ds.state();
        std::map<std::string, VersionId> shown;
        for (const auto &kv : now.files)
            if (!kv.second.conflictCopy) shown[kv.first] = kv.second.version;
        std::vector<std::pair<std::string, VersionId>> copiesNow;
        for (const auto &kv : now.files)
            if (kv.second.conflictCopy) copiesNow.push_back({kv.first, kv.second.version});
        if (vanishHave) {
            std::map<int64_t, State> asOf;
            for (const auto &kv : vanishShown) {
                if (now.files.count(kv.first)) continue;
                std::map<VersionId, VersionId> chain;
                for (const VersionRef &r : ds.versionRefs(kv.first))
                    if (r.kind != Change::Folder) chain[r.version] = r.change().base;
                const int why = vanishReason(kv.first, kv.second, goneSinceSettle, renamedSinceSettle, [&] {
                    for (int64_t m : restoredSinceSettle) {
                        auto it = asOf.find(m);
                        if (it == asOf.end()) it = asOf.emplace(m, ds.stateAsOf(m)).first;
                        if (!it->second.files.count(kv.first)) return true;
                    }
                    return false;
                }, deletes, chain, now.folders.count(kv.first) > 0, copiesNow);
                ++nVanish[why];
                if (!why)
                    fail("vanish", kv.first, "a file shown at the previous settle is gone, and no plan step, restore, delete of the shown version, or newer conflict copy built on it accounts for it");
            }
        }
        vanishHave = true;
        vanishShown = std::move(shown);
        vanishSeq = std::move(seq);
        goneSinceSettle.clear();
        renamedSinceSettle.clear();
        restoredSinceSettle.clear();
    }
    // The engine says the deleted bytes of files here are gone from the bucket and asks the person (Observer::awaitingChoice). The sim's person
    // answers at random, for all the files or for each one alone: "Delete Here" (the file goes to a folder outside the computer's folder, as
    // the system's Trash does, and is a person's removal) or "Keep as Copies" (then a publish makes the copies).
    void answerNotice(Dev &d, Result<PublishSummary> &p) {
        std::vector<std::string> waiting = d.dev->awaitingChoicePaths();
        if (waiting.empty()) return;
        d.dev->trashFunction = [this, dp = &d](const fs::path &file) {
            std::error_code ec;
            const fs::path bin = dp->root.parent_path() / (dp->root.filename().string() + "-trash");
            fs::create_directories(bin, ec);
            fs::rename(file, bin / (std::to_string(++trashed) + "-" + file.filename().string()), ec);
            return !ec;
        };
        std::vector<std::string> del, keep;
        const uint64_t mode = rnd(3);  // 0: all deleted, 1: all kept, 2: each its own way
        for (const std::string &w : waiting) ((mode == 0 || (mode == 2 && rnd(2))) ? del : keep).push_back(w);
        if (!del.empty()) {
            std::vector<std::pair<std::string, std::string>> was;
            for (const std::string &w : del) {
                auto it = d.ledger.find(w);
                was.push_back({w, it == d.ledger.end() ? std::string() : it->second.key});
            }
            auto r = d.dev->deleteHere(del);
            for (const std::string &w : r.done) {
                d.ledger.erase(w);
                ++nNoticeFiles;
            }
            logUserDeleted(d, was, "trash");
            for (const auto &f : r.failed) fail("settle", f.first, d.name + ": Delete Here left a file in place: " + f.second, 1u << d.idx);
            ++nNoticeDelete;
            logDev(d, "answers the notice: Delete Here for " + std::to_string(r.done.size()) + " file(s)");
        }
        if (!keep.empty()) {
            const size_t n = d.dev->keepAsCopies(keep);
            nNoticeFiles += n;
            ++nNoticeKeep;
            logDev(d, "answers the notice: Keep as Copies for " + std::to_string(n) + " file(s)");
            p = d.dev->publish();
            if (!p.ok()) fail("settle", "", d.name + " publish failed with nothing to blame: " + p.status.message, 1u << d.idx);
        }
    }
    uint64_t trashed = 0;
    bool lastGuardHit = false;   // syncClean's last publish found a reused piece's pack taken and journaled nothing
    uint64_t syncClean(Dev &d) {
        Scope prof("syncClean");
        if (!d.dev) makeDevice(*&d);
        d.store->arm(0, false, 0);
        NoFlag flag(d);
        resolveAway(d);
        auto p = d.dev->publish();
        if (!p.ok()) fail("settle", "", d.name + " publish failed with nothing to blame: " + p.status.message, 1u << d.idx);
        if (p.value.held && (d.emptiedWhileOff || d.deleteAllPending)) {
            // The person emptied this folder while the program was off and answers its question now that it runs: Delete All.
            // (Only after a person's step, never after a fault.)
            uint64_t files = 0;
            if (d.dev->emptyNow(files)) {
                ++nHolds;
                ++nClicks;
                d.dev->recordDeleteAll(files);
                p = d.dev->publish();
                if (!p.ok()) fail("settle", "", d.name + " publish failed with nothing to blame: " + p.status.message, 1u << d.idx);
            }
        }
        d.emptiedWhileOff = false;
        if (!p.value.held) d.deleteAllPending = false;
        answerNotice(d, p);
        if (p.value.held) {
            ++nHeldPublishes;
            commitLedgerSaved(d);
        } else if (p.value.skipped == 0) commitLedger(d);
        nKeeps += p.value.keepsJournaled;
        auto g = d.dev->pull();
        syncId(d);
        if (!g.ok()) fail("settle", "", d.name + " pull failed with nothing to blame: " + g.status.message, 1u << d.idx);
        if (g.value.failed && !rotEver) fail("pull", "", d.name + ": a pull could not rebuild files", 1u << d.idx);
        nWaits += g.value.waiting;
        nR3d += g.value.foldersKept;
        checkLedger(d, "while settling");
        lastGuardHit = p.value.guardHit;
        noteEntries(d);
        return p.value.batchesWritten + p.value.guardHit + p.value.adopted + g.value.fetched + g.value.deleted + g.value.adopted +
               g.value.foldersMade + g.value.foldersRemoved;
    }

    bool flagsEqualized = false;  // samePair is running on the copy whose flags were made equal
    bool noExecAt(const fs::path &root) const {
        for (const auto &dp : devs)
            if (dp->root == root && dp->noExec) return true;
        return false;
    }
    // One computer's disk and the Leave Out list that goes with it (null: it leaves nothing out).
    struct Side {
        const std::map<std::string, Facts> &disk;
        const fs::path &root;
        const LeaveOutList *list;
        std::string name;
        bool left(const std::string &p) const { return list && !list->empty() && list->matchesPath(p); }
        std::string said() const {   // for a failure's words: the name and what it leaves out
            std::string t = name + " (leaves out";
            if (!list || list->empty()) return t + " nothing)";
            for (const std::string &x : list->patterns()) t += " " + x;
            return t + ")";
        }
        // Every name under the folder, here, is left out by `other`: the drive's folder is not made there.
        bool allBelowLeftBy(const Side &other, const std::string &dir) const {
            const std::string from = dir + "/";
            bool any = false;
            for (auto it = disk.lower_bound(from); it != disk.end() && it->first.compare(0, from.size(), from) == 0; ++it) {
                if (!other.left(it->first) && (!it->second.dir || !holdsLeftFor(other, it->first))) return false;
                any = true;
            }
            return any;
        }
        // The folder holds something this computer leaves out (so it may be there when the drive has no such folder).
        bool holdsLeft(const std::string &dir) const {
            if (!list || list->empty()) return false;
            const std::string from = dir + "/";
            for (auto it = disk.lower_bound(from); it != disk.end() && it->first.compare(0, from.size(), from) == 0; ++it)
                if (left(it->first)) return true;
            return false;
        }
        bool holdsLeftFor(const Side &other, const std::string &dir) const {   // a folder here with something under it that `other` leaves out
            const std::string from = dir + "/";
            for (auto it = disk.lower_bound(from); it != disk.end() && it->first.compare(0, from.size(), from) == 0; ++it)
                if (other.left(it->first)) return true;
            return false;
        }
    };
    // The drive has things under the folder, and all of them are left out by this computer: it does not make the folder.
    static bool onlyLeftBelowInState(const State &s, const Side &side, const std::string &dir) {
        return onlyLeftBelow(s, side.list, dir);
    }
    // Two computers hold the same files, except for the names either leaves out (a name on a computer's list is its own business:
    // neither is held to what the other has there), and except that a folder stays where it holds left-out files.
    void samePair(const char *check, const Side &x, const Side &y, unsigned mask, const State &drive) {
        if (!flagsEqualized && (noExecAt(x.root) || noExecAt(y.root))) {
            // A computer whose system keeps no executable flag says nothing of it: the flags of the pair are not compared (every other
            // difference is, as always). Their disks are compared again with the flag taken from the other side.
            std::map<std::string, Facts> dx = x.disk, dy = y.disk;
            for (auto &kv : dx) {
                auto o = dy.find(kv.first);
                if (o != dy.end() && !kv.second.dir && !o->second.dir) o->second.exec = kv.second.exec;
            }
            flagsEqualized = true;
            samePair(check, Side{dx, x.root, x.list, x.name}, Side{dy, y.root, y.list, y.name}, mask, drive);
            flagsEqualized = false;
            return;
        }
        std::set<std::string> names;
        for (const auto &kv : x.disk) names.insert(kv.first);
        for (const auto &kv : y.disk) names.insert(kv.first);
        for (const std::string &p : names) {
            if (x.left(p) || y.left(p)) continue;
            auto a = x.disk.find(p), b = y.disk.find(p);
            if (a == x.disk.end() || b == y.disk.end()) {
                const bool onX = a != x.disk.end();
                const Side &has = onX ? x : y;
                const Side &lack = onX ? y : x;
                if ((onX ? a->second : b->second).dir && (has.holdsLeft(p) || has.allBelowLeftBy(lack, p) || (drive.folders.count(p) && onlyLeftBelowInState(drive, lack, p)))) continue;
                std::string below;
                for (auto it = has.disk.lower_bound(p + "/"); it != has.disk.end() && it->first.compare(0, p.size() + 1, p + "/") == 0 && below.size() < 300; ++it)
                    below += " " + it->first.substr(p.size() + 1) + (it->second.dir ? "/" : "");
                fail(check, p, "only on " + has.said() + ", missing on " + lack.said() + (below.empty() ? "; nothing below it" : "; below it:" + below), mask);
            }
            // A folder that holds left-out files stays where it is; the drive's file at that name waits on the other computer's side only.
            if (a->second.dir != b->second.dir && (a->second.dir ? x : y).holdsLeft(p)) continue;
            if (a->second.dir != b->second.dir) fail(check, p, "a folder on one and a file on the other: " + x.said() + " has a " + (a->second.dir ? "folder" : "file") + ", " + y.said() + " a " + (b->second.dir ? "folder" : "file"), mask);
            if (a->second.dir) continue;
            if (a->second.size != b->second.size || readFile(x.root / p) != readFile(y.root / p))
                fail(check, p, "bytes differ between " + x.name + " and " + y.name, mask);
            if (a->second.exec != b->second.exec) fail(check, p, "executable flag differs between " + x.name + " and " + y.name, mask);
        }
    }
    void checkSame() {
        Scope prof("checkSame");
        if (skipped("same")) return;
        DriveState dstate;
        readAll(dstate);
        const State drive = dstate.state();
        std::vector<std::map<std::string, Facts>> disks;
        for (auto &dp : devs) disks.push_back(scan(dp->root));
        for (size_t i = 0; i < devs.size(); ++i)
            for (size_t j = i + 1; j < devs.size(); ++j)
                samePair("same", Side{disks[i], devs[i]->root, &devs[i]->left, devs[i]->name}, Side{disks[j], devs[j]->root, &devs[j]->left, devs[j]->name},
                         (1u << i) | (1u << j), drive);
    }
    // Each computer holds the drive's state, except for the names it leaves out.
    void checkState() {
        ExecViewOn view;
        Scope prof("checkState");
        if (skipped("state")) return;
        DriveState ds;
        readAll(ds);
        State s = ds.state();
        for (auto &dp : devs) {
            const Dev &d = *dp;
            std::map<std::string, Facts> disk = scan(d.root);
            const Side side{disk, d.root, &d.left, d.name};
            std::set<std::string> dirs;
            for (const auto &kv : disk) {
                if (side.left(kv.first)) continue;
                if (kv.second.dir) { dirs.insert(kv.first); continue; }
                auto f = s.files.find(kv.first);
                if (f == s.files.end()) fail("state", kv.first, "the folders have this file; the drive state has not", 1u << d.idx);
                if (f->second.size != kv.second.size) fail("state", kv.first, "size differs from the drive state", 1u << d.idx);
                if (keyOfRecipe(f->second.recipe()) != keyOfBytes(readFile(d.root / kv.first)))
                    fail("state", kv.first, "contents differ from the drive state", 1u << d.idx);
                if (f->second.executable != kv.second.exec) fail("state", kv.first, "executable flag differs from the drive state", 1u << d.idx);
            }
            for (const auto &kv : s.files)
                if (!side.left(kv.first) && !disk.count(kv.first)) fail("state", kv.first, "the drive state has this file; the folders have not", 1u << d.idx);
            // A folder of the drive that holds nothing this computer keeps need not be here, and a folder here that holds left-out files need not be in the drive.
            for (const std::string &dname : s.folders)
                if (!side.left(dname) && !dirs.count(dname) && !onlyLeftBelowInState(s, side, dname))
                    fail("state", dname, "the drive state has this folder; the folders have not", 1u << d.idx);
            for (const std::string &dname : dirs)
                if (!s.folders.count(dname) && !side.holdsLeft(dname)) fail("state", dname, "the folders have this folder; the drive state has not", 1u << d.idx);
        }
        size_t copies = 0;
        for (const auto &kv : s.files) copies += kv.second.conflictCopy;
        maxCopies = std::max(maxCopies, copies);
    }
    // Every version that finished saving is in the folders or in history.
    void checkHistory() {
        Scope prof("checkHistory");
        if (skipped("history")) return;
        DriveState ds;
        readAll(ds);
        std::map<std::string, std::string> onDisk;  // path -> key, computed when asked
        std::set<std::string> allKeys;              // the key of every put in every journal, when needed
        for (const auto &pv : published) {
            const std::string &path = pv.first;
            auto f = fileFacts(devs[0]->root / path);
            if (f.kind == FileFacts::File) {
                auto it = onDisk.find(path);
                if (it == onDisk.end()) it = onDisk.emplace(path, keyOfBytes(readFile(devs[0]->root / path))).first;
                if (it->second == pv.second) continue;
            }
            bool found = false;
            for (const HistoryEntry &h : ds.history(path))
                if (h.kind == Change::Put && keyOfRecipe(h.recipe) == pv.second) { found = true; break; }
            // A conflict copy the user touched without changing a byte is the
            // original path's version: it is in the history of that path.
            if (!found && isCopyName(path)) {
                if (allKeys.empty()) {
                    JournalReader reader(truth, cr());
                    for (const DeviceId &id : reader.devices().value)
                        for (const Batch &b : reader.readAfter(id, 0).value)
                            for (const Change &c : b.changes)
                                if (c.kind == Change::Put) allKeys.insert(keyOfRecipe(c.recipe));
                }
                found = allKeys.count(pv.second) != 0;
            }
            if (!found) {
                std::string h;
                for (const HistoryEntry &e : ds.history(path))
                    h += std::string("\n    history: ") + (e.kind == Change::Put ? "put " : e.kind == Change::Delete ? "delete " : "folder ") +
                         "by " + e.deviceName + " clock " + std::to_string(e.lamport) + " " + keyOfRecipe(e.recipe).substr(0, 24);
                if (std::getenv("JD_SIM_DEBUG")) {
                    // where else is the version?
                    JournalReader reader(truth, cr());
                    for (const DeviceId &id : reader.devices().value)
                        for (const Batch &b : reader.readAfter(id, 0).value)
                            for (const Change &c : b.changes)
                                if (c.kind == Change::Put && keyOfRecipe(c.recipe) == pv.second)
                                    h += "\n    elsewhere: " + b.deviceName + " batch " + std::to_string(b.sequence) + " clock " + std::to_string(b.lamport) + " put " + c.path;
                }
                fail("history", path, "a version that finished saving is neither in the folders nor in history (" +
                                          pv.second.substr(0, 24) + ")" + h);
            }
        }
    }
    // Every piece named by every batch can be read and matches its fingerprint.
    void checkPieces() {
        Scope prof("checkPieces");
        if (skipped("pieces")) return;
        PieceIndex index;
        std::vector<std::string> damaged;
        Status st = index.rebuild(mem, &damaged, cr());
        if (!st.ok()) fail("pieces", "", "cannot read the packs: " + st.message);
        for (const std::string &dk : damaged)
            if (!flippedPacks.count(dk)) fail("pieces", dk, "a pack cannot be read");
        DriveState ds;  // only to read; the batches are looked at one by one
        JournalReader reader(truth, cr());
        auto devsr = reader.devices();
        if (!devsr.ok()) fail("pieces", "", "cannot list journals");
        for (const DeviceId &id : devsr.value) {
            if (junkIds.count(id)) continue;
            auto got = reader.readAfter(id, 0);
            if (!got.ok()) fail("pieces", "", "damaged journal: " + got.status.message);
            for (const Batch &b : got.value)
                for (const Change &c : b.changes) {
                    if (c.kind != Change::Put) continue;
                    uint64_t sum = 0;
                    for (const RecipePiece &p : c.recipe.pieces) {
                        sum += p.length;
                        std::string name = toHex(p.fp);
                        if (piecesVerified.count(name) || lost.count(p.fp)) continue;
                        // One piece may be in several packs (a rotted one is stored again): any location that reads back will do.
                        const std::vector<PieceLocation> where = index.locations(p.fp);
                        if (where.empty()) fail("pieces", c.path, "batch " + std::to_string(b.sequence) + " of " + toHex(id).substr(0, 8) + " names a piece that is in no pack");
                        bool readable = false;
                        std::string why;
                        for (const PieceLocation &w : where) {
                            if (w.length != p.length + (cr() ? uint32_t(kSealOverhead) : 0u)) { why = "a piece's length differs from its recipe"; continue; }
                            auto got2 = readPiece(mem, w, p.fp, cr());
                            if (got2.ok()) { readable = true; break; }
                            why = "a piece cannot be read back: " + got2.status.message;
                        }
                        if (!readable) fail("pieces", c.path, why);
                        piecesVerified.insert(name);
                    }
                    if (sum != c.recipe.size) fail("pieces", c.path, "the pieces of a recipe do not add up to its size");
                }
        }
    }
    void checkTemp() {
        if (skipped("temp")) return;
        for (auto &dp : devs)
            for (const auto &kv : scan(dp->root))
                if (isTempName(kv.first)) fail("temp", kv.first, "a temporary file is left on " + dp->name, 1u << dp->idx);
    }
    // Nothing changes, so nothing is written.
    bool inQuietCheck = false;   // no cleaner step comes between the steps of a computer's publish here: its own writes to the bucket are what this check counts
    void checkQuiet() {
        struct Q { bool &f; explicit Q(bool &x) : f(x) { f = true; } ~Q() { f = false; } } quietScope(inQuietCheck);
        if (skipped("quiet")) return;
        std::map<std::string, Facts> before = scan(devs[0]->root);
        for (auto &dp : devs) {
            Dev &d = *dp;
            uint64_t puts = d.store->puts, removes = d.store->removes;
            size_t objects = mem.objects.size();
            auto p = d.dev->publish();
            if (!p.ok()) fail("quiet", "", d.name + " publish failed: " + p.status.message, 1u << d.idx);
            auto g = d.dev->pull();
            if (!g.ok()) fail("quiet", "", d.name + " pull failed: " + g.status.message, 1u << d.idx);
            if (d.store->puts != puts || d.store->removes != removes || mem.objects.size() != objects || p.value.batchesWritten != 0)
                fail("quiet", "", d.name + " wrote to the bucket when nothing had changed (" +
                                      std::to_string(d.store->puts - puts) + " puts)", 1u << d.idx);
            if (g.value.fetched || g.value.deleted || g.value.foldersMade || g.value.foldersRemoved)
                fail("quiet", "", d.name + " changed its folder when nothing had changed", 1u << d.idx);
        }
        std::map<std::string, Facts> after = scan(devs[0]->root);
        if (before.size() != after.size()) fail("quiet", "", "the folder changed in a quiet round");
    }
    // Forwards to the bucket and never shows a checkpoint: the computer that reads every journal.
    class NoCheckpointStore : public ObjectStore {
    public:
        explicit NoCheckpointStore(ObjectStore &in) : in_(in) {}
        Status put(const std::string &k, const Bytes &d) override { return in_.put(k, d); }
        Status putIfAbsent(const std::string &k, const Bytes &d) override { return in_.putIfAbsent(k, d); }
        Result<Bytes> get(const std::string &k) override { return in_.get(k); }
        Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return in_.getRange(k, o, l); }
        Result<Tail> getTail(const std::string &k, uint64_t l) override { return in_.getTail(k, l); }
        Result<bool> exists(const std::string &k) override { return in_.exists(k); }
        Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override {
            if (p.compare(0, 11, "checkpoint/") == 0) return {};
            return in_.list(p, a, n);
        }
        Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return in_.listFolders(p, n); }
        Status remove(const std::string &k) override { return in_.remove(k); }

    private:
        ObjectStore &in_;
    };
    // A brand-new computer that joins gets the same folder and has nothing to publish. It starts from a
    // checkpoint when there is a good one; a second new computer that never sees a checkpoint reads every
    // journal, and the two must end with the same view of the drive. A third is a computer that lost its
    // state folder: its folder is a copy of the first computer's, its state is new.
    void checkJoin() {
        Scope prof("checkJoin");
        if (skipped("join")) return;
        fs::path base = opt.dir / "join";
        std::error_code ec;
        fs::remove_all(base, ec);
        fs::create_directories(base / "folder");
        fs::create_directories(base / "folder2");
        SimStore store(mem);
        NoCheckpointStore hidden(mem);
        Device::Options o;
        o.displayName = "New";
        o.packTarget = 64 * 1024;
        o.reserveBytes = 1 << 20;
        o.crypto = crypto;
        o.pool = makeDeferredPool(2);
        o.checkpointEveryBatches = ~0ull;  // a joiner never writes one
        for (const auto &kv : mem.objects)
            if (kv.first.compare(0, 11, "checkpoint/") == 0) ++nCkptSeen;
        if (faultOn("checkpoint-rot") && chance(75)) checkpointRotStep(true);
        {
            Device nd(store, base / "folder", base / "state", o);
            nd.hooks.clock = [this]() { return kClockBase + int64_t(step) * 1000; };
            auto g = nd.pull();
            if (!g.ok()) fail("join", "", "a new computer cannot pull: " + g.status.message);
            if (g.value.failed && !rotEver) fail("join", "", "a new computer could not rebuild files");
            if (nd.openReport().checkpointUsed) ++nJoinFromCkpt;
            if (forgedCkpt.count(nd.openReport().checkpointKey))
                fail("join", nd.openReport().checkpointKey, "a new computer started from a checkpoint that was damaged or forged");
            nJoinCkptRejected += nd.openReport().checkpointsRejected;
            uint64_t puts = store.puts;
            auto p = nd.publish();
            if (!p.ok()) fail("join", "", "a new computer cannot publish: " + p.status.message);
            if (store.puts != puts || p.value.batchesWritten != 0)
                fail("join", "", "a new computer that only pulled had something to publish");
            Device::Options o2 = o;
            o2.pool = makeDeferredPool(2);
            SimStore store2(hidden);
            Device full(store2, base / "folder2", base / "state2", o2);
            full.hooks.clock = nd.hooks.clock;
            auto g2 = full.pull();
            if (!g2.ok()) fail("join", "", "a new computer that reads every journal cannot pull: " + g2.status.message);
            if (full.openReport().checkpointUsed) fail("join", "", "a computer that was shown no checkpoint used one");
            if (!(nd.knownDriveState() == full.knownDriveState()))
                fail("join", "", "the view of a computer that started from a checkpoint is not the view of one that read every journal");
            for (const auto &id : realDeviceIds()) {
                uint64_t x = 0, y = 0;
                nd.knownSequence(id, x);
                full.knownSequence(id, y);
                if (x != y) fail("join", "", "a computer that started from a checkpoint has read " + std::to_string(x) + " batches of " + toHex(id).substr(0, 8) + ", one that read every journal " + std::to_string(y));
            }
            {  // a computer that lost its state folder: the same files, a new state (it publishes nothing here)
                fs::copy(devs[0]->root, base / "folder3", fs::copy_options::recursive, ec);
                Device nj(store, base / "folder3", base / "state3", o);
                nj.hooks.clock = nd.hooks.clock;
                auto g3 = nj.pull();
                if (!g3.ok()) fail("join", "", "a computer with a new state folder cannot pull: " + g3.status.message);
                if (nj.openReport().checkpointUsed) ++nJoinFromCkpt;
                if (forgedCkpt.count(nj.openReport().checkpointKey))
                    fail("join", nj.openReport().checkpointKey, "a computer with a new state folder started from a checkpoint that was damaged or forged");
                ++nRejoin;
                if (!(nj.knownDriveState() == full.knownDriveState()))
                    fail("join", "", "a computer with a new state folder has another view of the drive than one that read every journal");
            }
        }
        // The new computer leaves nothing out; the first computer's own left-out names are its own business.
        std::map<std::string, Facts> mine = scan(base / "folder"), theirs = scan(devs[0]->root);
        const fs::path newRoot = base / "folder";
        samePair("join", Side{theirs, devs[0]->root, &devs[0]->left, devs[0]->name}, Side{mine, newRoot, nullptr, "the new computer"}, ~0u, [&] { DriveState dj; readAll(dj); return dj.state(); }());
        fs::remove_all(base, ec);
        for (const std::string &k : tempForged) {
            mem.objects.erase(k);
            forgedCkpt.erase(k);
        }
        tempForged.clear();
    }
    std::vector<DeviceId> realDeviceIds() {
        std::vector<DeviceId> ids;
        for (auto &dp : devs) ids.push_back(dp->dev ? dp->dev->id() : dp->id);
        return ids;
    }
    // ---- online-only S4b, promise 18 (the old checks taught about online-only files). When any computer is on, `same` and `state` run these arms instead
    // of the old ones (which stay as they are, for a run of off computers); `quiet` and `temp` also have an arm.
    // same-online: every computer shows the same files, counting the online-only ones. Two computers are compared on what both hold; a file one holds
    // and the other keeps online is not held to the other's disk, but the other must show it (online) somewhere.
    void checkSameOnline() {
        Scope prof("checkSameOnline");
        if (skipped("same")) return;
        DriveState dstate;
        readAll(dstate);
        const State drive = dstate.state();
        std::vector<std::map<std::string, Facts>> disks;
        std::vector<std::set<std::string>> online;
        for (auto &dp : devs) {
            disks.push_back(scanVisible(*dp));
            online.push_back(oracleOnline(*dp, drive, disks.back()));
        }
        for (size_t i = 0; i < devs.size(); ++i)
            for (size_t j = i + 1; j < devs.size(); ++j) {
                const unsigned mask = (1u << i) | (1u << j);
                std::map<std::string, Facts> fx = disks[i], fy = disks[j];
                for (const std::string &p : online[j]) fx.erase(p);  // held here, kept online there
                for (const std::string &p : online[i]) fy.erase(p);
                for (auto it = fx.begin(); it != fx.end();) it = (it->second.dir && !disks[j].count(it->first) && anyUnder(online[j], it->first)) ? fx.erase(it) : std::next(it);
                for (auto it = fy.begin(); it != fy.end();) it = (it->second.dir && !disks[i].count(it->first) && anyUnder(online[i], it->first)) ? fy.erase(it) : std::next(it);
                samePair("same-online", Side{fx, devs[i]->root, &devs[i]->left, devs[i]->name}, Side{fy, devs[j]->root, &devs[j]->left, devs[j]->name}, mask, drive);
                for (size_t a = 0; a < 2; ++a) {
                    const size_t x = a ? j : i, y = a ? i : j;
                    for (const std::string &p : online[y])
                        if (!disks[x].count(p) && !online[x].count(p) && !isLeft(*devs[x], p))
                            fail("same-online", p, devs[y]->name + " shows " + p + " online-only, and " + devs[x]->name + " shows nothing of it, on its disk or online-only", mask);
                }
            }
    }
    // state-online: what a computer holds on its disk, plus what it keeps online-only (Device::onlineList), is exactly what the drive says.
    void checkStateOnline() {
        ExecViewOn view;
        Scope prof("checkStateOnline");
        if (skipped("state")) return;
        DriveState ds;
        readAll(ds);
        State s = ds.state();
        for (auto &dp : devs) {
            const Dev &d = *dp;
            std::map<std::string, Facts> disk = scanVisible(d);
            const Side side{disk, d.root, &d.left, d.name};
            const std::set<std::string> online = oracleOnline(d, s, disk);
            std::set<std::string> dirs;
            for (const auto &kv : disk) {
                if (side.left(kv.first)) continue;
                if (kv.second.dir) { dirs.insert(kv.first); continue; }
                auto f = s.files.find(kv.first);
                if (f == s.files.end()) fail("state-online", kv.first, "the folders have this file; the drive state has not", 1u << d.idx);
                if (f->second.size != kv.second.size) fail("state-online", kv.first, "size differs from the drive state", 1u << d.idx);
                if (keyOfRecipe(f->second.recipe()) != keyOfBytes(readFile(d.root / kv.first)))
                    fail("state-online", kv.first, "contents differ from the drive state", 1u << d.idx);
                if (f->second.executable != kv.second.exec) fail("state-online", kv.first, "executable flag differs from the drive state", 1u << d.idx);
            }
            for (const auto &kv : s.files)
                if (!side.left(kv.first) && !disk.count(kv.first) && !online.count(kv.first))
                    fail("state-online", kv.first, "the drive state has this file; " + d.name + " has it neither on its disk nor online-only", 1u << d.idx);
            for (const std::string &dname : s.folders)
                if (!side.left(dname) && !dirs.count(dname) && !onlyLeftBelowInState(s, side, dname) && !anyUnder(online, dname))
                    fail("state-online", dname, "the drive state has this folder; the folders have not", 1u << d.idx);
            for (const std::string &dname : dirs)
                if (!s.folders.count(dname) && !side.holdsLeft(dname)) fail("state-online", dname, "the folders have this folder; the drive state has not", 1u << d.idx);
            // The program's own list is exactly the oracle's (a computer that is on and has the feature: onlineList is empty otherwise, and the oracle too).
            const OnlineList got = d.dev->onlineList(std::string(), size_t(-1));
            std::set<std::string> have;
            for (const OnlineFile &f : got.files) have.insert(f.path);
            uint64_t bytes = 0;
            for (const std::string &p : online) bytes += s.files.at(p).size;
            nOnlineChecked += online.size();
            nOnlinePeak = std::max<uint64_t>(nOnlinePeak, online.size());
            for (const std::string &p : online)
                if (!have.count(p)) fail("state-online", p, "onlineList of " + d.name + " lacks a file the drive has and the computer keeps online-only", 1u << d.idx);
            for (const std::string &p : have)
                if (!online.count(p)) fail("state-online", p, "onlineList of " + d.name + " lists a file that is not online-only there (it is on its disk, or its folder is kept, or it is left out)", 1u << d.idx);
            if (got.total != online.size() || got.totalBytes != bytes)
                fail("state-online", "", "onlineList of " + d.name + " counts " + std::to_string(got.total) + " files and " + std::to_string(got.totalBytes) + " bytes; the oracle " + std::to_string(online.size()) + " and " + std::to_string(bytes), 1u << d.idx);
        }
        size_t copies = 0;
        for (const auto &kv : s.files) copies += kv.second.conflictCopy;
        maxCopies = std::max(maxCopies, copies);
    }
    // join (a computer that has chosen "every folder off"): a new computer with every folder off lists the same files as the drive, and holds none.
    // (The old join check, which compares a new computer that keeps everything with the first computer, a computer that is never on, runs as always.)
    fs::path plantJoinDir;
    void checkJoinOnline() {
        Scope prof("checkJoinOnline");
        if (skipped("join")) return;
        fs::path base = opt.dir / "join-online";
        std::error_code ec;
        fs::remove_all(base, ec);
        fs::create_directories(base / "folder");
        SimStore store(mem);
        Device::Options o;
        o.displayName = "NewOff";
        o.packTarget = 64 * 1024;
        o.reserveBytes = 1 << 20;
        o.crypto = crypto;
        o.pool = makeDeferredPool(2);
        o.checkpointEveryBatches = ~0ull;
        o.folderChoice = true;
        {
            Device nd(store, base / "folder", base / "state", o);
            nd.hooks.clock = [this]() { return kClockBase + int64_t(step) * 1000; };
            const Status ps = nd.setPolicy(FolderPolicy::chooseFolders({}));  // the setup question, answered before the first pull
            if (!ps.ok()) fail("join-online", "", "a new computer cannot choose folders: " + ps.message);
            auto g = nd.pull();
            if (!g.ok()) fail("join-online", "", "a new computer with every folder off cannot pull: " + g.status.message);
            plantJoinDir = base / "folder";
            plantAt("join-online");
            for (const auto &kv : scan(base / "folder"))
                if (!kv.second.dir) fail("join-online", kv.first, "a new computer with every folder off holds a file of the drive");
            DriveState dj;
            readAll(dj);
            const State s = dj.state();
            const OnlineList l = nd.onlineList(std::string(), size_t(-1));
            std::set<std::string> have;
            uint64_t bytes = 0;
            for (const OnlineFile &f : l.files) have.insert(f.path);
            for (const auto &kv : s.files) {
                bytes += kv.second.size;
                if (!have.count(kv.first)) fail("join-online", kv.first, "a new computer with every folder off does not list a file of the drive");
            }
            for (const std::string &p : have)
                if (!s.files.count(p)) fail("join-online", p, "a new computer with every folder off lists a file the drive has not");
            if (l.total != s.files.size() || l.totalBytes != bytes) fail("join-online", "", "the new computer's list counts " + std::to_string(l.total) + " files; the drive has " + std::to_string(s.files.size()));
            const uint64_t puts = store.puts;
            auto p = nd.publish();
            if (!p.ok()) fail("join-online", "", "a new computer with every folder off cannot publish: " + p.status.message);
            if (store.puts != puts || p.value.batchesWritten != 0) fail("join-online", "", "a new computer that only pulled, with every folder off, had something to publish");
        }
        fs::remove_all(base, ec);
        plantJoinDir.clear();
    }
    // quiet (the clause for online-only files): a sync with nothing to do changes no computer's online list and no byte of the reserved folder.
    struct OnlineView {
        std::map<std::string, std::set<std::string>> lists;  // computer name -> its online-only paths
        std::map<std::string, Bytes> reserved;               // "computer/.jd-freed/name" -> bytes
    };
    OnlineView quietBefore;
    OnlineView onlineView() {
        OnlineView v;
        if (!anyOn()) return v;
        for (auto &dp : devs) {
            if (!dp->dev) continue;
            std::set<std::string> &l = v.lists[dp->name];
            for (const OnlineFile &f : dp->dev->onlineList(std::string(), size_t(-1)).files) l.insert(f.path);
            for (const auto &kv : scan(dp->root, ScanMode::All))
                if (!kv.second.dir && under(kv.first, kReservedFolder)) v.reserved[dp->name + "/" + kv.first] = readFile(dp->root / kv.first);
        }
        return v;
    }
    void checkQuietOnline() {
        if (skipped("quiet") || !anyOn()) return;
        const OnlineView after = onlineView();
        for (const auto &kv : quietBefore.lists) {
            auto it = after.lists.find(kv.first);
            if (it == after.lists.end() || it->second != kv.second)
                fail("quiet-online", "", kv.first + " changed its list of online-only files in a round with nothing to do (" + std::to_string(kv.second.size()) + " before, " + std::to_string(it == after.lists.end() ? 0 : it->second.size()) + " after)");
        }
        if (quietBefore.reserved != after.reserved) fail("quiet-online", "", "a byte of a reserved folder changed in a round with nothing to do");
    }
    // temp (for a computer that is on): the reserved folder is allowed, with the index and spare names the design gives it; no other name that starts with ".jd-".
    static bool reservedNameOk(const std::string &leaf) {
        auto hex = [&](size_t at, size_t n) {
            if (leaf.size() < at + n) return false;
            for (size_t i = at; i < at + n; ++i)
                if (!((leaf[i] >= '0' && leaf[i] <= '9') || (leaf[i] >= 'a' && leaf[i] <= 'f'))) return false;
            return true;
        };
        if (leaf.compare(0, 6, "index.") == 0) return leaf.size() == 14 && hex(6, 8);
        if (leaf.size() > 10 && leaf[0] == 's' && hex(1, 8) && leaf[9] == '-') {
            size_t i = 10;
            while (i < leaf.size() && leaf[i] >= '0' && leaf[i] <= '9') ++i;
            return i > 10 && i < leaf.size() && leaf[i] == '.';
        }
        return false;
    }
    void checkTempOnline() {
        Scope prof("checkTempOnline");
        if (skipped("temp")) return;
        for (auto &dp : devs)
            for (const auto &kv : scan(dp->root, ScanMode::All)) {
                const std::string &f = kv.first;
                if (f == kReservedFolder || under(f, kReservedFolder)) {
                    if (allOff({dp->name})) fail("temp-online", f, dp->name + " is off and holds the reserved folder", 1u << dp->idx);
                    if (f == kReservedFolder) continue;
                    if (parentOf(f) != kReservedFolder || kv.second.dir || !reservedNameOk(leafOf(f)))
                        fail("temp-online", f, "a name that does not belong in the reserved folder is on " + dp->name, 1u << dp->idx);
                    continue;
                }
                if (isTempName(f)) fail("temp-online", f, "a temporary file is left on " + dp->name, 1u << dp->idx);
            }
    }
    // off-means-off (promise 22): see noteOffArrival. After every settle nothing the observer saw may be a file placed in an off folder without a record.
    void checkOffMeansOff() {
        Scope prof("checkOffMeansOff");
        if (skipped("off-means-off") || offPending.empty()) return;
        const OffArrival a = offPending.front();
        offPending.clear();
        fail("off-means-off", a.path, "off-means-off: " + devs[size_t(a.dev)]->name + " placed " + a.path + " in a folder it keeps off, though it had never held bytes at that name and it is not a copy of the person's own file", 1u << a.dev);
    }
    // off-means-off (promise 22), the request-log half: see noteOffRead.
    void checkOffFetches() {
        Scope prof("checkOffFetches");
        if (skipped("off-means-off") || offReadPending.empty()) return;
        const OffRead r = offReadPending.front();
        offReadPending.clear();
        fail("off-means-off", r.pack, "off-means-off: " + devs[size_t(r.dev)]->name + " " + r.why, 1u << r.dev);
    }
    // ---- online-only S4a: promise 21, off-is-today. A computer that has never been on (modes) holds nothing of the feature: no reserved folder,
    // no policy, unsure, or proved file in its state folder, a pin of 1, and every batch of its own is the writer's plain version (kJournalVersion) with no Free records. Reads only.
    std::map<DeviceId, uint64_t> offSeq;  // batches of each journal the check has already read
    void checkOffIsToday() {
        Scope prof("checkOffIsToday");
        std::set<std::string> offNames;
        for (auto &dp : devs) {
            Dev &d = *dp;
            if (!allOff({d.name})) continue;
            offNames.insert(d.name);
            if (fileFacts(d.root / kReservedFolder).kind != FileFacts::Missing)
                fail("off-is-today", kReservedFolder, "off-is-today: " + d.name + " is off and its folder holds " + kReservedFolder, 1u << d.idx);
            for (const char *n : {"policy", "unsure", "proved"})
                if (fileFacts(d.state / n).kind != FileFacts::Missing)
                    fail("off-is-today", n, std::string("off-is-today: ") + d.name + " is off and its state folder holds " + n, 1u << d.idx);
            const Bytes pin = readFile(d.state / "pin");
            if (!pin.empty() && std::string(pin.begin(), pin.end()).compare(0, 8, "JDPIN 1\n") != 0)
                fail("off-is-today", "pin", "off-is-today: the pin of " + d.name + " is not JDPIN 1 although it is off", 1u << d.idx);
        }
        if (offNames.empty()) return;
        JournalReader reader(truth, cr());
        auto ids = reader.devices();
        if (!ids.ok()) return;
        for (const DeviceId &id : ids.value) {
            if (junkIds.count(id)) continue;
            const uint64_t had = offSeq.count(id) ? offSeq[id] : 0;
            auto got = reader.readAfter(id, had);
            if (!got.ok()) continue;  // a flipped batch is still in the bucket: the next check looks again from here
            uint64_t top = had;
            for (const Batch &b : got.value) {
                top = std::max(top, b.sequence);
                if (offNames.count(b.deviceName) && (b.version != kJournalVersion || !b.freed.empty()))
                    fail("off-is-today", journalKey(id, b.sequence), "off-is-today: batch " + std::to_string(b.sequence) + " of " + b.deviceName + ", a computer that is off, is version " + std::to_string(b.version) + (b.freed.empty() ? "" : " and holds Free records"));
            }
            offSeq[id] = top;
        }
    }
    // ---- online-only S4a: promise 17, settings (the parts that exist before any file is freed): pin-one-way, policy-lost-honest, the rules
    // the computer works by, and the setup question's order. Reads only (after a settle: every computer has started and synced).
    void checkSettings() {
        Scope prof("checkSettings");
        for (auto &dp : devs) {
            Dev &d = *dp;
            if (!d.onCapable) continue;
            watchPin(d);
            if (!d.dev) continue;
            if (d.appliedBeforePolicy)
                fail("settings", "", "policy-lost-safe: " + d.name + " applied a file from the drive before setPolicy had written its policy", 1u << d.idx);
            if (!d.policySet) continue;
            if (d.pinSeen != 2)
                fail("settings", "", "pin-one-way: " + d.name + " wrote its policy but its pin says " + std::to_string(d.pinSeen) + ", not 2", 1u << d.idx);
            if (d.dev->policyLost() != d.policyRotted)
                fail("settings", "", std::string("policy-lost-honest: ") + d.name + (d.policyRotted ? " has lost its policy file and does not say so" : " says it has lost its policy, but nothing damaged it"), 1u << d.idx);
            if (d.policyRotted) continue;
            std::vector<std::pair<std::string, bool>> probes;
            for (const std::string &f : folderNames) {
                probes.push_back({f, true});
                probes.push_back({f + "/x.txt", false});
                probes.push_back({f + "/s0/y.txt", false});
            }
            for (const std::string &l : leaves) probes.push_back({l, false});
            for (const auto &pr : probes) {
                const FolderRule got = d.dev->folderRule(pr.first, pr.second);
                const FolderRule want = ruleOf(d.policy, pr.first, pr.second) == Rule::Keep ? FolderRule::Keep : FolderRule::Off;
                if (got != want)
                    fail("settings", pr.first, "settings: " + d.name + " works by another rule for " + pr.first + " than the policy it was given", 1u << d.idx);
            }
        }
    }
    void check(bool final) {
        Scope prof("check");
        ++nChecks;
        healFlips();
        plantArmed = final && !opt.plant.empty();
        const bool convergence = converge();  // false: a current file needs a piece that is lost for good
        if (plantArmed && !convergence && (opt.plant == "same" || opt.plant == "state" || opt.plant == "join" || opt.plant == "same-online" || opt.plant == "state-online" || opt.plant == "state-online-list" || opt.plant == "join-online"))
            plantWhy = "the final check does not run check " + opt.plant + " here (a current file needs a piece that is lost for good)";
        if (convergence) {
            plantAt("same");
            plantAt("same-online");
            if (anyOn()) checkSameOnline(); else checkSame();
            plantAt("state");
            plantAt("state-online");
            plantAt("state-online-list");
            if (anyOn()) checkStateOnline(); else checkState();
        }
        plantAt("journal");  // (every check that reads the journals names a damaged one "journal"; the first to read is checkHistory)
        plantAt("history");
        checkHistory();
        plantAt("pieces");
        checkPieces();
        plantAt("temp");
        plantAt("temp-online");
        if (anyOn()) checkTempOnline(); else checkTemp();
        plantAt("quiet");
        quietBefore = onlineView();
        plantAt("quiet-online");
        checkQuiet();
        checkQuietOnline();
        if (convergence) {
            plantAt("join");
            checkJoin();
            if (anyOn()) checkJoinOnline();
        }
        plantAt("secrecy");
        checkSecrecy(final);
        plantAt("off-is-today");
        checkOffIsToday();
        plantAt("settings");
        for (const char *sub : {"settings-order", "settings-policy-lost", "settings-policy-silent", "settings-rule"}) plantAt(sub);
        checkSettings();
        plantAt("rename-followed");
        plantAt("rename-no-false-pair");
        plantAt("own-rename-keeps");
        plantAt("move-online");
        checkRenames();
        plantAt("records-lost");
        plantAt("records-lost-back");
        checkRecordsLost();
        plantAt("off-means-off");
        checkOffMeansOff();
        plantAt("off-fetch");
        checkOffFetches();
        plantAt("no-lost-piece-head");
        plantAt("no-lost-piece-version");
        plantAt("no-lost-piece-jump");
        plantAt("no-lost-piece-plan");
        checkNoLostPiece();
        log(~0u, "-- checked");
    }

    // ---- retention (Options::retention; amendments R1 to R4 and R11). Everything here is skipped, with no draw, unless the option is given.
    // The service's TRUE time is svcNow(): one second a step plus the jumps of days. Every object's LastModified is it. The service's Date
    // header is svcDate(): the true time plus dateSkew, which stays within minutes, except in an episode (a Date hours or days off, forward
    // or back, for a few steps). Each computer's own clock is the true time plus its clockSkew; one computer of a run is months off.
    // The oracle of no-lost-piece reads the true time and the bucket, never engine/cleanplan.cpp.
    static constexpr int64_t kSvcBase = kClockBase / 1000;
    // The one slack of the oracle. R2: plan() works from the service's Date and refuses only when it is more than 1 hour from the computer's own
    // time, so a removal the engine may make is judged by a Date up to an hour fast; the oracle's horizon (retention + 7 days) is that much shorter.
    // The retention itself is kept for 7 days more than the promise, so this is no loss of the promise.
    static constexpr int64_t kPlanTimeTolerance = 3600;
    int64_t svcJump = 0, dateSkew = 0;
    int dateEpisodeLeft = 0;
    int badClock = -1;
    struct PolicyAt { int64_t when; uint64_t days; };
    std::vector<PolicyAt> policyLog;  // every setting the drive was given, with the LastModified of its object (none yet: Forever)
    std::set<std::string> policySeen;
    bool inInterleave = false;
    std::unique_ptr<SimStore> cleanStore;
    // counters
    uint64_t nJumps = 0, nEpisodes = 0, nPolicySet = 0, nOfflineLong = 0, nCleanSteps = 0, nCleanPlans = 0, nCleanPlanPacks = 0, nCleanBytes = 0, nCleanVoid = 0,
             nCleanDeleted = 0, nCleanSkipped = 0, nCleanCopied = 0, nCleanIntents = 0, nCleanPruned = 0, nCleanPolicyWait = 0, nCleanNotSettled = 0, nCleanChanged = 0, nCleanKilled = 0, nSwept = 0, nSweepRestored = 0, nRestoreHolds = 0, nInterleaved = 0, nNlpSettles = 0, nNlpHeadPieces = 0, nNlpVersionPieces = 0, nNlpHoldPieces = 0, nNlpUnann = 0, nNlpUnknown = 0, nNlpGrown = 0;
    std::map<std::string, uint64_t> nCleanRefused;
    std::set<std::pair<std::string, Fingerprint>> nlpGood;  // (pack, piece) read back whole once
    struct SimHold {  // a restore or export hold (R8): the sim keeps its own until the engine writes them
        std::vector<VersionId> versions;
        int64_t renewedAt = 0;
    };
    std::vector<SimHold> simHolds;
    std::vector<std::pair<std::unique_ptr<HoldKeeper>, SimHold>> heldRestores;   // holds a sim restore has taken through a Device, and what the oracle is told of them
    int cleanDepth = 0;
    // F2 3: the clock of the service does not jump all the time. A jump is taken at most once in 100 to 300 steps, and of the jumps of 20 days or
    // more (which make every old version old at once, so that plan() refuses the sweep as too large) a run takes few: the rest are 8 days. Else
    // a run would never see a cleaner remove a pack. Returns the seconds the clock may move now (0: not now).
    int64_t nextJumpAt = 0;
    int bigJumpsLeft = 3;  // (a run that deletes: one, and a jump from 4 days up counts)
    int64_t takeJump(int64_t secs) {
        if (int64_t(step) < nextJumpAt || svcJump >= int64_t(40) * 365 * 86400) return 0;
        nextJumpAt = int64_t(step) + 100 + int64_t(rnd(201));
        if (secs >= (opt.pretendDelete ? int64_t(4) : int64_t(20)) * 86400) {
            if (bigJumpsLeft <= 0) return opt.pretendDelete ? int64_t(3) * 86400 : int64_t(8) * 86400;
            --bigJumpsLeft;
            if (opt.pretendDelete) return std::min<int64_t>(secs, int64_t(12) * 86400);  // (the sweep must fit in 20% of the drive)
        }
        return secs;
    }
    // A run that deletes lets the service's clock run half an hour a step (5000 steps are about 100 days), so that the data ages bit by bit: with
    // all of it written in the first minutes of the true clock, every jump would make all of it old at once and plan() would refuse the sweep as too
    // large (R4: 20% of the drive) every time. Other runs: a second a step.
    int64_t svcTick() const { return opt.pretendDelete ? 1800 : 1; }
    int64_t svcNow() const { return kSvcBase + int64_t(step) * svcTick() + svcJump; }
    int64_t svcDate() const { return svcNow() + dateSkew; }
    int64_t localNow(const Dev &d) const { return svcNow() + d.clockSkew; }

    void retentionInit() {
        if (opt.pretendDelete) bigJumpsLeft = 1;
        mem.modifiedClock = [this]() { return svcNow(); };
        mem.serviceClock = [this]() { return svcDate(); };
        // The store of every cleaner and sweeper of the run: no faults armed. A removal under packs/ or trash/ through any store of the run is
        // judged here, at the service's true time of that moment, before the object goes (F2 1+2).
        cleanStore.reset(new SimStore(mem));
        cleanStore->passTimes = true;
        cleanStore->beforeRemove = [this](const std::string &k) {
            judgeRemoval(k);
            for (auto it = nlpGood.begin(); it != nlpGood.end();) it = it->first == k ? nlpGood.erase(it) : std::next(it);
        };
        for (auto &dp : devs) dp->store->beforeRemove = cleanStore->beforeRemove;
        badClock = int(rnd(devs.size()));
        for (auto &dp : devs) {
            dp->store->passTimes = true;
            dp->clockSkew = dp->idx == badClock ? (chance(50) ? 1 : -1) * int64_t(30 + rnd(337)) * 86400 : int64_t(rnd(1801)) - 900;
        }
        // The first setting (the drive's setup writes one): 30 days, as a new drive has.
        auto w = writePolicy(mem, cr(), devs[0]->id, kNewDriveRetentionDays, true);
        if (w.ok()) noteNewPolicies(kNewDriveRetentionDays);
        log(~0u, "retention: the clock of " + devs[size_t(badClock)]->name + " is " + std::to_string(devs[size_t(badClock)]->clockSkew / 86400) + " days off");
    }
    // The settings that are new in the bucket since the last look, each with the LastModified of its object (what the oracle orders by).
    void noteNewPolicies(uint64_t days) {
        for (const auto &kv : mem.objects) {
            if (kv.first.compare(0, 7, "policy/") != 0 || !policySeen.insert(kv.first).second) continue;
            const auto m = mem.modified.find(kv.first);
            policyLog.push_back({m == mem.modified.end() ? svcNow() : m->second, days});
        }
    }
    // The setting the oracle holds in force at time t: the newest by LastModified (a tie: the longer), Forever before the first.
    uint64_t oracleInForce(int64_t t) const {
        const PolicyAt *best = nullptr;
        for (const PolicyAt &p : policyLog)
            if (p.when <= t && (!best || p.when > best->when || (p.when == best->when && p.days > best->days))) best = &p;
        return best ? best->days : kForeverDays;
    }
    // R3: the longest setting in force at any moment of the last 7 days.
    uint64_t oracleEffective() const {
        const int64_t now = svcNow(), from = now - int64_t(7) * 86400;
        uint64_t most = oracleInForce(from);
        for (const PolicyAt &p : policyLog)
            if (p.when > from && p.when <= now) most = std::max(most, oracleInForce(p.when));
        return most;
    }

    // One step of the retention kinds (about 8 in 100): time passes, the Date header goes wrong, the policy changes, a computer is off past the wait,
    // or a cleaner takes a step. True when the step was one of them.
    bool retentionStep(Dev &d) {
        if (dateEpisodeLeft > 0 && --dateEpisodeLeft == 0) dateSkew = int64_t(rnd(601));
        const uint64_t f = rnd(1000);
        if (f < 20) {  // time passes
            static const int64_t secs[] = {3600, 86400, 3 * 86400, 8 * 86400, 20 * 86400, 40 * 86400, 100 * 86400, 400 * 86400};
            static const uint64_t wt[] = {8, 8, 5, 4, 3, 2, 1, 1};
            uint64_t r = rnd(32);
            size_t k = 0;
            while (r >= wt[k]) r -= wt[k++];
            const int64_t by = takeJump(secs[k]);
            if (by > 0) {
                svcJump += by;
                ++nJumps;
                log(~0u, "the clock of the service jumps " + std::to_string(by / 3600) + " hours");
            }
        } else if (f < 30) {  // the clocks go wrong
            ++nEpisodes;
            const uint64_t k = rnd(5);
            if (k == 0) { dateSkew = int64_t(rnd(601)); dateEpisodeLeft = 0; }
            else if (k == 1) { dateSkew = 7200 + int64_t(rnd(3 * 86400)); dateEpisodeLeft = 5 + int(rnd(40)); }
            else if (k == 2) { dateSkew = -(7200 + int64_t(rnd(86400))); dateEpisodeLeft = 5 + int(rnd(40)); }
            else if (k == 3) devs[size_t(badClock)]->clockSkew = (chance(50) ? 1 : -1) * int64_t(rnd(366)) * 86400;
            else d.clockSkew = int64_t(rnd(1801)) - 900;
            logDev(d, "clocks: the Date header is " + std::to_string(dateSkew) + " s off, the clock of " + devs[size_t(badClock)]->name + " " + std::to_string(devs[size_t(badClock)]->clockSkew / 86400) + " days");
        } else if (f < 38) {
            retentionPolicyStep(d);
        } else if (f < 41) {  // a computer off past the wait (and often past 90 days), its user still working
            if (d.offline) return true;
            d.offline = true;
            d.offlineLeft = 20 + int(rnd(80));
            svcJump += std::max<int64_t>(takeJump(int64_t(8 + rnd(113)) * 86400), 0);
            ++nOfflineLong;
            logDev(d, "goes offline for " + std::to_string(d.offlineLeft) + " steps, and the service's clock moves on by weeks");
        } else if (f < 81) {
            if (!d.offline) cleanerStep(d);
        } else {
            return false;
        }
        return true;
    }

    void retentionPolicyStep(Dev &d) {
        if (d.down || d.offline) return;
        if (opt.pretendDelete && (step < opt.steps * 6 / 10 || !chance(30))) return;  // (F2 3: a drive that deletes keeps its first setting while the data ages: a shorter one makes all of it old at once and plan() refuses the sweep as too large)
        if (!d.dev) makeDevice(d);
        d.store->arm(0, false, 0);
        auto now = d.dev->retention();
        if (!now.ok()) { logDev(d, "retention: cannot read the setting: " + now.status.message); return; }
        static const uint64_t choices[] = {7, 30, 365, kForeverDays};
        const uint64_t days = choices[rnd(4)];
        Status s = d.dev->setRetention(days, now.value.chosenDays);
        noteNewPolicies(days);
        if (s.ok()) ++nPolicySet;
        logDev(d, "retention: keep for " + (days == kForeverDays ? std::string("ever") : std::to_string(days) + " days") + (s.ok() ? "" : " (not written: " + s.message + ")"));
    }

    // ---- the cleaner: the engine's own (engine/cleaner.h), run on the bucket of the sim at the clocks of the sim. A step of a computer is one run() of its
    // Cleaner and then one run() of its Sweeper (trash after 14 days). A kill (a hook answers true) and the steps of other computers, and a hold taken
    // by a restore, come between the engine's own steps through CleanerHooks. Every removal goes through SimStore::remove, which judges it (no-lost-piece).
    // With the plant of one of the rules (Options::plant no-lost-piece-hold, -holdorder, -settle, -policy, -copy, -sweep) that one rule is turned off.
    bool ruleDropped(const char *rule) {
        const std::string &p = opt.plant;
        const char *want = p == "no-lost-piece-hold" ? "hold-recheck" : p == "no-lost-piece-holdorder" ? "hold-order" : p == "no-lost-piece-policy" ? "policy-wait"
                         : p == "no-lost-piece-copy" ? "trash-copy" : p == "no-lost-piece-sweep" ? "liveness" : nullptr;
        if (!want || std::strcmp(want, rule) != 0) return false;
        plantFired = true;
        return true;
    }
    // S2: this computer's own writer state is settled (the after-check done, nothing announced is missing). A computer in the middle of a publish
    // cannot say so. The plant no-lost-piece-settle leaves S2 out.
    bool settleOwn(Dev &d) {
        if (opt.plant == "no-lost-piece-settle") { plantFired = true; return true; }
        if (d.inHook || d.down || d.offline) return false;
        // Read from the computer's state folder, so that no Device is made, opened, or healed here (the runner does that, slice E4b): settled
        // when nothing is announced-missing and no pack is pending in state/gc-pending (8 magic, u64 flag, u64 count, 32 bytes each, a checksum).
        if (!unannouncedOf(d).empty()) return false;
        std::ifstream in(d.state / "gc-pending", std::ios::binary);
        if (!in) return true;
        const Bytes raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (raw.size() < 24 + 32) return false;   // damaged: not known to be empty
        uint64_t n = 0;
        for (int i = 0; i < 8; ++i) n |= uint64_t(raw[16 + size_t(i)]) << (8 * i);
        return n == 0;
    }
    std::function<bool()> cleanerHook(Dev &d) {
        Dev *dp = &d;
        return [this, dp]() {
            interleaveAtCleaner(*dp);
            return chance(3);   // (the computer dies here)
        };
    }
    void makeCleaner(Dev &d) {
        Dev *dp = &d;
        CleanerConfig c;
        c.store = cleanStore.get();
        c.crypto = cr();
        c.self = d.id;
        c.localClock = [this, dp]() { return localNow(*dp); };
        c.listAfterWriteProven = true;
        c.settleOwn = [this, dp]() { return settleOwn(*dp); };
        c.hooks.stopAfterIntent = c.hooks.stopAfterCopy = c.hooks.stopAfterVerify = c.hooks.stopAfterRemove = c.hooks.stopAfterLook = c.hooks.stopAfterRecheck = cleanerHook(d);
        c.hooks.dropRule = [this](const char *rule) { return ruleDropped(rule); };
        // Between the cleaner's reading of the journals and of gc/hold/ a restore may take its hold (the same with the rule "holds first" on or off).
        c.hooks.afterJournals = [this]() {
            if (inInterleave || writerStub() || !chance(20)) return;
            inInterleave = true;
            takeRestoreHold();
            inInterleave = false;
        };
        d.cleaner.reset(new jd::Cleaner(std::move(c)));
    }
    void makeSweeper(Dev &d) {
        Dev *dp = &d;
        SweepConfig c;
        c.store = cleanStore.get();
        c.crypto = cr();
        c.self = d.id;
        c.localClock = [this, dp]() { return localNow(*dp); };
        c.listAfterWriteProven = true;
        c.seenPath = (d.state / "trash-seen").string();
        c.beforeRemove = [this, dp](const std::string &) { interleaveAtCleaner(*dp); };
        c.dropRule = [this](const char *rule) { return ruleDropped(rule); };
        d.sweeper.reset(new jd::Sweeper(std::move(c)));
    }
    void cleanerStep(Dev &d) {
        const uint64_t deletedBefore = nCleanDeleted;
        ++cleanDepth;
        cleanerStepInner(d);
        if (--cleanDepth == 0) releaseHolds();
        if (writerStub() && nCleanDeleted != deletedBefore) forgetRemovedPacks();
    }
    void cleanerStepInner(Dev &d) {
        using O = CleanerReport::Outcome;
        ++nCleanSteps;
        if (!opt.pretendDelete || d.down || !cleanStore) return;   // (without pretendDelete nothing is removed: the step only looked)
        if (!d.cleaner) makeCleaner(d);
        const CleanerReport r = d.cleaner->run();
        nCleanDeleted += r.removed;
        nCleanCopied += r.copied;
        nCleanSkipped += r.skipped;
        nCleanVoid += r.voided + r.intentsDropped;
        nCleanIntents += r.intentsWritten;
        nCleanPruned += r.pruned;
        if (r.outcome == O::Refused) ++nCleanRefused[whyName(r.refused.why)];
        else if (r.outcome == O::Failed) ++nCleanRefused["(store failed)"];
        else if (r.outcome == O::PolicyWait) ++nCleanPolicyWait;
        else if (r.outcome == O::NotSettled) ++nCleanNotSettled;
        else if (r.outcome == O::Changed) ++nCleanChanged;
        d.cleanerActive = r.outcome == O::IntentWritten || r.outcome == O::Waiting || r.outcome == O::Executed || r.outcome == O::Changed || r.outcome == O::Stopped;
        if (r.intentsWritten) logDev(d, "cleaner: " + std::to_string(r.intentsWritten) + " intents written");
        if (r.removed) logDev(d, "cleaner: removed " + std::to_string(r.removed) + " packs (" + std::to_string(r.copied) + " copied to trash/)");
        if (r.outcome == O::Stopped) { d.cleaner.reset(); ++nCleanKilled; return; }   // (the computer died: its program starts again)
        if (!d.sweeper) makeSweeper(d);
        const SweepReport w = d.sweeper->run();
        nSwept += w.removed;
        nSweepRestored += w.restored;
        if (w.removed || w.restored) logDev(d, "sweep: " + std::to_string(w.removed) + " trash copies removed, " + std::to_string(w.restored) + " packs restored");
    }
    // The stand-in for the writer's half (R6, slice D), until D exists. A computer's piece index, in memory and in its cache folder, never forgets a
    // pack that is gone from the bucket, so a put of the same bytes later reuses a piece of it and journals a batch that names a pack that is no more
    // (a loss no plan() causes: the engine has no writer's half yet). The stand-in: after a removal every computer's program starts again with no
    // cached pack index, so it reads the bucket's packs anew at its next step. It cannot reach a put that is in the middle of its steps, so under it
    // the cleaner takes no step at a hook of a publish. Off with --no-writer-stub, which shows the loss.
    bool writerStub() const { return opt.pretendDelete && !opt.noWriterStub; }
    void forgetRemovedPacks() {
        std::error_code ec;
        for (auto &dp : devs) {
            dp->dev.reset();
            fs::remove(dp->state / "cache" / "packs", ec);
            dp->checkKnown = true;
        }
    }
    // The plants remove a pack here; the judgement is in SimStore::remove, so it is the same one as for the engine's own removals.
    void removePack(const std::string &key) { cleanStore->remove(key); }
    // At a hook of a computer's publish a cleaner (another computer's, or its own as a thread of the program would) may take its next step.
    void interleaveAtPublish(Dev &d) {
        if (inInterleave || inQuietCheck || writerStub() || !chance(10)) return;
        std::vector<Dev *> c;
        for (auto &dp : devs)
            if (!dp->down && !dp->offline && (dp->cleanerActive || dp.get() == &d)) c.push_back(dp.get());
        inInterleave = true;
        d.inHook = true;
        ++nInterleaved;
        cleanerStep(*pick(c));
        d.inHook = false;
        inInterleave = false;
    }
    // At a hook of the engine's cleaner (between its steps): another computer's cleaner or sweeper takes a step, or a restore takes a hold.
    void interleaveAtCleaner(Dev &self) {
        if (inInterleave || writerStub() || !chance(25)) return;
        inInterleave = true;
        ++nInterleaved;
        if (rnd(3) == 0) {
            std::vector<Dev *> c;
            for (auto &dp : devs)
                if (dp.get() != &self && !dp->down && !dp->offline) c.push_back(dp.get());
            if (!c.empty()) cleanerStep(*pick(c));
        } else {
            takeRestoreHold();
        }
        inInterleave = false;
    }
    // The versions that put a piece held by the pack `packKey` (what a restore of one of their files will read).
    std::vector<VersionId> versionsHolding(const std::string &packKey) {
        std::vector<VersionId> out;
        auto idx = readPackIndex(mem, packKey, cr());
        if (!idx.ok()) return out;
        std::set<Fingerprint> pieces;
        for (const PackEntry &e : idx.value) pieces.insert(e.fp);
        JournalReader reader(truth, cr());
        auto ids = reader.devices();
        if (!ids.ok()) return out;
        for (const DeviceId &id : ids.value) {
            auto got = reader.readAfter(id, 0);
            if (!got.ok()) continue;
            for (const Batch &b : got.value)
                for (size_t i = 0; i < b.changes.size() && out.size() < 40; ++i) {
                    if (b.changes[i].kind != Change::Put) continue;
                    for (const RecipePiece &p : b.changes[i].recipe.pieces)
                        if (pieces.count(p.fp)) { out.push_back(VersionId{b.device, b.sequence, uint32_t(i)}); break; }
                }
        }
        return out;
    }
    // A restore that is on its way takes a hold (R8) through a computer's Device, on versions that a pack the cleaners are about to remove holds
    // the pieces of (else any pack). The hold stays until the cleaner step that was running when it began is over (releaseHolds).
    void takeRestoreHold() {
        if (heldRestores.size() >= 2) return;
        std::vector<Dev *> c;
        for (auto &dp : devs)
            if (!dp->down && !dp->offline && !dp->inHook) c.push_back(dp.get());
        if (c.empty()) return;
        Dev &h = *pick(c);
        std::vector<std::string> packs;
        auto intents = listIntents(*cleanStore, cr(), std::string(), nullptr);
        if (intents.ok()) for (const ListedIntent &li : intents.value.intents) for (const IntentPack &p : li.body.packs) if (mem.objects.count(packKeyOfName(p.name))) packs.push_back(packKeyOfName(p.name));
        if (packs.empty()) for (const auto &kv : mem.objects) if (kv.first.compare(0, 6, kPackPrefix) == 0) packs.push_back(kv.first);
        if (packs.empty()) return;
        const std::vector<VersionId> versions = versionsHolding(pick(packs));
        if (versions.empty()) return;
        if (!h.dev) makeDevice(h);
        h.store->arm(0, false, 0);
        if (!h.dev->open().ok()) return;
        std::unique_ptr<HoldKeeper> keeper = DeviceReaderAccess::makeHold(*h.dev);
        if (!keeper) return;   // no cleanup is in play on this drive yet for that computer: a restore writes no hold then
        if (!keeper->begin(versions).ok()) return;
        ++nRestoreHolds;
        SimHold sh;
        sh.versions = versions;
        sh.renewedAt = svcNow();
        heldRestores.push_back({std::move(keeper), sh});
        simHolds.clear();
        for (const auto &hr : heldRestores) simHolds.push_back(hr.second);
        logDev(h, "restore: a hold on " + std::to_string(versions.size()) + " versions");
    }
    void releaseHolds() {
        if (heldRestores.empty()) return;
        for (auto &hr : heldRestores) hr.first->finish();
        heldRestores.clear();
        simHolds.clear();
    }

    // ---- the promise no-lost-piece (R11). At every settle every piece that something still needs is readable from packs/ (trash/ does not count):
    //   (1) a head of any path (visible, conflict copy, kept copy, hidden, dropped), whatever its age;
    //   (2) a version that is live under R1: not every version that replaced it is old, old being longer ago than the effective retention plus
    //       7 days, the age taken from the service's LastModified of the replacing journal object (true time: what the pretend clocks say
    //       decides nothing). With a retention of Forever, every version. An hour less is asked of the oracle, the tolerance the plan allows of
    //       the service's Date against a computer's clock (R2), so a Date that is only an hour fast does not make a removal a loss;
    //   (3) a version a fresh hold (R8: renewed within 24 hours) names;
    //   (4) a pack that a computer has uploaded and not announced yet (its state file `unannounced`): an unpublished put's pieces.
    // The unpublished puts of the people's files (the ledgers) are published by a settle, so they are heads by then; what a put reuses and does not
    // yet journal is the writer's half, which no settle can see before it is journaled. A piece that rot or a flip made unreadable (rotted, lost)
    // belongs to the old checks and is not judged here.
    struct NlpWhy {
        int rank = 9;        // 0 head, 1 version in retention, 2 hold
        std::string path;
        std::string where;   // "batch N of journal xxxxxxxx"
        std::string age;     // for a version: how long ago its newest replacement was written
    };
    struct NlpVer {
        const Change *c = nullptr;
        uint64_t lamport = 0;
        DeviceId dev{};
        uint64_t seq = 0;
        uint32_t idx = 0;
        int64_t lm = kNoTime;
        bool replaced = false, young = false;
        int64_t newestReplacerAge = -1;
    };
    static bool nlpBefore(const NlpVer &a, const NlpVer &b) {
        return std::tie(a.lamport, a.dev, a.seq, a.idx) < std::tie(b.lamport, b.dev, b.seq, b.idx);
    }
    // The live pieces with the strongest reason each. `batches` keeps the journals alive (the versions point into them).
    // `unknown` is set when a batch of the truth cannot be read: the pieces it might name are then live (R11), and the caller must count every
    // piece of the bucket as live. A journal folder of the junk step (random bytes made by the sim for a computer that does not exist) is
    // proven to name nothing by how it was made, so it is skipped, unless it does read as batches, which are then counted.
    std::map<Fingerprint, NlpWhy> nlpLiveSet(std::vector<Batch> &batches, bool *unknown = nullptr) {
        JournalReader reader(truth, cr());
        auto ds0 = reader.devices();
        if (!ds0.ok()) fail("no-lost-piece", "", "cannot list journals");
        for (const DeviceId &id : ds0.value) {
            auto got = reader.readAfter(id, 0);
            if (!got.ok()) {
                if (junkIds.count(id)) continue;
                if (!unknown) fail("no-lost-piece", "", "damaged journal: " + got.status.message);
                *unknown = true;
                continue;
            }
            for (Batch &b : got.value) batches.push_back(std::move(b));
        }
        const uint64_t eff = oracleEffective();
        const int64_t now = svcNow();
        std::vector<NlpVer> vers;
        std::map<VersionId, size_t> byId;
        for (const Batch &b : batches) {
            const auto m = mem.modified.find(journalKey(b.device, b.sequence));
            for (size_t i = 0; i < b.changes.size(); ++i) {
                if (b.changes[i].kind == Change::Folder) continue;
                NlpVer v;
                v.c = &b.changes[i];
                v.lamport = b.lamport;
                v.dev = b.device;
                v.seq = b.sequence;
                v.idx = uint32_t(i);
                v.lm = m == mem.modified.end() ? kNoTime : m->second;
                byId[VersionId{b.device, b.sequence, uint32_t(i)}] = vers.size();
                vers.push_back(v);
            }
        }
        // Young: the replacement is not clearly older than the horizon. No LastModified known: young.
        auto young = [&](const NlpVer &o) {
            if (eff == kForeverDays || o.lm == kNoTime) return true;
            const __int128 horizon = (__int128)eff * 86400 + int64_t(7) * 86400 - kPlanTimeTolerance;
            return (__int128)(now - o.lm) < horizon;
        };
        for (const NlpVer &o : vers) {
            auto refer = [&](const VersionId &target, bool samePath) {
                auto it = byId.find(target);
                if (it == byId.end()) return;
                NlpVer &t = vers[it->second];
                if (!nlpBefore(t, o)) return;
                if (samePath && t.c->path != o.c->path) return;
                t.replaced = true;
                if (young(o)) {
                    t.young = true;
                    if (o.lm != kNoTime) t.newestReplacerAge = t.newestReplacerAge < 0 ? now - o.lm : std::min<int64_t>(t.newestReplacerAge, now - o.lm);
                }
            };
            if (!o.c->base.none()) refer(o.c->base, false);
            for (const VersionId &r : o.c->replaces) refer(r, true);
        }
        nlpNamedAt.clear();
        for (const NlpVer &v : vers)
            if (v.c->kind == Change::Put)
                for (const RecipePiece &p : v.c->recipe.pieces) {
                    int64_t &at = nlpNamedAt[p.fp];
                    at = at == kNoTime || v.lm == kNoTime ? kNoTime : std::max(at, v.lm);
                }
        std::map<Fingerprint, NlpWhy> live;
        auto note = [&](const Fingerprint &fp, int rank, const NlpVer &v) {
            auto it = live.find(fp);
            if (it != live.end() && it->second.rank <= rank) return;
            NlpWhy w;
            w.rank = rank;
            w.path = v.c->path;
            w.where = "batch " + std::to_string(v.seq) + " of journal " + toHex(v.dev).substr(0, 8);
            if (rank == 1) w.age = v.newestReplacerAge < 0 ? "unknown" : std::to_string(v.newestReplacerAge / 86400) + " days";
            live[fp] = w;
        };
        for (const NlpVer &v : vers) {
            if (v.c->kind != Change::Put) continue;
            if (!v.replaced) { for (const RecipePiece &p : v.c->recipe.pieces) note(p.fp, 0, v); }
            else if (v.young) { for (const RecipePiece &p : v.c->recipe.pieces) note(p.fp, 1, v); }
        }
        for (const SimHold &h : simHolds) {
            if (now - h.renewedAt > int64_t(24) * 3600) continue;
            for (const VersionId &id : h.versions) {
                auto it = byId.find(id);
                if (it != byId.end() && vers[it->second].c->kind == Change::Put)
                    for (const RecipePiece &p : vers[it->second].c->recipe.pieces) note(p.fp, 2, vers[it->second]);
            }
        }
        return live;
    }
    // The packs this computer has uploaded and not announced (its state file, engine/device.cpp "unannounced": 8 magic, u64 count, 32 bytes each).
    std::vector<std::string> unannouncedOf(const Dev &d) {
        std::vector<std::string> out;
        std::ifstream in(d.state / "unannounced", std::ios::binary);
        const Bytes raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (raw.size() < 16 + 32) return out;
        uint64_t n = 0;
        for (int i = 0; i < 8; ++i) n |= uint64_t(raw[8 + size_t(i)]) << (8 * i);
        if (n > (raw.size() - 16 - 32) / 32) return out;
        for (uint64_t i = 0; i < n; ++i) {
            Fingerprint name;
            std::memcpy(name.data(), &raw[16 + size_t(i) * 32], 32);
            out.push_back(packKeyOfName(name));
        }
        return out;
    }
    // The words of a loss (one place, so that the check at a settle and the judgement at a removal say the same). `when`: "" at a settle, else
    // what was being removed.
    void failLost(const NlpWhy &w, const Fingerprint &fp, const std::string &when) {
        const std::string name = toHex(fp).substr(0, 12);
        std::string tail = when.empty() ? std::string(" and is readable from no pack of the bucket") : " and " + when;
        if (when.empty()) {
            const auto rf = removedFrom.find(fp);
            const auto nm = nlpNamedAt.find(fp);
            if (rf != removedFrom.end())
                tail += "; the cleaner removed the pack " + rf->second.first + " that held it at " + std::to_string(rf->second.second - kSvcBase) + " s, and the newest journal object that puts it was written at " + (nm == nlpNamedAt.end() ? std::string("?") : std::to_string(nm->second - kSvcBase)) + " s";
        }
        if (w.rank == 0 && w.path.empty())
            fail("no-lost-piece", "", "no-lost-piece: the piece " + name + " might be named by a batch that cannot be read (R11: it is live)" + tail);
        if (w.rank == 0)
            fail("no-lost-piece", w.path, "no-lost-piece: the piece " + name + " of " + w.path + " is named by a head of that path (" + w.where + ")" + tail);
        if (w.rank == 1)
            fail("no-lost-piece", w.path, "no-lost-piece: the piece " + name + " of an old version of " + w.path + " (" + w.where + ") is named by a version still in retention (its newest replacement is " + w.age + " old; the drive keeps " + (oracleEffective() == kForeverDays ? std::string("for ever") : std::to_string(oracleEffective()) + " days and 7 more") + ")" + tail);
        fail("no-lost-piece", w.path, "no-lost-piece: the piece " + name + " of " + w.path + " is named by a fresh hold" + tail);
    }
    bool nlpReadable(const PieceLocation &w, const Fingerprint &fp) {
        if (nlpGood.count({w.packKey, fp})) return true;
        if (!readPiece(mem, w, fp, cr()).ok()) return false;
        nlpGood.insert({w.packKey, fp});
        return true;
    }
    // The pieces that, once the cleaner has taken their last readable copy while nothing needed them, are not excused by rot (see judgeRemoval).
    std::map<Fingerprint, int64_t> removedLastCopy;  // piece -> true service time of that removal
    std::map<Fingerprint, std::pair<std::string, int64_t>> removedFrom;  // every piece the cleaner took: its pack and the time
    std::map<Fingerprint, int64_t> nlpNamedAt;       // (set by nlpLiveSet) piece -> LastModified of the newest journal object that puts it
    uint64_t nRemovalJudged = 0, nRemovalPieces = 0;

    // F2 1+2, 5, 6: the judgement at the moment a pack is removed, at svcNow() and from the bucket alone. For every piece of the pack that is live now
    // (R1, R3 as the oracle holds them; with a batch that cannot be read, every piece) and has no other readable copy in packs/: a loss. A piece
    // whose copy in this pack is not readable either was unreadable everywhere before the cleaner acted, and is not the cleaner's doing. A pack whose
    // index cannot be read is not removable at all (R2: what it names is unknown, so it counts as live). A piece that nothing needs but whose last
    // readable copy goes is remembered: rot elsewhere excuses it no longer (checkNoLostPiece).
    void judgeRemoval(const std::string &key) {
        const bool trash = key.compare(0, 6, kTrashPrefix) == 0;   // a copy in trash/: the pieces it holds must have a readable copy in packs/ (or be needed by nothing)
        if (!opt.retention || skipped("no-lost-piece") || !mem.objects.count(key) || (key.compare(0, 6, kPackPrefix) != 0 && !trash)) return;
        Scope prof("judgeRemoval");
        ++nRemovalJudged;
        const std::string when = "was in the " + std::string(trash ? "trash copy " : "pack ") + key.substr(6, 12) + ", which was removed from the bucket at that moment (judged at the service's true time of the removal, " + std::to_string(svcNow() - kSvcBase) + " s after the start, before any sync)";
        auto idx = readPackIndex(mem, key, cr());
        if (!idx.ok() && trash) return;   // a damaged copy in trash/ holds nothing anyone can read
        if (!idx.ok())
            fail("no-lost-piece", "", "no-lost-piece: the pack " + key.substr(6, 12) + " was removed from the bucket and its index cannot be read: what it names is unknown and counts as live (R2: such a pack is not removable)");
        std::vector<Batch> batches;
        bool unknown = false;
        const std::map<Fingerprint, NlpWhy> live = nlpLiveSet(batches, &unknown);
        PieceIndex index;
        std::vector<std::string> damaged;
        if (!index.rebuild(mem, &damaged, cr()).ok()) fail("no-lost-piece", "", "cannot read the packs");
        NlpWhy unknownWhy;
        unknownWhy.rank = 0;
        for (const PackEntry &e : idx.value) {
            ++nRemovalPieces;
            if (!trash) removedFrom[e.fp] = {key.substr(6, 12), svcNow()};
            const auto l = live.find(e.fp);
            const NlpWhy *why = l != live.end() ? &l->second : unknown ? &unknownWhy : nullptr;
            bool other = false, self = false;
            for (const PieceLocation &w : index.locations(e.fp)) {   // (packs/ only)
                if (!nlpReadable(w, e.fp)) continue;
                if (w.packKey == key) self = true;
                else other = true;
            }
            if (trash) {
                PieceLocation here;
                here.packKey = key;
                here.offset = e.offset;
                here.length = e.length;
                self = nlpReadable(here, e.fp);
            }
            if (other || !self) continue;
            if (why) failLost(*why, e.fp, when);
            if (trash) continue;   // (nothing needed it, and it was no longer in packs/: the pack's own removal took its last copy from there)
            removedLastCopy[e.fp] = svcNow();
            lost.insert(e.fp);  // (the old checks allow it to be unreadable, as for a rotted piece nobody holds: nothing needed it when the cleaner took it)
        }
        for (auto it = removedLastCopy.begin(); it != removedLastCopy.end();) {  // (a piece put again since is readable, and rot may excuse it again)
            bool back = false;
            for (const PieceLocation &w : index.locations(it->first))
                if (w.packKey != key && nlpReadable(w, it->first)) { back = true; break; }
            it = back ? removedLastCopy.erase(it) : std::next(it);
        }
    }
    void checkNoLostPiece() {
        if (!opt.retention || skipped("no-lost-piece")) return;
        Scope prof("checkNoLostPiece");
        ++nNlpSettles;
        std::vector<Batch> batches;
        bool unknown = false;
        std::map<Fingerprint, NlpWhy> live = nlpLiveSet(batches, &unknown);
        PieceIndex index;
        std::vector<std::string> damaged;
        if (!index.rebuild(mem, &damaged, cr()).ok()) fail("no-lost-piece", "", "cannot read the packs");
        if (unknown) {  // R11: what a batch that cannot be read might name is live; every piece of a pack whose index reads
            ++nNlpUnknown;
            NlpWhy any;
            any.rank = 0;
            for (const auto &p : packsWithPieces())
                for (const PackEntry &e : p.second) live.emplace(e.fp, any);
        }
        // What rot or a flip made unreadable belongs to the old checks (checkRot) and is not judged here, with one limit: a piece whose last
        // readable copy the cleaner took while nothing needed it is not excused by a rotted copy that happens to remain (F2 5).
        std::set<Fingerprint> exempt;
        for (const auto &r : rotted) exempt.insert(r.second);
        for (const Fingerprint &f : lost) exempt.insert(f);
        for (const auto &f : removedLastCopy) exempt.erase(f.first);
        const NlpWhy *worst = nullptr;
        Fingerprint worstFp{};
        for (const auto &kv : live) {
            if (exempt.count(kv.first)) continue;
            bool readable = false;
            for (const PieceLocation &w : index.locations(kv.first))
                if (nlpReadable(w, kv.first)) { readable = true; break; }
            // A piece the cleaner took when nothing needed it, and that nothing but a longer retention (chosen since) needs now: no batch that puts it
            // is newer than the removal. One a later batch puts is a loss (the writer's half: a put reused a piece that was on its way out).
            const auto gone = removedLastCopy.find(kv.first);
            const auto named = nlpNamedAt.find(kv.first);
            if (!readable && gone != removedLastCopy.end() && named != nlpNamedAt.end() && named->second != kNoTime && named->second <= gone->second) {
                ++nNlpGrown;
                continue;
            }
            if (!readable && (!worst || kv.second.rank < worst->rank)) { worst = &kv.second; worstFp = kv.first; }
        }
        for (auto it = removedLastCopy.begin(); it != removedLastCopy.end();) {
            bool back = false;
            for (const PieceLocation &w : index.locations(it->first))
                if (nlpReadable(w, it->first)) { back = true; break; }
            it = back ? removedLastCopy.erase(it) : std::next(it);
        }
        for (const auto &kv : live) (kv.second.rank == 0 ? nNlpHeadPieces : kv.second.rank == 1 ? nNlpVersionPieces : nNlpHoldPieces) += 1;
        if (worst) failLost(*worst, worstFp, "");
        for (auto &dp : devs)
            for (const std::string &pk : unannouncedOf(*dp)) {
                ++nNlpUnann;
                if (!mem.objects.count(pk))
                    fail("no-lost-piece", "", "no-lost-piece: " + dp->name + " has uploaded the pack " + pk.substr(6, 12) + " and not announced it, and it is not in the bucket (an unpublished put's pieces)", 1u << dp->idx);
            }
    }

    // The packs of the bucket with their pieces (key order). A pack whose index cannot be read is left out.
    std::vector<std::pair<std::string, std::vector<PackEntry>>> packsWithPieces() {
        std::vector<std::pair<std::string, std::vector<PackEntry>>> out;
        for (const auto &kv : mem.objects) {
            if (kv.first.compare(0, 6, kPackPrefix) != 0) continue;
            auto idx = readPackIndex(mem, kv.first, cr());
            if (idx.ok()) out.push_back({kv.first, std::move(idx.value)});
        }
        return out;
    }
    // The three plants of the promise. Returns what was done ("" and plantWhy set when there is no target).
    std::string plantNoLostPiece(const std::string &what) {
        if (what == "no-lost-piece-plan") return plantPlanDelete();
        std::vector<Batch> batches;
        const std::map<Fingerprint, NlpWhy> live = nlpLiveSet(batches);
        std::set<Fingerprint> exempt;
        for (const auto &r : rotted) exempt.insert(r.second);
        for (const Fingerprint &f : lost) exempt.insert(f);
        const auto packs = packsWithPieces();
        std::map<Fingerprint, int> copies;
        for (const auto &p : packs)
            for (const PackEntry &e : p.second) ++copies[e.fp];
        const int want = what == "no-lost-piece-head" ? 0 : 1;  // (the jump plant takes an old version, like the version plant)
        for (const auto &p : packs) {
            bool hit = false, other = false;
            for (const PackEntry &e : p.second) {
                const auto l = live.find(e.fp);
                if (l == live.end()) continue;
                if (exempt.count(e.fp) || copies[e.fp] != 1) { other = other || l->second.rank != want; continue; }
                if (l->second.rank == want) hit = true;
                else other = true;
            }
            // For a version the pack must hold nothing stronger (a head), or the head would be the loss named.
            if (!hit || (want == 1 && other)) continue;
            plantFired = true;  // (the removal is judged, and fails, before this function returns)
            removePack(p.first);
            // (the judgement of the removal fails here; but a check made only at a settle would not see a loss that the clock then excuses)
            if (what == "no-lost-piece-jump") svcJump += int64_t(3) * 365 * 86400;
            return "the pack " + p.first.substr(6, 12) + ", the only copy of " + (want == 0 ? "a head's" : "an old version's") + " piece, removed from the bucket" + (what == "no-lost-piece-jump" ? ", and the service's clock jumped 3 years on" : "");
        }
        plantWhy = want == 0 ? "no pack holds the only copy of a head's piece" : "no pack holds only pieces that only a version in retention needs";
        return std::string();
    }
    // Plant (c): not a fault. On the quiet drive, the engine's cleaner of a computer with a right clock is taken through its steps with the service's
    // clock moved to the first moment at which it writes an intent, then over the wait, and what it removes is judged as every removal is. no-lost-piece
    // must still hold.
    std::string plantPlanDelete() {
        Dev *c = nullptr;
        for (auto &dp : devs)
            if (dp->idx != badClock && !c) c = dp.get();
        dateSkew = 0;
        dateEpisodeLeft = 0;
        const int64_t horizon = int64_t(oracleEffective() == kForeverDays ? 0 : oracleEffective()) * 86400 + int64_t(7) * 86400;
        std::vector<int64_t> tries = {0, 3600, 86400, 2 * 86400, 4 * 86400, 8 * 86400, 16 * 86400, 32 * 86400, 64 * 86400, 128 * 86400, 256 * 86400, 512 * 86400};
        std::set<int64_t> fromJournals;
        for (const auto &kv : mem.modified)
            if (kv.first.compare(0, 8, "journal/") == 0 && kv.second + horizon + 1 > svcNow()) fromJournals.insert(kv.second + horizon + 1 - svcNow());
        int taken = 0;
        for (int64_t dj : fromJournals) { if (++taken > 24) break; tries.push_back(dj); }
        std::sort(tries.begin(), tries.end());
        std::string last = "no moment gave an intent";
        const int64_t base = svcJump;
        using O = CleanerReport::Outcome;
        for (int64_t dj : tries) {
            svcJump = base + dj;
            makeCleaner(*c);   // (a program that starts again at each moment)
            const CleanerReport r1 = c->cleaner->run();
            if (r1.outcome != O::IntentWritten) {
                last = std::string("the cleaner did not write an intent (outcome ") + std::to_string(int(r1.outcome)) + (r1.isRefused ? std::string(", refused: ") + whyName(r1.refused.why) : std::string()) + ")";
                if (r1.isRefused && r1.refused.why != Why::OverTheCap && dj == 0) break;  // not a matter of time
                continue;
            }
            // The wait, on every clock at once; then the cleaner works through its intents (a long drive has several).
            svcJump = base + dj + kCleanWaitSeconds + 3600;
            size_t removed = 0, copied = 0;
            std::string how;
            for (int run = 0; run < 8; ++run) {
                const CleanerReport r2 = c->cleaner->run();
                removed += r2.removed;
                copied += r2.copied;
                how = std::string("outcome ") + std::to_string(int(r2.outcome));
                if (r2.outcome != O::Executed) break;
            }
            plantFired = true;
            return "the cleaner wrote " + std::to_string(r1.intentsWritten) + " intents after the service's clock moved " + std::to_string(dj / 86400) + " days on, and after the wait removed " + std::to_string(removed) + " packs (" + std::to_string(copied) + " copied to trash/; " + how + ")";
        }
        svcJump = base;
        plantWhy = last;
        return std::string();
    }
    std::string retentionSummary() const {
        std::ostringstream o;
        o << ", retention: " << nJumps << " jumps of the service's clock, " << nEpisodes << " clock episodes, " << nPolicySet << " settings written, " << nOfflineLong
          << " computers off past the wait, cleaner " << nCleanSteps << " steps (" << nCleanIntents << " intents written, " << nCleanPolicyWait << " waits for a young policy, " << nCleanNotSettled << " not settled, " << nCleanChanged << " last looks that saw a change, " << nCleanKilled << " kills; refused:";
        if (nCleanRefused.empty()) o << " never";
        for (const auto &kv : nCleanRefused) o << " " << kv.first << " " << kv.second;
        o << "), " << nCleanDeleted << " packs pretend-removed (" << nCleanCopied << " copied to trash/, " << nCleanVoid << " intents voided, " << nCleanSkipped << " skipped, " << nCleanPruned << " intents pruned, " << nInterleaved << " steps at a hook, " << nRestoreHolds << " restore holds), " << nSwept << " trash copies swept (" << nSweepRestored << " packs restored from trash/), no-lost-piece judged "
          << nNlpSettles << " settles and " << nRemovalJudged << " removals (" << nRemovalPieces << " pieces of removed packs, " << nNlpUnknown << " settles with a batch that cannot be read, " << nNlpGrown << " pieces needed only since a longer retention and taken earlier) (" << nNlpHeadPieces << " head pieces, " << nNlpVersionPieces << " version pieces, " << nNlpHoldPieces << " hold pieces, " << nNlpUnann << " unannounced packs)";
        return o.str();
    }

    // A hash of every object of the bucket: the same seed must leave the same bytes.
    uint64_t bucketHash() const {
        Scope prof("bucketHash");
        uint64_t h = 1469598103934665603ULL;
        auto eat = [&](uint8_t c) { h = (h ^ c) * 1099511628211ULL; };
        for (const auto &kv : mem.objects) {
            for (char c : kv.first) eat(uint8_t(c));
            for (uint8_t c : kv.second) eat(c);
        }
        return h;
    }

    // A hash of the final shared state: every object of the bucket (key and bytes, in key order), then each computer's
    // folder (relative paths in order, kind, and the bytes of each file or the target of each link). It reads only.
    uint64_t stateHash() const {
        uint64_t h = 1469598103934665603ULL;
        auto eat = [&](uint8_t c) { h = (h ^ c) * 1099511628211ULL; };
        auto eatNum = [&](uint64_t n) { for (int i = 0; i < 8; ++i) eat(uint8_t(n >> (8 * i))); };
        auto eatStr = [&](const std::string &t) { eatNum(t.size()); for (char c : t) eat(uint8_t(c)); };
        eatNum(mem.objects.size());
        for (const auto &kv : mem.objects) {
            eatStr(kv.first);
            eatNum(kv.second.size());
            for (uint8_t c : kv.second) eat(c);
        }
        eatNum(devs.size());
        for (const auto &d : devs) {
            std::map<std::string, fs::path> all;
            std::error_code ec;
            for (fs::recursive_directory_iterator it(d->root, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec))
                all[fs::relative(it->path(), d->root).generic_string()] = it->path();
            eatNum(all.size());
            for (const auto &kv : all) {
                eatStr(kv.first);
                std::error_code e2;
                if (fs::is_symlink(kv.second, e2)) {
                    eat('l');
                    eatStr(fs::read_symlink(kv.second, e2).generic_string());
                } else if (fs::is_directory(kv.second, e2)) {
                    eat('d');
                } else {
                    eat('f');
                    std::ifstream in(kv.second, std::ios::binary);
                    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                    eatStr(data);
                }
            }
        }
        return h;
    }

    void run(RunResult &res) {
        setup();
        if (opt.retention) retentionInit();
        // The system refuses to describe the paths a computer has listed, while its program runs.
        setFactsFault([this](const fs::path &p) {
            if (!inDevice || !current || current->refused.empty()) return false;
            std::error_code ec;
            const fs::path rel = fs::relative(p, current->root, ec);
            return !ec && current->refused.count(rel.generic_string()) != 0;
        });
        for (step = 0; step < opt.steps;) {
            doStep();
            if (opt.checkEvery && step % opt.checkEvery == 0 && step < opt.steps) check(false);
        }
        check(true);
        res.steps = step;
        // A run that tried the restore step many times and never got a restore verified on every computer checked nothing. A step that
        // found a current file needing a piece lost for good (a rot with no other copy, which lasts until the file is replaced) is
        // not counted: a seed whose first loss comes early leaves almost no step able to restore, and "none verified" is then right.
        const int able = nRestore - nRestoreLost;
        if (able >= 10 && nRestoreVerified == 0)
            fail("restore", "", std::to_string(nRestore) + " restore steps were tried (" + std::to_string(nRestoreLost) + " found a piece of a current file lost for good), " + std::to_string(nRestoreReached) + " reached the call, and none was verified on every computer");
    }
};

}  // namespace

// A check of the exemption's two conditions on small journals made here: it fires when the name appears only in unreadable batches and
// the version pointed to is one of them, and it does not fire when a readable record mentions the name, when the pointed version is
// readable, or when nothing is pointed to. Returns "" or what was wrong.
std::string selfTestHiddenExemption() {
    DeviceId a{}, b{};
    a[0] = 1;
    b[0] = 2;
    auto batch = [](const DeviceId &d, uint64_t seq, const std::string &path, Change::Kind kind) {
        Batch x;
        x.device = d;
        x.sequence = seq;
        Change c;
        c.kind = kind;
        c.path = path;
        x.changes.push_back(c);
        return x;
    };
    // journal a: 1 puts "x", 2 deletes "f" (flipped), 3 puts "g"; journal b: 1 puts "f" (readable), 2 puts "h"
    const std::vector<Batch> all = {batch(a, 1, "x", Change::Put), batch(a, 2, "f", Change::Delete), batch(a, 3, "g", Change::Put),
                                    batch(b, 1, "f", Change::Put), batch(b, 2, "h", Change::Put)};
    const std::set<std::string> flipped = {journalKey(a, 2)};
    const VersionId deletion{a, 2, 0}, laterInSameJournal{a, 3, 0}, readableVersion{b, 2, 0};
    std::string why;
    if (hiddenPastExempts(all, flipped, "f", DeviceId{}, 0, deletion)) why += "fired although a readable record (journal b, batch 1) mentions f; ";
    if (!hiddenPastExempts(all, flipped, "g", b, 2, deletion)) why += "did not fire for g, mentioned only in an unreadable batch, with the deletion unreadable; ";
    if (hiddenPastExempts(all, flipped, "h", DeviceId{}, 0, deletion)) why += "fired although a readable record mentions h; ";
    if (!hiddenPastExempts(all, flipped, "zz", DeviceId{}, 0, laterInSameJournal)) why += "did not fire for a version behind the first flipped batch; ";
    if (hiddenPastExempts(all, flipped, "zz", DeviceId{}, 0, readableVersion)) why += "fired although the version pointed to is readable; ";
    if (hiddenPastExempts(all, flipped, "zz", DeviceId{}, 0, VersionId{})) why += "fired with nothing pointed to; ";
    if (hiddenPastExempts(all, std::set<std::string>(), "zz", DeviceId{}, 0, deletion)) why += "fired with no batch flipped; ";
    // the batch the put is judged in does not count as a record that mentions the name
    if (!hiddenPastExempts([&] { auto v = all; v.push_back(batch(b, 3, "k", Change::Put)); return v; }(), flipped, "k", b, 3, deletion)) why += "counted the judged batch as a readable mention; ";
    // an own put's arrival in an unreadable batch is ignored (the earlier arrival, tick 4, stands); in a readable batch it counts; a pull's arrival always counts
    const OwnArrival inFlipped{a, 3, 4}, inReadable{b, 2, 4}, beforeFlip{a, 1, 4}, noEarlier{a, 2, 0};  // journal a is flipped from batch 2; journal b is not flipped
    if (effectiveArrival(flipped, all, &inFlipped, 9) != 4) why += "counted an own put in an unreadable batch as an arrival; ";
    if (effectiveArrival(flipped, all, &inReadable, 9) != 9) why += "ignored an own put in a readable batch; ";
    if (effectiveArrival(flipped, all, nullptr, 9) != 9) why += "ignored a pull's arrival although journals are damaged; ";
    if (effectiveArrival(flipped, all, &beforeFlip, 9) != 9) why += "ignored an own put in the readable part of a damaged journal; ";
    if (effectiveArrival(flipped, all, &noEarlier, 9) != 0) why += "did not fall back to no earlier arrival; ";
    // the third exemption (a put whose name has no readable record): a readable newer record of the name keeps the old judgment
    if (unreadableHistoryExempt(all, flipped, "f", DeviceId{}, 0)) why += "stranded exemption fired although a readable record (journal b, batch 1) mentions f, as a newer version would; ";
    if (unreadableHistoryExempt(all, flipped, "h", DeviceId{}, 0)) why += "stranded exemption fired although a readable record mentions h; ";
    if (!unreadableHistoryExempt(all, flipped, "g", b, 2)) why += "stranded exemption did not fire for g, mentioned only in an unreadable batch; ";
    if (unreadableHistoryExempt(all, flipped, "zz", DeviceId{}, 0)) why += "stranded exemption fired for a name no batch mentions; ";
    if (unreadableHistoryExempt(all, std::set<std::string>(), "g", DeviceId{}, 0)) why += "stranded exemption fired with no batch flipped; ";
    if (unreadableHistoryExempt(all, flipped, "k", b, 3)) why += "stranded exemption counted the judged batch as an unreadable mention; ";
    return why;
}

RunResult run(const Options &options) {
    RunResult res;
    gBaseNoExec = !hasExecutableFlag();
    if (!rotAllLostSelfCheck()) {
        res.ok = false;
        res.report = "FAILED seed=" + std::to_string(options.seed) + " step=0 check=self\n  the rule for which damaged pieces block a restore check does not tell a repairable piece from a lost one";
        return res;
    }
    if (const char *bad = holdsLeftOutSelfCheck()) {
        res.ok = false;
        res.report = "FAILED seed=" + std::to_string(options.seed) + " step=0 check=self\n  the rule for a folder of left-out files on a computer's disk is wrong: " + bad;
        return res;
    }
    if (const char *bad = scanModeSelfCheck()) {
        res.ok = false;
        res.report = "FAILED seed=" + std::to_string(options.seed) + " step=0 check=self\n  the scan of a computer's folder is wrong: " + bad;
        return res;
    }
    if (const char *bad = onlyLeftBelowSelfCheck()) {
        res.ok = false;
        res.report = "FAILED seed=" + std::to_string(options.seed) + " step=0 check=self\n  the rule for a drive folder that a computer need not make is wrong: " + bad;
        return res;
    }
    if (const char *bad = vanishSelfCheck()) {
        res.ok = false;
        res.report = "FAILED seed=" + std::to_string(options.seed) + " step=0 check=self\n  the rule for why a shown file may vanish is wrong: " + bad;
        return res;
    }
    const bool durable = durableCalls();
    setDurableCalls(options.durable);
    gSimDropsStamp = options.noStamp;
    Options o = options;
    o.devices = std::max(2, std::min(5, o.devices));
    if (o.plant.compare(0, 13, "no-lost-piece") == 0) o.retention = true;  // their target is a drive that has a retention
    for (const char *n : {"no-lost-piece-hold", "no-lost-piece-holdorder", "no-lost-piece-settle", "no-lost-piece-policy", "no-lost-piece-copy", "no-lost-piece-sweep"})
        if (o.plant == n) o.pretendDelete = o.noWriterStub = true;  // these turn off one rule of the engine's cleaner, which runs only then (with the writer's own half, not a stand-in)
    // F2 3: half of the seeds of a run that deletes are free of the faults that leave a damaged batch, a gap, or a damaged roster entry in the bucket
    // for good (plan() refuses the whole drive for those and nothing is ever removed); the others keep every fault.
    if (o.retention && o.pretendDelete && o.seed % 2 == 0)
        for (const char *n : {"junk", "moved", "plain-plant", "flip", "roster"}) o.off.insert(n);
    if (o.plant.compare(0, 8, "settings") == 0 || (o.plant.size() > 7 && o.plant.compare(o.plant.size() - 7, 7, "-online") == 0) || o.plant == "state-online-list" || o.plant == "off-means-off" || o.plant == "off-fetch" || o.plant == "records-lost" || o.plant == "records-lost-back" || o.plant == "hydrate-all" || o.plant == "hydrate-all-missing" || o.plant == "rename-followed" || o.plant == "rename-no-false-pair" || o.plant == "own-rename-keeps" || o.plant == "move-online")
        o.folderChoice = true;  // its target is a computer that has chosen folders
    randombytes_set_implementation(&gDetImpl);
    gDet.state = o.seed * 0x2545F4914F6CDD1DULL + 777;
    gDet.active = true;
    Sim sim(o);
    struct ExecViewScope {  // (the view names the simulation, which ends with this function)
        ~ExecViewScope() { gExecView = nullptr; }
    } execViewScope;
    if (o.stateLoss)
        gExecView = [&sim](const fs::path &root) -> std::function<bool(const std::string &, bool)> {
            bool noExec = false;
            for (const auto &dp : sim.devs) noExec = noExec || (dp->root == root && dp->noExec);
            if (!noExec) return nullptr;
            DriveState ds;
            sim.readAll(ds);
            const State st = ds.state();
            return [st](const std::string &rel, bool real) {
                auto f = st.files.find(rel);
                return f == st.files.end() ? real : f->second.executable;
            };
        };
    try {
        sim.run(res);
    } catch (const Fail &f) {
        res.ok = false;
        res.steps = sim.step;
        std::ostringstream out;
        out << "FAILED seed=" << o.seed << " devices=" << o.devices << " step=" << sim.step << " check=" << f.check;
        if (!f.path.empty()) out << " path=" << f.path;
        out << "\n  " << f.detail;
        if (f.check == "no-lost-piece") {   // the plants that turn off one rule of the engine's cleaner say which one
            static const std::pair<const char *, const char *> rules[] = {
                {"no-lost-piece-hold", "the cleaner did not list the holds again after its gather (last look and before each removal)"},
                {"no-lost-piece-holdorder", "the cleaner read the holds after the journals and dropped a held version the journals did not show"},
                {"no-lost-piece-settle", "the cleaner did not settle its own computer's writer state before it wrote an intent"},
                {"no-lost-piece-policy", "the cleaner did not wait 24 hours after a new policy"},
                {"no-lost-piece-copy", "the cleaner removed a pack without a copy in trash/"},
                {"no-lost-piece-sweep", "the sweep did not restore a pack that holds a live piece with no readable copy in packs/"}};
            for (const auto &rl : rules)
                if (o.plant == rl.first) out << "\n  plant " << o.plant << ": the rule turned off: " << rl.second;
        }
        out << "\n  last 40 steps";
        std::vector<const Sim::Line *> show;
        for (auto it = sim.lines.rbegin(); it != sim.lines.rend() && show.size() < 40; ++it)
            if (it->devices & f.devices) show.push_back(&*it);
        for (auto it = show.rbegin(); it != show.rend(); ++it) out << "\n    " << (*it)->step << " " << (*it)->text;
        res.report = out.str();
    } catch (const std::exception &e) {
        res.ok = false;
        res.steps = sim.step;
        res.report = "FAILED seed=" + std::to_string(o.seed) + " step=" + std::to_string(sim.step) + " check=exception\n  " + e.what();
    }
    std::ostringstream sum;
    sum << "seed " << o.seed << (res.ok ? " ok" : " FAILED") << ": " << (sim.encrypted ? "encrypted, " : "plain, ") << res.steps << " steps, " << o.devices << " devices, "
        << sim.nChecks << " checks, " << sim.published.size() << " versions published, " << sim.nWaits << " waits, " << sim.nKeeps
        << " keeps, " << sim.nLedgerChecked << " unpublished versions watched (" << sim.nLedgerGone << " replaced after being saved), max " << sim.maxCopies << " conflict copies, faults fired: " << sim.nConnFired << "/" << sim.nConn
        << " connection, " << sim.nPowerFired << "/" << sim.nPower << " power, " << sim.nSkipped << " skipped publishes, faults of the review: " << sim.nUnknown << " unknown, " << sim.nListing
        << " listing, " << sim.nQuiet << " quiet-edit, " << sim.nRot << " rot (" << sim.lost.size() << " lost), " << sim.nJunk << " junk, " << sim.nMoved << " moved, " << sim.nPlain
        << " plain-plant, " << sim.nFlipJournal << "+" << sim.nFlipPack << " flip (journal+pack index), " << sim.nCacheRot << " cache-rot, " << sim.nCkptRot << " checkpoint-rot, " << sim.nRoster << " roster, " << sim.nLeaveOut << " leave-out changes (R3b=" << sim.nR3b << " R3c=" << sim.nR3c << " R3d=" << sim.nR3d << " R3e=" << sim.nR3e << "; " << sim.nLeaveOutRefused << " restores refused), " << sim.nRestore << " restore steps (" << sim.nRestoreLost << " blocked by a piece lost for good, " << sim.nRestoreReached << " reached the call, " << sim.nRestoreStopped << " stopped by a kill, a lost connection, or a cancel (" << sim.nRestoreKilled << " kills), " << sim.nRestoreFinished << " finished, " << sim.nRestoreVerified << " verified on every computer" << (sim.nRestoreShadow ? " (" + std::to_string(sim.nRestoreShadow) + " with a shadow copy name that left the drive)" : std::string()) << ", " << sim.nRestoreAside << " set aside for a lost piece (+" << sim.nRestoreAsideFiles << " files of a day); " << sim.nNewerMoved << " newer files moved, " << sim.nNewerKept << " kept, " << sim.nNewerChecked << " absences checked), " << sim.nJoinFromCkpt << " joins from a checkpoint of " << (3 * sim.nRejoin) << " (" << sim.nJoinCkptRejected << " checkpoints refused, " << sim.nCkptSeen << " seen), " << sim.nSecrecy
        << " secrecy checks, vanishes explained r1..r7 " << sim.nVanish[1] << "/" << sim.nVanish[2] << "/" << sim.nVanish[3] << "/" << sim.nVanish[4] << "/" << sim.nVanish[5] << "/" << sim.nVanish[6] << "/" << sim.nVanish[7] << ", " << sim.nPoll << " polls (" << sim.nPollNew << " found news, " << sim.nRosterOwed << " roster checks), hash " << std::hex << (sim.traceHash & 0xffffffffULL) << ", bucket " << (sim.bucketHash() & 0xffffffffULL);
    if (o.folderChoice)  // (a run with the option off prints exactly what it always did)
        sum << std::dec << ", settings: " << sim.nPolicy << " policy steps (" << sim.nPolicyKilled << " stopped by a power cut, " << sim.nPolicyRefused << " refused with the option off), "
            << sim.nPolicyRot << " policy files damaged, " << sim.nFeatureOff << " restarts with the option turned over, online-only: " << sim.nSetFolderOff
            << " folders turned off, " << sim.nOnlineChecked << " online-only files checked (at most " << sim.nOnlinePeak << " on one computer), " << sim.nOffArrivalsSeen
            << " arrivals in off folders judged, " << sim.nRestoreOnlineHeld << " restore steps held (S7d), " << sim.nRestoreOnlineRemoved << " online-only newer files taken out by a day restore, index reconcile: " << sim.nFree << " frees ("
            << sim.nFreeCut << " cut short), " << sim.nLoseLast << " last batches lost, " << sim.nPrefeature << " state folders put back to before the feature, "
            << sim.nDeleteIndex << " index files removed, " << sim.nLoseState << " state folders lost, " << sim.nLoseSnapshot << " snapshots lost, "
            << sim.nFreedChecked << " freed files checked, unsure rule: " << sim.nRetire << " retires (" << sim.nBlockFolder << " with a denied folder, "
            << sim.nUnsureDelete << " deletes while it stood, " << sim.nUnsureEnded << " ended)";
    if (o.retention) sum << sim.retentionSummary();
    if (o.stateLoss) sum << std::dec << ", state-loss: " << sim.nStateLoss << " steps, notices answered " << sim.nNoticeDelete << " delete here / " << sim.nNoticeKeep << " keep (" << sim.nNoticeFiles << " files)";
    res.summary = sum.str();
    res.exemptPuts = sim.nExemptPuts;
    res.exemptHiddenPuts = sim.nExemptHidden;
    res.exemptUnreadableOwnPuts = sim.nExemptUnreadableOwn;
    if (o.printHash) {
        res.holds = "holds " + std::to_string(sim.nHolds) + " held-publishes " + std::to_string(sim.nHeldPublishes) + " delete-all-clicks " + std::to_string(sim.nClicks);
        char buf[32];
        std::snprintf(buf, sizeof buf, "%016llx", (unsigned long long)sim.stateHash());
        res.stateHash = buf;
    }
    if (!o.plant.empty()) {
        if (sim.plantFired) res.plantNote = "applied";
        else if (!res.ok) res.plantNote = "not reached (the run failed in another check first)";
        else res.plantNote = "no target (" + (sim.plantWhy.empty() ? std::string(o.plant == "hydrate-all" || o.plant == "hydrate-all-missing" ? "no hydrate step reached its comparison" : o.plant == "restore" || o.plant == "restore-shadow" ? "no restore step reached its comparison" : "the final check was not reached") : sim.plantWhy) + ")";
    }
    res.names = sim.leaves;
    res.names.insert(res.names.end(), sim.folderNames.begin(), sim.folderNames.end());
    setFactsFault(nullptr);
    gDet.active = false;
    gCrypto = nullptr;
    setDurableCalls(durable);
    gSimDropsStamp = false;
    return res;
}

}  // namespace jdsim
