// Rule R7: a decision that trusts History "Yes" for an old version without journaling it treats a pack that a live intent names, or that
// is in trash/, as absent: History's availability and its restore-over-file proof, the stale-put quiet follow, and the two readers behind
// them. A pull that cannot find a piece in the packs it knows lists packs/ once and reads only the indexes it has not read. A drive that
// has seen no policy shorter than Forever makes no request for any of this.
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include "check.h"
#include "device.h"
#include "gcguard.h"
#include "history.h"
#include "memstore.h"
#include "pack.h"
#include "platform.h"
#include "policy.h"

namespace jd {
// Tests only: the readers that trust History, the piece index, the snapshot.
struct DeviceReaderAccess {
    static Recipe recipeOf(Device &d, const std::string &path) { return d.snap_.files.at(path).recipe; }
    static bool forget(Device &d, const Recipe &r) { return d.forgetMissingPacks(r); }
    static int announced(Device &d, const Recipe &r, PackAsk &ask) { return d.piecesInAnnouncedPacks(r, ask); }
    static bool isBad(Device &d, const Fingerprint &fp, const std::string &key) { return d.index_.isBad(fp, key); }
    static bool gcSeen(Device &d) { return d.gcSeen_; }
};
}  // namespace jd

using namespace jd;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

DeviceId cleaner() {
    DeviceId d{};
    d[0] = 9;
    d[15] = 46;
    return d;
}

Bytes randomBytes(uint64_t seed, size_t n) {
    std::mt19937_64 g(seed);
    Bytes b(n);
    for (size_t i = 0; i < n; ++i) b[i] = uint8_t(g() >> 24);
    return b;
}

void writeFile(const fs::path &p, const Bytes &b) {
    static int counter = 0;
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    setModifiedTime(p, 1700000000000LL + int64_t(++counter) * 1000 + 123);
}

Bytes readFile(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::set<std::string> filesOf(const fs::path &root) {
    std::set<std::string> out;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_regular_file()) out.insert(fs::relative(it->path(), root).generic_string());
    return out;
}

size_t keptCopiesIn(const fs::path &root) {
    size_t n = 0;
    for (const std::string &f : filesOf(root)) n += f.find("(kept copy") != std::string::npos || f.find("(changed on") != std::string::npos;
    return n;
}

// Remembers what was listed and which pack indexes were read.
class Watching : public MemStore {
public:
    std::vector<std::string> listed;
    std::map<std::string, int> tails;   // getTail() calls per key
    jd::Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override {
        listed.push_back(p);
        return MemStore::list(p, a, n);
    }
    jd::Result<std::vector<jd::ListedObject>> listTimed(const std::string &p, const std::string &a, size_t n) override {
        listed.push_back(p);
        return MemStore::listTimed(p, a, n);
    }
    jd::Result<jd::Tail> getTail(const std::string &k, uint64_t l) override {
        ++tails[k];
        return MemStore::getTail(k, l);
    }
    bool touchedGc() const {
        for (const std::string &k : listed)
            if (k.compare(0, 3, "gc/") == 0 || k.compare(0, 6, "trash/") == 0) return true;
        return false;
    }
    std::vector<std::string> packKeys() const {
        std::vector<std::string> out;
        for (const auto &kv : objects)
            if (kv.first.compare(0, 6, "packs/") == 0) out.push_back(kv.first);
        return out;
    }
};

struct World {
    fs::path base;
    Watching mem;
    explicit World(const std::string &name) : base(fs::path(JD_TEST_TMP) / name) {
        std::error_code ec;
        fs::remove_all(base, ec);
        fs::create_directories(base);
    }
    ~World() {
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    void policy() { CHECK(writePolicy(mem, nullptr, cleaner(), 30).ok()); }
    void intentNaming(const std::vector<std::string> &keys, uint64_t number = 1) {
        IntentBody b;
        for (const std::string &k : keys) {
            Fingerprint f;
            CHECK(packNameOfKey(k, f));
            b.packs.push_back(f);
        }
        CHECK(mem.put(intentKey(cleaner(), number), encodeIntent(b, cleaner(), number, nullptr)).ok());
    }
    void toTrash(const std::string &key) { CHECK(mem.put(trashKeyFor(key), mem.objects[key]).ok()); }
};

struct Node {
    fs::path root, state;
    ObjectStore *store;
    std::unique_ptr<Device> dev;
    Node(const fs::path &base, const std::string &name, ObjectStore &s) : root(base / name / "folder"), state(base / name / "state"), store(&s) {
        fs::create_directories(root);
        restart();
    }
    void restart() {
        Device::Options o;
        o.displayName = root.parent_path().filename().string();
        o.reserveBytes = 1 << 20;
        dev.reset(new Device(*store, root, state, o));
    }
    void sync() { CHECK(dev->sync().ok()); }
    void seePolicy() { CHECK(dev->retention().ok()); }
};

std::vector<Batch> allBatches(ObjectStore &store) {
    std::vector<Batch> out;
    JournalReader reader(store);
    auto devs = reader.devices();
    CHECK(devs.ok());
    for (const DeviceId &d : devs.value)
        for (Batch &b : reader.readAfter(d, 0).value) out.push_back(std::move(b));
    return out;
}

// The packs the batch that holds the first put of `path` with `size` bytes announces, and that version.
std::vector<std::string> packsOfVersion(ObjectStore &store, const std::string &path, uint64_t size, VersionId *version = nullptr) {
    std::vector<std::string> out;
    for (const Batch &b : allBatches(store))
        for (uint32_t i = 0; i < b.changes.size(); ++i) {
            const Change &c = b.changes[i];
            if (c.kind != Change::Put || c.path != path || c.recipe.size != size) continue;
            for (const Fingerprint &n : b.packs) out.push_back(packKeyOfName(n));
            if (version) { version->device = b.device; version->sequence = b.sequence; version->index = i; }
            return out;
        }
    return out;
}

Availability availability(Device &d, const std::string &path) {
    History h(d);
    auto page = h.versions(path, 0, 10);
    CHECK(page.ok());
    CHECK(!page.value.items.empty());
    return page.value.items.empty() ? Availability::No : page.value.items[0].available;
}

// One file synced: its one pack, and a computer that has seen a policy shorter than Forever.
struct One {
    World w;
    Node a;
    std::string pack;
    explicit One(const std::string &n) : w(n), a(w.base, "A", w.mem) {
        writeFile(a.root / "x.bin", randomBytes(21, 3000000));
        a.sync();
        const std::vector<std::string> keys = w.mem.packKeys();
        CHECK_EQ(keys.size(), size_t(1));
        pack = keys.empty() ? std::string() : keys[0];
    }
};

}  // namespace

// ---- History's availability (checkPieces)

TEST(readers_a_version_in_a_pack_an_intent_names_is_not_available) {
    One o("readers_avail_intent");
    o.w.policy();
    o.a.seePolicy();
    CHECK(availability(*o.a.dev, "x.bin") == Availability::Yes);
    o.w.intentNaming({o.pack});
    CHECK(availability(*o.a.dev, "x.bin") == Availability::No);   // the pack is still there, and about to go
}

TEST(readers_a_version_in_a_pack_in_trash_is_not_available) {
    One o("readers_avail_trash");
    o.w.policy();
    o.a.seePolicy();
    o.w.toTrash(o.pack);
    CHECK(availability(*o.a.dev, "x.bin") == Availability::No);
}

TEST(readers_a_drive_with_no_policy_asks_no_more_than_before_and_lists_no_gc) {
    One o("readers_off");
    CHECK(!DeviceReaderAccess::gcSeen(*o.a.dev));
    o.w.mem.listed.clear();
    o.w.intentNaming({o.pack});   // even a stray intent means nothing here: no policy was ever seen
    o.w.toTrash(o.pack);
    CHECK(availability(*o.a.dev, "x.bin") == Availability::Yes);
    Recipe r = DeviceReaderAccess::recipeOf(*o.a.dev, "x.bin");
    PackAsk ask;
    CHECK_EQ(DeviceReaderAccess::announced(*o.a.dev, r, ask), 1);
    CHECK(DeviceReaderAccess::forget(*o.a.dev, r));
    for (const RecipePiece &p : r.pieces) CHECK(!DeviceReaderAccess::isBad(*o.a.dev, p.fp, o.pack));
    CHECK(!o.w.mem.touchedGc());
}

// ---- the two readers behind the stale-put follow and "keep as copies"

TEST(readers_pieces_in_announced_packs_counts_a_blocked_pack_as_absent) {
    One o("readers_announced");
    o.w.policy();
    o.a.seePolicy();
    const Recipe r = DeviceReaderAccess::recipeOf(*o.a.dev, "x.bin");
    {
        PackAsk ask;
        CHECK_EQ(DeviceReaderAccess::announced(*o.a.dev, r, ask), 1);
    }
    o.w.intentNaming({o.pack});
    PackAsk ask;
    CHECK_EQ(DeviceReaderAccess::announced(*o.a.dev, r, ask), 0);
}

TEST(readers_forgetting_missing_packs_marks_the_pieces_of_a_blocked_pack_bad) {
    One o("readers_forget");
    o.w.policy();
    o.a.seePolicy();
    const Recipe r = DeviceReaderAccess::recipeOf(*o.a.dev, "x.bin");
    o.w.toTrash(o.pack);   // (a copy in trash/ while packs/ still has it)
    CHECK(DeviceReaderAccess::forget(*o.a.dev, r));
    CHECK(!r.pieces.empty());
    for (const RecipePiece &p : r.pieces) CHECK(DeviceReaderAccess::isBad(*o.a.dev, p.fp, o.pack));   // so the next walk stores them again
}

TEST(readers_an_unreadable_intent_makes_every_pack_absent_for_a_reader) {
    One o("readers_unreadable");
    o.w.policy();
    o.a.seePolicy();
    CHECK(o.w.mem.put(intentKey(cleaner(), 1), Bytes(40, 7)).ok());
    const Recipe r = DeviceReaderAccess::recipeOf(*o.a.dev, "x.bin");
    PackAsk ask;
    CHECK_EQ(DeviceReaderAccess::announced(*o.a.dev, r, ask), 0);   // the safe side: nothing is trusted
}

// ---- the stale-put quiet follow

// A has lost its snapshot and holds the first edit of f1; the drive's f1 is newer. The first edit's bytes are in a pack a cleaner named.
// Followed quietly, the older bytes would be dropped by the pull with no copy anywhere: the bytes are kept as a copy instead.
TEST(readers_a_quiet_follow_of_old_bytes_in_a_named_pack_keeps_a_copy_instead) {
    World w("readers_follow");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "f1.txt", randomBytes(1, 900));
    a.sync();
    b.sync();
    a.sync();
    writeFile(b.root / "f1.txt", randomBytes(10, 1010));
    b.sync();
    a.sync();   // A has the first edit
    writeFile(b.root / "f1.txt", randomBytes(20, 1020));
    b.sync();   // the drive's f1 is newer
    w.policy();
    a.seePolicy();
    const std::vector<std::string> old = packsOfVersion(w.mem, "f1.txt", 1010);
    CHECK(!old.empty());
    w.intentNaming(old);
    fs::remove(a.state / "snapshot");
    a.restart();
    for (int i = 0; i < 4; ++i) a.sync();
    b.sync();
    CHECK_EQ(keptCopiesIn(a.root), size_t(1));
    CHECK(readFile(a.root / "f1.txt") == randomBytes(20, 1020));
    bool kept = false;
    for (const std::string &f : filesOf(a.root))
        if (f.find("(kept copy") != std::string::npos || f.find("(changed on") != std::string::npos) kept = readFile(a.root / f) == randomBytes(10, 1010);
    CHECK(kept);
}

// The same walk on a drive with no policy follows quietly, as before (stale_put_test pins that; here only that nothing is listed).
TEST(readers_a_quiet_follow_on_a_drive_with_no_policy_lists_no_gc) {
    World w("readers_follow_off");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "f1.txt", randomBytes(1, 900));
    a.sync();
    b.sync();
    a.sync();
    writeFile(b.root / "f1.txt", randomBytes(10, 1010));
    b.sync();
    a.sync();
    writeFile(b.root / "f1.txt", randomBytes(20, 1020));
    b.sync();
    fs::remove(a.state / "snapshot");
    a.restart();
    for (int i = 0; i < 3; ++i) a.sync();
    CHECK_EQ(keptCopiesIn(a.root), size_t(0));
    CHECK(readFile(a.root / "f1.txt") == randomBytes(20, 1020));
    CHECK(!w.mem.touchedGc());
}

// ---- restore over a file

// x.bin was edited and synced; the older version is restored over the newer file. The newer file's pieces are in a pack a cleaner named,
// so "it is already in the bucket" is no proof: the file is kept beside the name before the old bytes take its place.
TEST(readers_a_restore_over_a_file_whose_bytes_sit_in_a_named_pack_keeps_a_copy) {
    World w("readers_restore");
    Node a(w.base, "A", w.mem);
    writeFile(a.root / "x.bin", randomBytes(31, 2000000));
    a.sync();
    VersionId v1;
    CHECK(!packsOfVersion(w.mem, "x.bin", 2000000, &v1).empty());
    writeFile(a.root / "x.bin", randomBytes(32, 2100000));
    a.sync();
    const std::vector<std::string> newer = packsOfVersion(w.mem, "x.bin", 2100000);
    CHECK(!newer.empty());
    w.policy();
    a.seePolicy();
    w.intentNaming(newer);
    History h(*a.dev);
    RestoreOutcome o = h.restoreVersion("x.bin", v1);
    CHECK(o.result == RestoreResult::Restored);
    CHECK(readFile(a.root / "x.bin") == randomBytes(31, 2000000));
    CHECK_EQ(keptCopiesIn(a.root), size_t(1));
}

TEST(readers_a_restore_over_a_file_in_a_pack_nobody_named_keeps_no_copy) {
    World w("readers_restore_free");
    Node a(w.base, "A", w.mem);
    writeFile(a.root / "x.bin", randomBytes(31, 2000000));
    a.sync();
    VersionId v1;
    CHECK(!packsOfVersion(w.mem, "x.bin", 2000000, &v1).empty());
    writeFile(a.root / "x.bin", randomBytes(32, 2100000));
    a.sync();
    w.policy();
    a.seePolicy();
    History h(*a.dev);
    CHECK(h.restoreVersion("x.bin", v1).result == RestoreResult::Restored);
    CHECK_EQ(keptCopiesIn(a.root), size_t(0));
}

// ---- a pull that cannot find a piece in the packs it knows

// B knows the pack of x.bin (and three others). The pack is taken and its pieces are in a new pack that no batch announces yet. B's pull of
// w.bin (the same bytes) lists packs/ once and reads the one index it has not read; it does not read the others again.
TEST(readers_a_pull_with_a_missing_pack_lists_once_and_reads_only_new_indexes) {
    World w("readers_pull");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    w.policy();
    a.seePolicy();
    b.seePolicy();
    writeFile(a.root / "x.bin", randomBytes(41, 2000000));
    a.sync();
    b.sync();
    for (int i = 0; i < 3; ++i) {   // a pack for each
        writeFile(a.root / ("d" + std::to_string(i) + ".bin"), randomBytes(50 + uint64_t(i), 700000));
        a.sync();
        b.sync();
    }   // B knows every pack
    const std::vector<std::string> before = w.mem.packKeys();
    CHECK(before.size() >= size_t(2));
    VersionId none;
    const std::vector<std::string> xs = packsOfVersion(w.mem, "x.bin", 2000000, &none);
    CHECK(!xs.empty());
    writeFile(a.root / "w.bin", randomBytes(41, 2000000));
    a.sync();
    // the cleaner's work: the pack is gone, and its pieces are somewhere new
    std::string key = xs[0];
    Bytes copy = w.mem.objects[key];
    w.mem.objects.erase(key);
    Fingerprint other{};
    other.fill(0x5a);
    const std::string fresh = packKeyOfName(other);
    w.mem.objects[fresh] = copy;
    w.mem.tails.clear();
    w.mem.listed.clear();
    b.sync();
    CHECK(readFile(b.root / "w.bin") == randomBytes(41, 2000000));
    size_t packLists = 0;
    for (const std::string &p : w.mem.listed) packLists += p.compare(0, 6, "packs/") == 0 ? 1 : 0;
    CHECK_EQ(packLists, size_t(1));
    for (const std::string &k : before)
        if (k != key) CHECK_EQ(w.mem.tails[k], 0);   // the packs B had read are not read again
    CHECK(w.mem.tails[fresh] >= 1);
}

// The put-aside rule: a file the pull would replace stays on the disk when the new head's bytes cannot be had.
TEST(readers_a_pull_that_cannot_get_the_new_head_leaves_the_old_bytes_in_place) {
    World w("readers_aside");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "f.bin", randomBytes(61, 1500000));
    a.sync();
    b.sync();
    writeFile(a.root / "f.bin", randomBytes(62, 1600000));
    a.sync();
    for (const std::string &k : packsOfVersion(w.mem, "f.bin", 1600000)) w.mem.objects.erase(k);   // the new head's bytes are nowhere
    CHECK(b.dev->pull().ok());
    CHECK(readFile(b.root / "f.bin") == randomBytes(61, 1500000));   // not replaced, not set aside and lost
    CHECK_EQ(keptCopiesIn(b.root), size_t(0));
}

// ---- gc-pending for a pack the index does not know

// The program is killed after the batch that reuses a pack's pieces; the cleaner took the pack (a copy is in trash/), and this computer
// lost its piece index. At open the pack's index is read from trash/ before the name is let go, and the pieces are stored again.
TEST(readers_a_held_pending_pack_the_index_does_not_know_is_read_from_trash_before_it_is_cleared) {
    World w("readers_trashindex");
    Node a(w.base, "A", w.mem);
    const Bytes x = randomBytes(71, 3000000);
    writeFile(a.root / "x.bin", x);
    a.sync();
    w.policy();
    a.seePolicy();
    const std::vector<std::string> keys = w.mem.packKeys();
    CHECK_EQ(keys.size(), size_t(1));
    const std::string old = keys[0];
    auto e = readPackIndex(w.mem, old, nullptr);
    CHECK(e.ok());
    std::set<Fingerprint> want;
    for (const PackEntry &p : e.value) want.insert(p.fp);
    writeFile(a.root / "y.bin", x);
    a.dev->hooks.stopAfterAppend = [&]() { return true; };   // killed: the batch is written, gc-pending holds the pack
    CHECK(!a.dev->publish().ok());
    w.intentNaming({old});
    w.toTrash(old);
    w.mem.objects.erase(old);
    std::error_code ec;
    fs::remove(a.state / "cache" / "packs", ec);   // the piece index is lost
    a.restart();
    CHECK(a.dev->open().ok());
    std::set<Fingerprint> have;
    for (const std::string &k : w.mem.packKeys()) {
        auto got = readPackIndex(w.mem, k, nullptr);
        CHECK(got.ok());
        for (const PackEntry &p : got.value) have.insert(p.fp);
    }
    CHECK(have == want);
}
