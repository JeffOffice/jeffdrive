// Rule R7: a decision that trusts History "Yes" for an old version without journaling it treats a pack that a live intent names, or that
// is in trash/, as absent: History's availability and its restore-over-file proof, the stale-put quiet follow, and the two readers behind
// them. A pull that cannot find a piece in the packs it knows lists packs/ once and reads only the indexes it has not read. A drive that
// has seen no policy shorter than Forever makes no request for any of this.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include "check.h"
#include "device.h"
#include "drivekey.h"
#include "gcguard.h"
#include "history.h"
#include "memstore.h"
#include "pack.h"
#include "platform.h"
#include "policy.h"
#ifndef _WIN32
#include <unistd.h>
#endif

namespace jd {
// Tests only: the readers that trust History, the piece index, the snapshot.
struct DeviceReaderAccess {
    static Recipe recipeOf(Device &d, const std::string &path) { return d.snap_.files.at(path).recipe; }
    static bool forget(Device &d, const Recipe &r) { return d.forgetMissingPacks(r); }
    static int announced(Device &d, const Recipe &r, PackAsk &ask) { return d.piecesInAnnouncedPacks(r, ask); }
    static bool isBad(Device &d, const Fingerprint &fp, const std::string &key) { return d.index_.isBad(fp, key); }
    static bool gcSeen(Device &d) { return d.gcSeen_; }
    static int packThere(Device &d, const std::string &key, PackAsk &ask) { return d.packThere(key, ask); }
    static void markUnreadable(Device &d, const std::string &key) { d.index_.markUnreadable(key); }
};
}  // namespace jd

using namespace jd;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

const PassphraseParams kFast{1, 8192};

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
    std::shared_ptr<const OwnedCrypto> crypto;   // set on an encrypted drive
    const DriveCrypto *dc() const { return crypto ? crypto->crypto() : nullptr; }
    explicit World(const std::string &name, bool sealed = false) : base(fs::path(JD_TEST_TMP) / name) {
        std::error_code ec;
        fs::remove_all(base, ec);
        fs::create_directories(base);
        if (sealed) {
            KeyResult made = createEncryptedDrive(mem, "pw", kFast);
            CHECK(made.ok());
            crypto = OwnedCrypto::make(made.drive.key);
        }
    }
    ~World() {
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    void policy() { CHECK(writePolicy(mem, dc(), cleaner(), 30).ok()); }
    void intentNaming(const std::vector<std::string> &keys, uint64_t number = 1) {
        IntentBody b;
        for (const std::string &k : keys) {
            Fingerprint f;
            CHECK(packNameOfKey(k, f));
            b.packs.push_back(f);
        }
        CHECK(mem.put(intentKey(cleaner(), number), encodeIntent(b, cleaner(), number, dc())).ok());
    }
    void toTrash(const std::string &key) { CHECK(mem.put(trashKeyFor(key), mem.objects[key]).ok()); }
};

struct Node {
    fs::path root, state;
    ObjectStore *store;
    std::shared_ptr<const OwnedCrypto> crypto;
    std::unique_ptr<Device> dev;
    Node(const fs::path &base, const std::string &name, ObjectStore &s, std::shared_ptr<const OwnedCrypto> c = nullptr)
        : root(base / name / "folder"), state(base / name / "state"), store(&s), crypto(std::move(c)) {
        fs::create_directories(root);
        restart();
    }
    void restart() {
        Device::Options o;
        o.displayName = root.parent_path().filename().string();
        o.reserveBytes = 1 << 20;
        o.crypto = crypto;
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
    explicit One(const std::string &n, bool sealed = false) : w(n, sealed), a(w.base, "A", w.mem, w.crypto) {
        writeFile(a.root / "x.bin", randomBytes(21, 3000000));
        a.sync();
        const std::vector<std::string> keys = w.mem.packKeys();
        CHECK_EQ(keys.size(), size_t(1));
        pack = keys.empty() ? std::string() : keys[0];
    }
};

}  // namespace

// ---- History's availability (checkPieces)

TEST(readers_encrypted_intents_are_opened_by_a_reader) {
    One o("readers_enc_intent", true);
    o.w.policy();
    o.a.seePolicy();
    CHECK(availability(*o.a.dev, "x.bin") == Availability::Yes);
    o.w.intentNaming({o.pack});   // sealed, as the cleaner writes it
    CHECK(availability(*o.a.dev, "x.bin") == Availability::No);
    o.w.mem.objects.erase(intentKey(cleaner(), 1));
    o.w.toTrash(o.pack);
    PackAsk ask;
    CHECK_EQ(DeviceReaderAccess::packThere(*o.a.dev, o.pack, ask), 2);
}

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

// A pack a cleaner holds may come back (or be healed from trash/): it is not written down as lost. Only a pack gone from the bucket is.
TEST(readers_forgetting_missing_packs_marks_nothing_bad_for_a_held_pack) {
    One o("readers_forget_held");
    o.w.policy();
    o.a.seePolicy();
    const Recipe r = DeviceReaderAccess::recipeOf(*o.a.dev, "x.bin");
    CHECK(!r.pieces.empty());
    o.w.toTrash(o.pack);   // (a copy in trash/ while packs/ still has it)
    CHECK(DeviceReaderAccess::forget(*o.a.dev, r));
    for (const RecipePiece &p : r.pieces) CHECK(!DeviceReaderAccess::isBad(*o.a.dev, p.fp, o.pack));
    o.w.intentNaming({o.pack});
    CHECK(DeviceReaderAccess::forget(*o.a.dev, r));
    for (const RecipePiece &p : r.pieces) CHECK(!DeviceReaderAccess::isBad(*o.a.dev, p.fp, o.pack));
}

TEST(readers_forgetting_missing_packs_marks_the_pieces_of_a_pack_gone_from_the_bucket_bad) {
    One o("readers_forget_gone");
    o.w.policy();
    o.a.seePolicy();
    const Recipe r = DeviceReaderAccess::recipeOf(*o.a.dev, "x.bin");
    o.w.mem.objects.erase(o.pack);
    CHECK(DeviceReaderAccess::forget(*o.a.dev, r));
    for (const RecipePiece &p : r.pieces) CHECK(DeviceReaderAccess::isBad(*o.a.dev, p.fp, o.pack));
}

// One undecodable intent holds every pack (nobody can say what it names): that is "held", not "gone", so nothing is written down as lost.
TEST(readers_an_unreadable_intent_makes_forgetting_mark_nothing_bad) {
    One o("readers_forget_unreadable");
    o.w.policy();
    o.a.seePolicy();
    CHECK(o.w.mem.put(intentKey(cleaner(), 1), Bytes(40, 7)).ok());
    const Recipe r = DeviceReaderAccess::recipeOf(*o.a.dev, "x.bin");
    CHECK(!r.pieces.empty());
    CHECK(DeviceReaderAccess::forget(*o.a.dev, r));
    for (const RecipePiece &p : r.pieces) CHECK(!DeviceReaderAccess::isBad(*o.a.dev, p.fp, o.pack));
    PackAsk ask;
    CHECK_EQ(DeviceReaderAccess::packThere(*o.a.dev, o.pack, ask), 2);
}

TEST(readers_a_pack_is_free_held_or_gone_and_a_reader_trusts_only_free) {
    One o("readers_states");
    o.w.policy();
    o.a.seePolicy();
    {
        PackAsk ask;
        CHECK_EQ(DeviceReaderAccess::packThere(*o.a.dev, o.pack, ask), 1);
    }
    o.w.toTrash(o.pack);
    {
        PackAsk ask;
        CHECK_EQ(DeviceReaderAccess::packThere(*o.a.dev, o.pack, ask), 2);
    }
    o.w.mem.objects.erase(trashKeyFor(o.pack));
    o.w.intentNaming({o.pack});
    {
        PackAsk ask;
        CHECK_EQ(DeviceReaderAccess::packThere(*o.a.dev, o.pack, ask), 2);
    }
    o.w.mem.objects.erase(intentKey(cleaner(), 1));
    o.w.mem.objects.erase(o.pack);
    PackAsk ask;
    CHECK_EQ(DeviceReaderAccess::packThere(*o.a.dev, o.pack, ask), 0);
}

// ---- answers that expire

// A decision that lasts (a publish walk, a restore of many files) must see an intent or a move to trash/ made after its first question.
TEST(readers_an_answer_expires_so_an_intent_written_mid_walk_is_seen) {
    One o("readers_expire");
    o.w.policy();
    o.a.seePolicy();
    PackAsk ask;
    CHECK_EQ(DeviceReaderAccess::packThere(*o.a.dev, o.pack, ask), 1);
    o.w.intentNaming({o.pack});
    CHECK_EQ(DeviceReaderAccess::packThere(*o.a.dev, o.pack, ask), 1);   // within the minute: the cached answer
    ask.since -= (kPackAskMaxAge + std::chrono::seconds(1)) / std::chrono::milliseconds(1);
    CHECK_EQ(DeviceReaderAccess::packThere(*o.a.dev, o.pack, ask), 2);   // older: asked again, with a guard that reads gc/ again
}

TEST(readers_a_restore_sized_walk_sees_a_pack_trashed_after_its_first_file) {
    One o("readers_expire_history");
    o.w.policy();
    o.a.seePolicy();
    PackAsk ask;
    History h(*o.a.dev);
    auto first = h.versions("x.bin", 0, 10, &ask);
    CHECK(first.ok() && !first.value.items.empty());
    CHECK(first.value.items[0].available == Availability::Yes);
    o.w.toTrash(o.pack);
    ask.since -= (kPackAskMaxAge + std::chrono::seconds(1)) / std::chrono::milliseconds(1);
    auto later = h.versions("x.bin", 0, 10, &ask);
    CHECK(later.ok() && !later.value.items.empty());
    CHECK(later.value.items[0].available == Availability::No);
}

// One walk, one guard: the questions of many paths share the answers, and gc/ and trash/ are listed once.
TEST(readers_versions_with_the_walks_answers_lists_trash_once) {
    One o("readers_shared_ask");
    o.w.policy();
    o.a.seePolicy();
    PackAsk ask;
    History h(*o.a.dev);
    o.w.mem.listed.clear();
    for (int i = 0; i < 3; ++i) CHECK(h.versions("x.bin", 0, 10, &ask).ok());
    size_t trashLists = 0;
    for (const std::string &p : o.w.mem.listed) trashLists += p.compare(0, 6, "trash/") == 0 ? 1 : 0;
    CHECK_EQ(trashLists, size_t(1));
}

// A plan's question that does not ask the bucket about packs still must not say Yes for a pack in trash/ once a policy is seen.
TEST(readers_a_plan_without_pack_questions_still_sees_a_pack_in_trash) {
    for (int held = 0; held < 2; ++held) {
        One o(held ? "readers_diff_held" : "readers_diff_free");
        o.w.policy();
        o.a.seePolicy();
        writeFile(o.a.root / "z.txt", randomBytes(5, 500));   // (the folder is not left empty)
        for (int i = 0; i < 3; ++i) o.a.sync();
        const int64_t then = allBatches(o.w.mem).back().timeMs;
        o.a.dev->hooks.clock = [then]() { return then + 60000; };
        fs::remove(o.a.root / "x.bin");
        for (int i = 0; i < 3; ++i) o.a.sync();
        if (held) o.w.toTrash(o.pack);
        History h(*o.a.dev);
        auto t = h.diffAsOf(then, "", false, nullptr);
        CHECK(t.ok());
        CHECK_EQ(t.value.bringBackFiles, uint64_t(1));
        CHECK_EQ(t.value.unavailableFiles, uint64_t(held ? 1 : 0));
    }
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

// The pack that holds the pieces now was found unreadable by an earlier look (a half-written object, say) and has been put right since:
// listing only the new packs would never read it again, so the retry reads every index.
TEST(readers_a_pull_retries_a_pack_that_was_unreadable_earlier) {
    World w("readers_pull_unreadable");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    w.policy();
    a.seePolicy();
    b.seePolicy();
    writeFile(a.root / "x.bin", randomBytes(41, 2000000));
    a.sync();
    b.sync();
    VersionId none;
    const std::vector<std::string> xs = packsOfVersion(w.mem, "x.bin", 2000000, &none);
    CHECK(!xs.empty());
    writeFile(a.root / "w.bin", randomBytes(41, 2000000));
    a.sync();
    const std::string key = xs[0];
    Bytes copy = w.mem.objects[key];
    w.mem.objects.erase(key);
    Fingerprint other{};
    other.fill(0x5b);
    const std::string fresh = packKeyOfName(other);
    w.mem.objects[fresh] = copy;
    DeviceReaderAccess::markUnreadable(*b.dev, fresh);
    b.sync();
    CHECK(readFile(b.root / "w.bin") == randomBytes(41, 2000000));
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
void trashIndexCase(bool sealed) {
    World w(sealed ? "readers_trashindex_sealed" : "readers_trashindex", sealed);
    Node a(w.base, "A", w.mem, w.crypto);
    const Bytes x = randomBytes(71, 3000000);
    writeFile(a.root / "x.bin", x);
    a.sync();
    w.policy();
    a.seePolicy();
    const std::vector<std::string> keys = w.mem.packKeys();
    CHECK_EQ(keys.size(), size_t(1));
    const std::string old = keys[0];
    auto e = readPackIndex(w.mem, old, w.dc());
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
        auto got = readPackIndex(w.mem, k, w.dc());
        CHECK(got.ok());
        for (const PackEntry &p : got.value) have.insert(p.fp);
    }
    CHECK(have == want);
}

TEST(readers_a_held_pending_pack_the_index_does_not_know_is_read_from_trash_before_it_is_cleared) { trashIndexCase(false); }
TEST(readers_the_sealed_index_and_intents_of_an_encrypted_drive_are_read_from_trash) { trashIndexCase(true); }

// The pack is in neither packs/ nor trash/: nothing can be healed from it, and that is said in the log instead of passing silently.
TEST(readers_a_held_pending_pack_unreadable_everywhere_is_logged) {
    World w("readers_trashindex_log");
    Node a(w.base, "A", w.mem);
    const Bytes x = randomBytes(72, 3000000);
    writeFile(a.root / "x.bin", x);
    a.sync();
    w.policy();
    a.seePolicy();
    const std::string old = w.mem.packKeys().at(0);
    writeFile(a.root / "y.bin", x);
    a.dev->hooks.stopAfterAppend = [&]() { return true; };
    CHECK(!a.dev->publish().ok());
    w.intentNaming({old});
    w.mem.objects.erase(old);   // taken, and no copy in trash/ either
    std::error_code ec;
    fs::remove(a.state / "cache" / "packs", ec);
    a.restart();
#ifndef _WIN32
    const fs::path logFile = w.base / "stderr.log";
    std::fflush(stderr);
    const int saved = dup(2);
    CHECK(std::freopen(logFile.string().c_str(), "w", stderr) != nullptr);
    (void)a.dev->open();
    std::fflush(stderr);
    dup2(saved, 2);
    close(saved);
    clearerr(stderr);
    const Bytes got = readFile(logFile);
    const std::string text(got.begin(), got.end());
    CHECK(text.find("after-check") != std::string::npos && text.find(old) != std::string::npos);
#else
    (void)a.dev->open();
#endif
}

// ---- the piece index

TEST(readers_adoptpack_takes_the_entries_once_and_keeps_bad_marks) {
    PieceIndex idx;
    Fingerprint f1{}, f2{};
    f1.fill(1);
    f2.fill(2);
    const std::vector<PackEntry> entries = {{f1, 0, 100}, {f2, 100, 50}};
    const std::string key = "packs/" + toHex(f1);
    idx.markUnreadable(key);
    CHECK_EQ(idx.unreadableCount(), size_t(1));
    idx.adoptPack(key, entries);
    CHECK_EQ(idx.unreadableCount(), size_t(0));   // no longer unreadable
    CHECK_EQ(idx.locations(f1).size(), size_t(1));
    CHECK_EQ(idx.piecesInPack(key).size(), size_t(2));
    idx.adoptPack(key, entries);                  // again: no duplicates
    CHECK_EQ(idx.locations(f1).size(), size_t(1));
    CHECK_EQ(idx.locations(f2).size(), size_t(1));
    CHECK_EQ(idx.piecesInPack(key).size(), size_t(2));
    CHECK(idx.markBad(f2, key));
    idx.adoptPack(key, entries);                  // a bad mark is not cleared by it
    CHECK(idx.isBad(f2, key));
    idx.adoptPack("packs/other", {});             // nothing readable in it: it is noted unreadable
    CHECK_EQ(idx.unreadableCount(), size_t(1));
}

