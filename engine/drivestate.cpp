#include "drivestate.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace jd {

// The order every computer agrees on. A version's clock is its batch's clock;
// ties go to the device id, then to where it was written. A base always sorts
// before the version that names it (the writer saw it first), which is also
// how a crafted loop of bases is refused.
struct DriveState::Key {
    uint64_t lamport;
    DeviceId device;
    uint64_t sequence;
    uint32_t index;
    bool operator<(const Key &o) const {
        if (lamport != o.lamport) return lamport < o.lamport;
        if (device != o.device) return device < o.device;
        if (sequence != o.sequence) return sequence < o.sequence;
        return index < o.index;
    }
};

namespace {

bool sameRecipe(const Recipe &a, const Recipe &b) {
    if (a.size != b.size || a.pieces.size() != b.pieces.size()) return false;
    for (size_t i = 0; i < a.pieces.size(); ++i)
        if (a.pieces[i].length != b.pieces[i].length || a.pieces[i].fp != b.pieces[i].fp) return false;
    return true;
}

// A hash of what a file holds (size and pieces), so versions with the same
// content can be found without comparing every pair. Equal content gives an
// equal hash; the callers still compare, so a collision costs only time.
uint64_t contentHash(const Recipe &r) {
    uint64_t h = 1469598103934665603ULL ^ r.size;
    auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ULL; h ^= h >> 29; };
    for (const RecipePiece &p : r.pieces) {
        uint64_t w;
        for (size_t i = 0; i < 32; i += 8) {
            std::memcpy(&w, p.fp.data() + i, 8);
            mix(w);
        }
        mix(p.length);
    }
    return h;
}

// Days since 1970-01-01 to a civil date (proleptic Gregorian, UTC).
void civilFromDays(int64_t z, int64_t &y, unsigned &m, unsigned &d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = unsigned(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = int64_t(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) ++y;
}

// The UTC date of a time, "YYYY-MM-DD". A year outside 0001 to 9999 has no
// four-digit form, so it prints as the nearest limit, 0001-01-01 or 9999-12-31.
std::string dateOf(int64_t timeMs) {
    int64_t days = timeMs / 86400000;
    if (timeMs % 86400000 < 0) --days;  // floor, for times before 1970
    int64_t y;
    unsigned m, d;
    civilFromDays(days, y, m, d);
    if (y < 1) return "0001-01-01";
    if (y > 9999) return "9999-12-31";
    char buf[40];
    std::snprintf(buf, sizeof buf, "%04lld-%02u-%02u", static_cast<long long>(y), m, d);
    return buf;
}

// A device name goes into a file name, so characters that no file system
// accepts in one become underscores.
std::string safeName(const std::string &name) {
    std::string s = name;
    for (char &c : s)
        if (std::strchr("/\\:*?\"<>|", c)) c = '_';
    return s;
}

// A device name in a conflict name is cut to this many bytes.
constexpr size_t kMaxDeviceNameInCopy = 64;

// A device name goes into a file name, so characters that no file system
// accepts in one become underscores, and a long one is cut (at a character
// boundary) so that it leaves room for the file's own name.
std::string nameForCopy(const std::string &name) {
    std::string s = safeName(name);
    if (s.size() > kMaxDeviceNameInCopy) {
        size_t cut = kMaxDeviceNameInCopy;
        while (cut > 0 && (uint8_t(s[cut]) & 0xC0) == 0x80) --cut;
        s.resize(cut);
    }
    return s;
}

// "dir/name.ext" -> "dir/name" and ".ext". A dot that starts the name, or
// ends it, does not begin an extension.
void splitExtension(const std::string &path, std::string &stem, std::string &ext) {
    size_t slash = path.rfind('/');
    size_t nameStart = slash == std::string::npos ? 0 : slash + 1;
    size_t dot = path.rfind('.');
    if (dot == std::string::npos || dot <= nameStart || dot + 1 == path.size()) {
        stem = path;
        ext.clear();
    } else {
        stem = path.substr(0, dot);
        ext = path.substr(dot);
    }
}

// The conflict name for `path` as written by the batch `b`:
//   <directories>/<stem> (changed on <device>, <date>)[ <number>]<extension>
// `number` is 1 for no number. A name that would pass 255 bytes in its last
// part or 4,096 in all loses the end of the stem (never part of a character)
// until it fits. False if it cannot fit even with an empty stem.
bool conflictName(const std::string &path, const Batch &b, int number, std::string &out) {
    std::string stem, ext;
    splitExtension(path, stem, ext);
    const size_t slash = path.rfind('/');
    const size_t dirBytes = slash == std::string::npos ? 0 : slash + 1;
    std::string tail = " (changed on " + nameForCopy(b.deviceName) + ", " + dateOf(b.timeMs) + ")";
    if (number > 1) tail += " " + std::to_string(number);
    tail += ext;
    if (tail.size() > kMaxPartBytes || dirBytes + tail.size() > kMaxPathBytes) return false;
    const size_t room = std::min(kMaxPartBytes, kMaxPathBytes - dirBytes) - tail.size();
    const size_t stemStart = dirBytes;
    std::string whole = stem.substr(stemStart);
    if (whole.size() > room) {
        size_t cut = room;
        while (cut > 0 && (uint8_t(whole[cut]) & 0xC0) == 0x80) --cut;
        whole.resize(cut);
    }
    out = path.substr(0, dirBytes) + whole + tail;
    return true;
}

}  // namespace

bool conflictNameFor(const std::string &path, const std::string &deviceName, int64_t timeMs, int number, std::string &out) {
    Batch b;
    b.deviceName = deviceName;
    b.timeMs = timeMs;
    return conflictName(path, b, number, out);
}

bool FileEntry::operator==(const FileEntry &o) const {
    return path == o.path && version == o.version && size == o.size && mtimeMs == o.mtimeMs &&
           executable == o.executable && conflictCopy == o.conflictCopy && conflictOf == o.conflictOf &&
           sameRecipe(recipe(), o.recipe());
}

size_t DriveState::IdHash::operator()(const VersionId &v) const {
    uint64_t h = 1469598103934665603ULL;
    for (uint8_t b : v.device) h = (h ^ b) * 1099511628211ULL;
    h = (h ^ v.sequence) * 1099511628211ULL;
    h = (h ^ v.index) * 1099511628211ULL;
    return size_t(h);
}

VersionId DriveState::idOf(uint32_t v) const {
    const Batch &b = batchOf(v);
    VersionId id;
    id.device = b.device;
    id.sequence = b.sequence;
    id.index = vers_[v].index;
    return id;
}

DriveState::Key DriveState::keyOf(uint32_t v) const {
    const Batch &b = batchOf(v);
    return Key{b.lamport, b.device, b.sequence, vers_[v].index};
}

bool DriveState::addBatch(Batch batch) { return addShared(std::make_shared<const Batch>(std::move(batch))); }

bool DriveState::addShared(const std::shared_ptr<const Batch> &b) {
    if (!applied_.insert({b->device, b->sequence}).second) return false;
    const uint32_t batchIdx = uint32_t(batches_.size());
    batches_.push_back(b);
    maxLamport_ = std::max(maxLamport_, b->lamport);
    const size_t before = bytes_;
    bytes_ += sizeof(Batch) + b->deviceName.capacity() + b->changes.capacity() * sizeof(Change) +
              b->freed.capacity() * sizeof(FreeRecord);
    for (const FreeRecord &f : b->freed) bytes_ += f.path.capacity();
    batchBytes_ += bytes_ - before;
    const uint32_t first = uint32_t(vers_.size());
    for (uint32_t i = 0; i < b->changes.size(); ++i) {
        const Change &c = b->changes[i];
        const size_t own = c.path.capacity() + c.recipe.pieces.capacity() * sizeof(RecipePiece) + c.replaces.capacity() * sizeof(VersionId);
        bytes_ += own;
        batchBytes_ += own;
        auto it = pathIndex_.find(c.path);
        if (it == pathIndex_.end()) {
            it = pathIndex_.emplace(c.path, uint32_t(paths_.size())).first;
            paths_.emplace_back();
            paths_.back().path = c.path;
            bytes_ += sizeof(PathRec) + 2 * c.path.capacity() + 64;
        }
        PathRec &p = paths_[it->second];
        p.versions.push_back(uint32_t(vers_.size()));
        p.dirty = true;
        bytes_ += sizeof(Ver) + 4 + 80;  // the version, its slot in the path, and its map entry
        vers_.push_back(Ver{batchIdx, i, it->second, false});
        byId_.emplace(idOf(uint32_t(vers_.size() - 1)), uint32_t(vers_.size() - 1));
    }
    // A reference from `owner` to `target` (its base, or one of its replaces) counts when the target has been read, sorts
    // before the owner and, for a replace, is at the owner's path. When it starts to count the target is superseded and
    // both paths are worked out again: the owner's path may hold a rule that asked about this base (a stale copy).
    auto counts = [&](uint32_t target, uint32_t owner, bool replace) {
        return keyOf(target) < keyOf(owner) && (!replace || vers_[target].path == vers_[owner].path);
    };
    auto supersede = [&](uint32_t target, uint32_t owner) {
        vers_[target].superseded = true;
        paths_[vers_[target].path].dirty = true;
        paths_[vers_[owner].path].dirty = true;
    };
    // Links are made after every version of the batch exists, so a base (or a replaced version) inside this same batch,
    // or one that arrived earlier or later, all work.
    for (uint32_t v = first; v < vers_.size(); ++v) {
        // someone was waiting for this version
        auto w = waiting_.find(idOf(v));
        if (w != waiting_.end()) {
            for (const Waiter &waiter : w->second)
                if (counts(v, waiter.ver, waiter.replace)) supersede(v, waiter.ver);
            waiting_.erase(w);
        }
        const Change &c = changeOf(v);
        if (c.kind == Change::Folder) continue;
        if (!c.base.none()) {
            auto it = byId_.find(c.base);
            if (it == byId_.end()) {
                waiting_[c.base].push_back({v, false});
                bytes_ += 100;
            } else if (counts(it->second, v, false)) {
                supersede(it->second, v);
            }
        }
        for (const VersionId &id : c.replaces) {
            auto it = byId_.find(id);
            if (it == byId_.end()) {
                waiting_[id].push_back({v, true});
                bytes_ += 100;
            } else if (counts(it->second, v, true)) {
                supersede(it->second, v);
            }
        }
    }
    return true;
}

// The version `v` names as its base, if that base counts (it has been read and sorts before `v`), else -1.
int64_t DriveState::countedBase(uint32_t v) const {
    const Change &c = changeOf(v);
    if (c.kind == Change::Folder || c.base.none()) return -1;
    auto it = byId_.find(c.base);
    return it != byId_.end() && keyOf(it->second) < keyOf(v) ? int64_t(it->second) : -1;
}

// True if some superseded put at this path is the same edit as `v`: the same
// content and the same base (no base on both counts as the same). That is one
// edit made twice, and the path has moved on from it. A version with the same
// base cannot be an ancestor of `v`, so no ancestors are looked at, and the
// answer depends on the set of batches and on nothing else.
bool DriveState::repeatsSuperseded(const ContentIndex &superseded, uint32_t v) const {
    const Change &cv = changeOf(v);
    auto bucket = superseded.find(contentHash(cv.recipe));
    if (bucket == superseded.end()) return false;
    for (uint32_t u : bucket->second)
        if (u != v && changeOf(u).base == cv.base && sameRecipe(changeOf(u).recipe, cv.recipe)) return true;
    return false;
}

// True if `v` has no counted base and some superseded put at this path has its content: a stale copy of that
// version, found again by a computer that knew nothing of the path's past. (Not asked while the path has any
// delete, superseded or not: a restore or a re-creation of a deleted file looks the same.)
bool DriveState::isStaleCopy(const ContentIndex &superseded, uint32_t v) const {
    if (countedBase(v) >= 0) return false;
    const Recipe &r = changeOf(v).recipe;
    auto bucket = superseded.find(contentHash(r));
    if (bucket == superseded.end()) return false;
    for (uint32_t u : bucket->second)
        if (sameRecipe(changeOf(u).recipe, r)) return true;
    return false;
}

// Works out one path: its heads, which of them keeps the name, which become
// conflict copies, and whether an explicit folder record is there.
void DriveState::resolve(PathRec &p) const {
    p.main = -1;
    p.copies.clear();
    p.folderRecord = false;
    std::vector<uint32_t> puts;
    bool haveEvent = false;
    Key latestEvent{};
    bool latestIsFolder = false;
    for (uint32_t v : p.versions) {
        const Change &c = changeOf(v);
        if (c.kind != Change::Put) {
            // The folder record follows the latest folder change or delete.
            Key k = keyOf(v);
            if (!haveEvent || latestEvent < k) {
                haveEvent = true;
                latestEvent = k;
                latestIsFolder = c.kind == Change::Folder;
            }
        }
        if (c.kind == Change::Put && !vers_[v].superseded) puts.push_back(v);
    }
    p.folderRecord = haveEvent && latestIsFolder;
    // Delete heads never matter: a delete does not beat a put, and with no
    // put head the path is gone anyway.
    if (puts.empty()) return;
    // A head that only repeats content this path already had and moved on from tells the user nothing as a conflict
    // copy, so it counts as superseded: the same edit made twice, or (when no delete is at the path) a copy with no
    // base of a version the path moved on from. Never when that would drop every head (the file would be lost,
    // and a delete does not beat an edit).
    ContentIndex superseded;
    bool anyDelete = false;  // a path that has ever had a delete keeps the stale-copy rule off, whether or not it is superseded
    for (uint32_t u : p.versions) {
        const Change &cu = changeOf(u);
        if (vers_[u].superseded && cu.kind == Change::Put) superseded[contentHash(cu.recipe)].push_back(u);
        if (cu.kind == Change::Delete) anyDelete = true;
    }
    std::vector<uint32_t> live;
    for (uint32_t v : puts)
        if (!repeatsSuperseded(superseded, v) && !(!anyDelete && isStaleCopy(superseded, v))) live.push_back(v);
    if (!live.empty()) puts.swap(live);
    std::sort(puts.begin(), puts.end(), [&](uint32_t a, uint32_t b) { return keyOf(a) < keyOf(b); });
    // Of the heads with the same content only the earliest stays.
    std::vector<uint32_t> distinct;
    std::unordered_map<uint64_t, std::vector<uint32_t>> kept;
    for (uint32_t v : puts) {
        std::vector<uint32_t> &same = kept[contentHash(changeOf(v).recipe)];
        bool twin = false;
        for (uint32_t k : same) twin = twin || sameRecipe(changeOf(k).recipe, changeOf(v).recipe);
        if (twin) continue;
        same.push_back(v);
        distinct.push_back(v);
    }
    p.main = distinct[0];
    p.copies.assign(distinct.begin() + 1, distinct.end());
}

State DriveState::state() {
    for (PathRec &p : paths_)
        if (p.dirty) {
            resolve(p);
            p.dirty = false;
        }
    return assemble();
}

State DriveState::assemble() const {
    State s;
    auto entry = [&](uint32_t v, const std::string &path) {
        const Change &c = changeOf(v);
        FileEntry e;
        e.path = path;
        e.version = idOf(v);
        e.size = c.recipe.size;
        e.mtimeMs = c.mtimeMs;
        e.executable = c.executable;
        e.batch = batches_[vers_[v].batch];
        e.changeIndex = vers_[v].index;
        return e;
    };
    struct Copy {
        Key key;
        uint32_t ver;
    };
    std::vector<Copy> copies;
    for (const PathRec &p : paths_) {
        if (p.main >= 0) s.files.emplace(p.path, entry(uint32_t(p.main), p.path));
        for (uint32_t v : p.copies) copies.push_back({keyOf(v), v});
    }
    // Copies are named in the order of their keys, so a name that two want
    // goes to the same one everywhere.
    std::sort(copies.begin(), copies.end(), [](const Copy &a, const Copy &b) { return a.key < b.key; });
    // Names only get taken, never freed, while the copies are named, so the
    // numbers tried for one name need not be tried again for the next copy of it.
    std::unordered_map<std::string, int> nextNumber;
    for (const Copy &c : copies) {
        const std::string &orig = paths_[vers_[c.ver].path].path;
        std::string candidate;
        bool named = conflictName(orig, batchOf(c.ver), 1, candidate);
        if (named && s.files.count(candidate)) {
            int &n = nextNumber.try_emplace(candidate, 2).first->second;
            for (; named; ++n) {
                named = conflictName(orig, batchOf(c.ver), n, candidate);
                if (!named || !s.files.count(candidate)) break;
            }
            if (named) ++n;
        }
        if (!named) {
            ++s.copiesNotNamed;
            continue;
        }
        FileEntry e = entry(c.ver, candidate);
        e.conflictCopy = true;
        e.conflictOf = orig;
        s.files.emplace(candidate, std::move(e));
    }
    // A name cannot be a file and a folder. A file (or copy) with another
    // entry under its name loses the name to the folder and moves aside as a
    // copy. Only entries count, not folder records, so every computer agrees.
    // The moved ones are named in the order of their versions, after
    // everything else; a name is taken if it is a file or has entries under it.
    struct Shadow {
        Key key;
        uint32_t ver;
        std::string path;  // where it is in the state now
    };
    std::vector<Shadow> shadowed;
    for (const auto &kv : s.files) {
        std::string dir = kv.first;
        for (size_t slash = dir.rfind('/'); slash != std::string::npos; slash = dir.rfind('/')) {
            dir.resize(slash);
            auto it = s.files.find(dir);
            if (it != s.files.end()) {
                const uint32_t v = byId_.at(it->second.version);
                shadowed.push_back({keyOf(v), v, dir});
            }
        }
    }
    if (!shadowed.empty()) {
        std::sort(shadowed.begin(), shadowed.end(), [](const Shadow &a, const Shadow &b) { return a.key < b.key; });
        shadowed.erase(std::unique(shadowed.begin(), shadowed.end(), [](const Shadow &a, const Shadow &b) { return a.ver == b.ver; }), shadowed.end());
        std::vector<FileEntry> moved;
        for (const Shadow &c : shadowed) {
            auto it = s.files.find(c.path);
            moved.push_back(std::move(it->second));
            s.files.erase(it);
        }
        auto taken = [&](const std::string &name) {
            if (s.files.count(name)) return true;
            auto it = s.files.lower_bound(name + "/");
            return it != s.files.end() && it->first.compare(0, name.size() + 1, name + "/") == 0;
        };
        std::unordered_map<std::string, int> nextMoved;
        for (FileEntry &e : moved) {
            const std::string at = e.path;
            std::string candidate;
            bool named = conflictName(at, *e.batch, 1, candidate);
            if (named && taken(candidate)) {
                int &n = nextMoved.try_emplace(candidate, 2).first->second;
                for (; named; ++n) {
                    named = conflictName(at, *e.batch, n, candidate);
                    if (!named || !taken(candidate)) break;
                }
                if (named) ++n;
            }
            if (!named) {
                ++s.copiesNotNamed;
                continue;
            }
            if (!e.conflictCopy) e.conflictOf = at;
            e.conflictCopy = true;
            e.path = candidate;
            s.files.emplace(candidate, std::move(e));
        }
    }
    for (const auto &kv : s.files) {
        std::string dir = kv.first;
        for (size_t slash = dir.rfind('/'); slash != std::string::npos; slash = dir.rfind('/')) {
            dir.resize(slash);
            if (!s.folders.insert(dir).second) break;  // it and its parents are in already
        }
    }
    // An explicit folder record makes its parents exist too.
    for (const PathRec &p : paths_) {
        if (!p.folderRecord) continue;
        // A record is ignored while a file holds its name or one above it.
        bool blocked = s.files.count(p.path) != 0;
        for (size_t at = p.path.find('/'); !blocked && at != std::string::npos; at = p.path.find('/', at + 1))
            blocked = s.files.count(p.path.substr(0, at)) != 0;
        if (blocked) continue;
        std::string dir = p.path;
        for (;;) {
            if (!s.folders.insert(dir).second) break;
            size_t slash = dir.rfind('/');
            if (slash == std::string::npos) break;
            dir.resize(slash);
        }
    }
    return s;
}

State DriveState::stateAsOf(int64_t timeMs, AsOfCost *cost) const {
    DriveState t;
    for (const auto &b : batches_)
        if (b->timeMs <= timeMs) t.addShared(b);
    State s = t.state();
    if (cost) {
        cost->versions = t.vers_.size();
        cost->paths = t.paths_.size();
        cost->bookkeepingBytes = t.bytes_ - t.batchBytes_;
        cost->resultFiles = s.files.size();
    }
    return s;
}

bool DriveState::pathOf(const VersionId &v, std::string &path) const {
    auto it = byId_.find(v);
    if (it == byId_.end()) return false;
    path = paths_[vers_[it->second].path].path;
    return true;
}

std::vector<HistoryEntry> DriveState::history(const std::string &path) const {
    std::vector<HistoryEntry> out;
    auto it = pathIndex_.find(path);
    if (it == pathIndex_.end()) return out;
    std::vector<uint32_t> vs = paths_[it->second].versions;
    std::sort(vs.begin(), vs.end(), [&](uint32_t a, uint32_t b) { return keyOf(a) < keyOf(b); });
    for (uint32_t v : vs) {
        const Change &c = changeOf(v);
        HistoryEntry h;
        h.version = idOf(v);
        h.kind = c.kind;
        h.lamport = batchOf(v).lamport;
        h.timeMs = batchOf(v).timeMs;
        h.deviceName = batchOf(v).deviceName;
        h.recipe = c.recipe;
        h.mtimeMs = c.mtimeMs;
        h.executable = c.executable;
        out.push_back(std::move(h));
    }
    return out;
}

size_t DriveState::liveHeads(const std::string &path) const {
    auto it = pathIndex_.find(path);
    size_t n = 0;
    if (it != pathIndex_.end())
        for (uint32_t v : paths_[it->second].versions) n += changeOf(v).kind == Change::Put && !vers_[v].superseded;
    return n;
}

std::vector<VersionRef> DriveState::versionRefs(const std::string &path) const {
    std::vector<VersionRef> out;
    auto it = pathIndex_.find(path);
    if (it == pathIndex_.end()) return out;
    std::vector<uint32_t> vs = paths_[it->second].versions;
    std::sort(vs.begin(), vs.end(), [&](uint32_t a, uint32_t b) { return keyOf(a) < keyOf(b); });
    for (uint32_t v : vs) {
        const Batch &b = batchOf(v);
        VersionRef r;
        r.version = idOf(v);
        r.kind = changeOf(v).kind;
        r.lamport = b.lamport;
        r.timeMs = b.timeMs;
        r.batch = batches_[vers_[v].batch];
        r.changeIndex = vers_[v].index;
        out.push_back(std::move(r));
    }
    return out;
}

void DriveState::forEachPathTail(const std::function<void(const PathTail &)> &fn) const {
    auto ref = [&](uint32_t v) {
        const Batch &b = batchOf(v);
        VersionRef r;
        r.version = idOf(v);
        r.kind = changeOf(v).kind;
        r.lamport = b.lamport;
        r.timeMs = b.timeMs;
        r.batch = batches_[vers_[v].batch];
        r.changeIndex = vers_[v].index;
        return r;
    };
    for (const PathRec &p : paths_) {
        int64_t lastPut = -1, last = -1;
        for (uint32_t v : p.versions) {
            const Change::Kind k = changeOf(v).kind;
            if (k == Change::Folder) continue;
            if (last < 0 || keyOf(uint32_t(last)) < keyOf(v)) last = v;
            if (k == Change::Put && (lastPut < 0 || keyOf(uint32_t(lastPut)) < keyOf(v))) lastPut = v;
        }
        if (last < 0) continue;
        PathTail t;
        t.path = &p.path;
        t.hasPut = lastPut >= 0;
        if (t.hasPut) t.lastPut = ref(uint32_t(lastPut));
        t.last = ref(uint32_t(last));
        fn(t);
    }
}

size_t DriveState::approxBytes() const { return bytes_; }

static VersionRef refOf(const std::shared_ptr<const Batch> &batch, uint32_t index) {
    VersionRef r;
    const Change &c = batch->changes[index];
    r.version.device = batch->device;
    r.version.sequence = batch->sequence;
    r.version.index = index;
    r.kind = c.kind;
    r.lamport = batch->lamport;
    r.timeMs = batch->timeMs;
    r.batch = batch;
    r.changeIndex = index;
    return r;
}

std::vector<HeadRef> DriveState::heads(const std::string &path) {
    std::vector<HeadRef> out;
    auto it = pathIndex_.find(path);
    if (it == pathIndex_.end()) return out;
    PathRec &p = paths_[it->second];
    if (p.dirty) {
        resolve(p);
        p.dirty = false;
    }
    std::vector<uint32_t> hs;
    for (uint32_t v : p.versions)
        if (changeOf(v).kind != Change::Folder && !vers_[v].superseded) hs.push_back(v);
    std::sort(hs.begin(), hs.end(), [&](uint32_t a, uint32_t b) { return keyOf(a) < keyOf(b); });
    for (uint32_t v : hs) {
        HeadRef h;
        static_cast<VersionRef &>(h) = refOf(batches_[vers_[v].batch], vers_[v].index);
        if (int64_t(v) == p.main) h.show = HeadRef::Shown;
        else if (std::find(p.copies.begin(), p.copies.end(), v) != p.copies.end()) h.show = HeadRef::Copy;
        out.push_back(std::move(h));
    }
    return out;
}

bool DriveState::findVersion(const VersionId &id, VersionRef &out) const {
    auto it = byId_.find(id);
    if (it == byId_.end() || changeOf(it->second).kind == Change::Folder) return false;
    out = refOf(batches_[vers_[it->second].batch], vers_[it->second].index);
    return true;
}

bool sameBytes(const Recipe &a, const Recipe &b) { return sameRecipe(a, b); }

bool versionBefore(const VersionRef &a, const VersionRef &b) {
    if (a.lamport != b.lamport) return a.lamport < b.lamport;
    if (a.version.device != b.version.device) return a.version.device < b.version.device;
    if (a.version.sequence != b.version.sequence) return a.version.sequence < b.version.sequence;
    return a.version.index < b.version.index;
}

void chooseNames(DriveState &drive, const State &state, Change &c) {
    c.replaces.clear();
    if (c.kind == Change::Folder) return;
    const std::vector<HeadRef> heads = drive.heads(c.path);
    if (c.base.none()) {
        // A re-create or a restore: no file shows and the path has delete heads; the earliest delete is the base.
        if (c.kind == Change::Put && !state.files.count(c.path))
            for (const HeadRef &h : heads)  // ascending key
                if (h.kind == Change::Delete) {
                    c.base = h.version;
                    break;
                }
        return;
    }
    VersionRef b;
    if (!drive.findVersion(c.base, b) || b.kind != Change::Put) return;
    std::string basePath;
    if (!drive.pathOf(c.base, basePath) || basePath != c.path) return;
    const Recipe &r = b.change().recipe;
    for (const HeadRef &h : heads) {
        if (h.kind != Change::Put || h.version == c.base || !sameBytes(h.change().recipe, r)) continue;
        const bool hidden = h.show == HeadRef::Hidden;
        if (c.kind == Change::Put ? (hidden || versionBefore(h, b)) : hidden) c.replaces.push_back(h.version);
        if (c.replaces.size() == kMaxReplaces) break;
    }
}

}  // namespace jd
