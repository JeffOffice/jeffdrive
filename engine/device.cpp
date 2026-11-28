#include "device.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <unordered_set>
#include "platform.h"

namespace jd {
namespace fs = std::filesystem;

// Counts what goes to the store, so publish() can report it.
class Device::Counted : public ObjectStore {
public:
    explicit Counted(ObjectStore &inner) : inner_(inner) {}
    uint64_t requests = 0, bytesPut = 0;
    Status put(const std::string &k, const Bytes &d) override { ++requests; bytesPut += d.size(); return inner_.put(k, d); }
    Result<Bytes> get(const std::string &k) override { ++requests; return inner_.get(k); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { ++requests; return inner_.getRange(k, o, l); }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { ++requests; return inner_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { ++requests; return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override {
        ++requests;
        return inner_.list(p, a, n);
    }
    Status remove(const std::string &k) override { ++requests; return inner_.remove(k); }

private:
    ObjectStore &inner_;
};

namespace {

Status io(const std::string &what) { return Status::error(Status::IoError, what); }

// Left out for now (each is a later slice): ignore patterns. This one hook
// skips only the names JeffDrive keeps for itself.
bool ignoredName(const std::string &name) { return name.compare(0, 4, ".jd-") == 0; }

bool sameRecipe(const Recipe &a, const Recipe &b) {
    if (a.size != b.size || a.pieces.size() != b.pieces.size()) return false;
    for (size_t i = 0; i < a.pieces.size(); ++i)
        if (a.pieces[i].length != b.pieces[i].length || a.pieces[i].fp != b.pieces[i].fp) return false;
    return true;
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
        std::string s(b.begin() + long(at), b.begin() + long(at + n));
        at += n;
        return s;
    }
};

const char kSnapMagic[8] = {'J', 'D', 'S', 'N', 'A', 'P', 0x1A, '\n'};

bool readWhole(const fs::path &p, Bytes &out) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !in.bad();
}

// Temporary file, flush it to disk, then rename: a reader sees the old file
// or the new one, never half of one.
Status writeAtomic(const fs::path &dest, const Bytes &data) {
    fs::path tmp = dest;
    tmp += ".tmp";
    {
        std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
        if (!o) return io("cannot write " + tmp.string());
        if (!data.empty()) o.write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));
        o.flush();
        if (!o) return io("cannot write " + tmp.string());
    }
    if (!syncFile(tmp)) return io("cannot flush " + tmp.string());
    std::error_code ec;
    fs::rename(tmp, dest, ec);
    if (ec) return io("cannot rename " + tmp.string());
    syncFolder(dest.parent_path());
    return Status::good();
}

}  // namespace

Device::Device(ObjectStore &store, fs::path folder, fs::path stateFolder)
    : Device(store, std::move(folder), std::move(stateFolder), Options()) {}

Device::Device(ObjectStore &store, fs::path folder, fs::path stateFolder, Options options)
    : store_(new Counted(store)), folder_(std::move(folder)), state_(std::move(stateFolder)),
      options_(std::move(options)) {
    if (options_.changesPerBatch == 0) options_.changesPerBatch = 1;
    if (options_.changesPerBatch > kMaxChangesPerBatch) options_.changesPerBatch = kMaxChangesPerBatch;
}

Device::~Device() = default;

Status Device::loadIdentity() {
    const fs::path file = state_ / "device";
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
        return Status::good();
    }
    if (!validDeviceName(options_.displayName)) return Status::error(Status::BadArgument, "bad device name");
    id_ = randomDeviceId();
    name_ = options_.displayName;
    std::string text = "JDDEVICE 1\n" + toHex(id_) + "\n" + name_ + "\n";
    return writeAtomic(file, Bytes(text.begin(), text.end()));
}

// The snapshot is a cache of what this device knows it has journaled. If it
// is missing or damaged it is simply empty, and open() rebuilds it from the
// device's own journal.
void Device::loadSnapshot() {
    snap_ = Snapshot();
    Bytes raw;
    if (!readWhole(state_ / "snapshot", raw) || raw.size() < 8 || std::memcmp(raw.data(), kSnapMagic, 8) != 0) return;
    In in{raw, 8};
    Snapshot s;
    s.lastSequence = in.u64();
    s.lamport = in.u64();
    uint64_t files = in.u64();
    for (uint64_t i = 0; i < files && !in.bad; ++i) {
        std::string path = in.str();
        Entry e;
        e.mtimeMs = int64_t(in.u64());
        e.executable = in.u32() != 0;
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
        s.files.emplace(std::move(path), std::move(e));
    }
    uint64_t folders = in.bad ? 0 : in.u64();
    for (uint64_t i = 0; i < folders && !in.bad; ++i) s.folders.insert(in.str());
    if (in.bad || in.left() != 0) return;  // damaged: start from the journal
    snap_ = std::move(s);
}

Status Device::saveSnapshot() const {
    Bytes o(kSnapMagic, kSnapMagic + 8);
    put64(o, snap_.lastSequence);
    put64(o, snap_.lamport);
    put64(o, snap_.files.size());
    for (const auto &kv : snap_.files) {
        const Entry &e = kv.second;
        putStr(o, kv.first);
        put64(o, uint64_t(e.mtimeMs));
        put32(o, e.executable ? 1 : 0);
        o.insert(o.end(), e.version.device.begin(), e.version.device.end());
        put64(o, e.version.sequence);
        put32(o, e.version.index);
        put64(o, e.recipe.size);
        put32(o, uint32_t(e.recipe.pieces.size()));
        for (const RecipePiece &p : e.recipe.pieces) {
            o.insert(o.end(), p.fp.begin(), p.fp.end());
            put32(o, p.length);
        }
    }
    put64(o, snap_.folders.size());
    for (const std::string &f : snap_.folders) putStr(o, f);
    return writeAtomic(state_ / "snapshot", o);
}

// What the device's own batch said, as the snapshot sees it.
void Device::fold(Snapshot &s, const Batch &b) {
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
            s.files[c.path] = std::move(e);
        } else if (c.kind == Change::Delete) {
            s.files.erase(c.path);
            s.folders.erase(c.path);
        } else {
            s.folders.insert(c.path);
        }
    }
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
    if (Status st = loadIdentity(); !st.ok()) return st;
    if (!pieceIndexLoaded_) {
        // Pieces a stopped program stored are found again, not uploaded twice.
        if (Status st = index_.rebuild(*store_); !st.ok()) return st;
        pieceIndexLoaded_ = true;
    }
    loadSnapshot();
    dirty_ = false;
    // Batches this device wrote after the snapshot was saved.
    JournalReader reader(*store_);
    for (;;) {
        auto got = reader.readAfter(id_, snap_.lastSequence, 256);
        for (const Batch &b : got.value) {
            fold(snap_, b);
            dirty_ = true;
        }
        if (!got.ok()) return got.status;
        if (got.value.empty()) break;
    }
    writer_.reset(new JournalWriter(*store_, id_, name_, snap_.lastSequence + 1, snap_.lamport));
    opened_ = true;
    return Status::good();
}

Result<PublishSummary> Device::publish() {
    Result<PublishSummary> r;
    const uint64_t req0 = store_->requests, put0 = store_->bytesPut;
    Status st = opened_ ? Status::good() : open();
    if (st.ok()) st = publishInner(r.value);
    // After any failure the next call starts again from the disk and the
    // journal: a request that failed may still have done its work.
    if (!st.ok()) opened_ = false;
    r.value.storeRequests = store_->requests - req0;
    r.value.bytesUploaded = store_->bytesPut - put0;
    r.status = st;
    return r;
}

Status Device::publishInner(PublishSummary &sum) {
    // Left out for now: symbolic links and special files (skipped), and the
    // rules that differ between systems (letter case, Unicode forms of a name).
    FileStore fstore(*store_, index_, options_.packTarget);
    std::unordered_set<std::string> seenFiles, seenOther, dirs, leaves;
    std::vector<std::string> blocked;
    std::vector<Change> puts;
    bool touched = false;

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
            continue;
        }
        size_t children = 0;
        for (; it != end; it.increment(ec)) {
            const std::string name = it->path().filename().u8string();
            const std::string childRel = rel.empty() ? name : rel + "/" + name;
            if (ignoredName(name)) { ++sum.skipped; continue; }
            if (!validPath(childRel)) {
                ++sum.skipped;
                ++sum.skippedInvalidName;
                continue;
            }
            const FileFacts facts = fileFacts(it->path());
            if (facts.kind == FileFacts::Folder) {
                ++children;
                dirs.insert(childRel);
                pending.push_back(childRel);
                continue;
            }
            if (facts.kind == FileFacts::Missing) continue;  // gone since the listing
            if (facts.kind != FileFacts::File) {
                ++sum.skipped;
                seenOther.insert(childRel);
                continue;
            }
            ++children;
            ++sum.filesScanned;
            seenFiles.insert(childRel);
            auto known = snap_.files.find(childRel);
            if (known != snap_.files.end() && known->second.recipe.size == facts.size &&
                known->second.mtimeMs == facts.mtimeMs && known->second.executable == facts.executable)
                continue;  // same size and time: taken to be the same file
            {
                std::ifstream probe(it->path(), std::ios::binary);
                if (!probe) { ++sum.skipped; continue; }  // not readable now; try again next round
            }
            Result<Recipe> stored = fstore.storeFile(it->path());
            if (!stored.ok()) {
                std::ifstream probe(it->path(), std::ios::binary);
                if (!probe) { ++sum.skipped; continue; }  // it went away or was locked while we read
                return stored.status;                      // the store failed
            }
            ++sum.filesStored;
            if (hooks.afterStore) hooks.afterStore(childRel);
            // Never journal a recipe for bytes that were not read from one
            // consistent file: if it moved while we read, the next round takes it.
            const FileFacts again = fileFacts(it->path());
            if (again.kind != FileFacts::File || again.size != facts.size || again.mtimeMs != facts.mtimeMs ||
                stored.value.size != facts.size) {
                ++sum.skipped;
                ++sum.skippedChangedWhileReading;
                continue;
            }
            if (known != snap_.files.end() && sameRecipe(known->second.recipe, stored.value) &&
                known->second.executable == facts.executable) {
                known->second.mtimeMs = facts.mtimeMs;  // touched, not changed
                touched = true;
                continue;
            }
            Change c;
            c.kind = Change::Put;
            c.path = childRel;
            if (known != snap_.files.end()) c.base = known->second.version;
            c.recipe = std::move(stored.value);
            c.mtimeMs = facts.mtimeMs;
            c.executable = facts.executable;
            puts.push_back(std::move(c));
        }
        if (ec) { ++sum.skipped; continue; }  // the listing broke off; what was seen counts as seen
        if (children == 0 && !rel.empty()) leaves.insert(rel);
    }

    auto isBlocked = [&](const std::string &path) {
        for (const std::string &b : blocked)
            if (path.compare(0, b.size(), b) == 0 && (path.size() == b.size() || path[b.size()] == '/')) return true;
        return false;
    };
    // What the snapshot has and the disk no longer shows is gone.
    std::vector<Change> fileDeletes, folderDeletes, folders;
    for (const auto &kv : snap_.files)
        if (!seenFiles.count(kv.first) && !seenOther.count(kv.first) && !isBlocked(kv.first)) {
            Change c;
            c.kind = Change::Delete;
            c.path = kv.first;
            c.base = kv.second.version;
            fileDeletes.push_back(std::move(c));
        }
    for (const std::string &f : snap_.folders)
        if (!dirs.count(f) && !isBlocked(f)) {
            Change c;
            c.kind = Change::Delete;
            c.path = f;
            folderDeletes.push_back(std::move(c));
        }
    for (const std::string &f : leaves)
        if (!snap_.folders.count(f)) {
            Change c;
            c.kind = Change::Folder;
            c.path = f;
            folders.push_back(std::move(c));
        }
    auto byPath = [](const Change &a, const Change &b) { return a.path < b.path; };
    for (auto *v : {&fileDeletes, &folderDeletes, &folders, &puts}) std::sort(v->begin(), v->end(), byPath);
    // Deletes come before the folder records and puts at the same path (a
    // file replaced by a folder), so the latest word on a path is the right one.
    std::vector<Change> all;
    for (auto *v : {&fileDeletes, &folderDeletes, &folders, &puts})
        for (Change &c : *v) all.push_back(std::move(c));

    // The order matters, and there is no other: (1) the pieces, (2) the
    // journal, (3) the snapshot. A batch must never name a piece that is not
    // stored, and the snapshot must never be ahead of the journal.
    if (Status s = fstore.flush(); !s.ok()) return s;
    for (size_t from = 0; from < all.size(); from += options_.changesPerBatch) {
        size_t to = std::min(all.size(), from + options_.changesPerBatch);
        std::vector<Change> chunk(std::make_move_iterator(all.begin() + long(from)),
                                  std::make_move_iterator(all.begin() + long(to)));
        auto w = writer_->append(std::move(chunk), nowMs());
        if (!w.ok()) return w.status;
        fold(snap_, w.value);
        dirty_ = true;
        ++sum.batchesWritten;
        for (const Change &c : w.value.changes) {
            if (c.kind == Change::Put) ++sum.putsJournaled;
            else if (c.kind == Change::Delete && !c.base.none()) ++sum.deletesJournaled;
            else ++sum.foldersJournaled;  // a folder record, or a folder's removal (a delete with no base)
        }
        if (hooks.stopAfterBatch && hooks.stopAfterBatch(size_t(sum.batchesWritten)))
            return io("stopped after a batch (test)");
    }
    if (hooks.stopBeforeSnapshot && hooks.stopBeforeSnapshot()) return io("stopped before the snapshot (test)");
    if (dirty_ || touched) {
        if (Status s = saveSnapshot(); !s.ok()) return s;
        dirty_ = false;
    }
    return Status::good();
}

}  // namespace jd
