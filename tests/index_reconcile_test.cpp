// Online-only files, the index reconcile (design 8.1), L0 and U2: a Free the journal lost is found again from the reserved folder's index, so
// a freed file is never journaled as deleted, and never shown as an empty folder that Delete All would delete.
#include <filesystem>
#include <fstream>
#include <memory>
#include "check.h"
#include "device.h"
#include "drivestate.h"
#include "freedindex.h"
#include "memstore.h"
#include "platform.h"

namespace jd {
// Tests only: the snapshot's entries, the sweep queue, and L0.
struct DeviceIndexAccess {
    static bool hasEntry(Device &d, const std::string &p) { return d.snap_.files.count(p) != 0; }
    static size_t entries(Device &d) { return d.snap_.files.size(); }
    static size_t queued(Device &d) { return d.sweepFree_.size(); }
    static uint64_t l0(Device &d) { return d.l0_; }
};
}  // namespace jd

using namespace jd;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string &name) {
    fs::path p = fs::path(JD_TEST_TMP) / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p);
    return p;
}

void writeFile(const fs::path &p, const std::string &text) {
    static int counter = 0;
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        o << text;
    }
    setModifiedTime(p, 1700000000000LL + int64_t(++counter) * 1000 + 123);
}

std::string pinFirstLine(const fs::path &state) {
    std::ifstream in(state / "pin");
    std::string l;
    std::getline(in, l);
    return l;
}

struct Node {
    fs::path root, state;
    ObjectStore *store;
    bool folderChoice;
    std::unique_ptr<Device> dev;
    Node(const fs::path &base, ObjectStore &s, bool choice = false) : root(base / "folder"), state(base / "state"), store(&s), folderChoice(choice) {
        fs::create_directories(root);
        restart();
    }
    void restart() {
        Device::Options o;
        o.displayName = "A";
        o.reserveBytes = 1 << 20;
        o.folderChoice = folderChoice;
        dev.reset(new Device(*store, root, state, o));
    }
};

std::string key64() { std::string k; for (int i = 0; i < 32; ++i) k += "cd"; return k; }

// The lines the freeing writes for one path: F (the plan), M (the move), the newest one asked for.
void writeLines(const fs::path &data, const DeviceId &id, const std::string &path, const std::string &kinds) {
    std::vector<SpareLine> lines;
    int64_t at = 1700000100000;
    for (char k : kinds) {
        SpareLine l;
        l.kind = k;
        l.atMs = at += 1000;
        l.path = path;
        l.version.device = id;
        l.version.sequence = 1;
        l.spare = "s01020304-1.x";
        l.recipeKey = key64();
        l.size = 10;
        l.mtimeMs = 1700000000000;
        l.changeNs = 5;
        l.inode = 77;
        lines.push_back(l);
    }
    CHECK(appendFreedIndex(data, id, lines).ok());
}

size_t ownDeletes(ObjectStore &store, const DeviceId &id) {
    JournalReader reader(store);
    size_t n = 0;
    for (const Batch &b : reader.readAfter(id, 0).value)
        for (const Change &c : b.changes) n += c.kind == Change::Delete;
    return n;
}

// The paths of every Free record this computer's id wrote.
std::vector<std::string> ownFrees(ObjectStore &store, const DeviceId &id) {
    JournalReader reader(store);
    std::vector<std::string> out;
    for (const Batch &b : reader.readAfter(id, 0).value)
        for (const FreeRecord &f : b.freed) out.push_back(f.path);
    return out;
}

bool driveHas(ObjectStore &store, const std::string &path) {
    DriveState ds;
    JournalReader reader(store);
    for (const DeviceId &d : reader.devices().value)
        for (Batch &b : reader.readAfter(d, 0).value) ds.addBatch(std::move(b));
    return ds.state().files.count(path) != 0;
}

}  // namespace

// The Free batch is lost (it was never in the bucket): the snapshot is from before it, the index (in the data folder) is not.
TEST(index_reconcile_a_lost_free_is_not_a_delete_and_is_journaled_again) {
    const fs::path base = freshDir("index_reconcile_lost");
    MemStore mem;
    Node a(base, mem);
    writeFile(a.root / "x.txt", "the freed file\n");
    writeFile(a.root / "y.txt", "the other file\n");
    CHECK(a.dev->sync().ok());
    const DeviceId id = a.dev->id();
    a.dev.reset();
    writeLines(a.root, id, "x.txt", "FM");
    fs::remove(a.root / "x.txt");
    CHECK(pinFirstLine(a.state) == "JDPIN 1");  // (the state folder knows nothing of the feature: only the index does)
    a.restart();
    CHECK(a.dev->open().ok());
    CHECK(a.dev->oo());
    CHECK_EQ(pinFirstLine(a.state), std::string("JDPIN 2"));
    CHECK(!DeviceIndexAccess::hasEntry(*a.dev, "x.txt"));
    CHECK(DeviceIndexAccess::hasEntry(*a.dev, "y.txt"));
    CHECK_EQ(DeviceIndexAccess::queued(*a.dev), size_t(1));
    auto p = a.dev->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(ownDeletes(mem, id), size_t(0));
    CHECK_EQ(DeviceIndexAccess::queued(*a.dev), size_t(0));
    const std::vector<std::string> frees = ownFrees(mem, id);
    CHECK_EQ(frees.size(), size_t(1));
    CHECK(!frees.empty() && frees[0] == "x.txt");
    CHECK(driveHas(mem, "x.txt"));
    // A second rewind to the old snapshot is covered by the Free that is in the journal now; and by the index again.
    a.dev.reset();
    a.restart();
    CHECK(a.dev->publish().ok());
    CHECK_EQ(ownDeletes(mem, id), size_t(0));
}

TEST(index_reconcile_a_wholly_freed_folder_is_not_held_and_not_deleted) {
    const fs::path base = freshDir("index_reconcile_empty");
    MemStore mem;
    Node a(base, mem);
    writeFile(a.root / "docs/x.txt", "the only file\n");
    CHECK(a.dev->sync().ok());
    const DeviceId id = a.dev->id();
    a.dev.reset();
    writeLines(a.root, id, "docs/x.txt", "FM");
    fs::remove_all(a.root / "docs");
    a.restart();
    auto p = a.dev->publish();
    CHECK(p.ok());
    CHECK(!p.value.held);  // not "the folder is empty"
    CHECK_EQ(ownDeletes(mem, id), size_t(0));
    CHECK(driveHas(mem, "docs/x.txt"));
}

TEST(index_reconcile_only_a_freed_path_with_no_file_and_an_entry_is_swept) {
    const fs::path base = freshDir("index_reconcile_rules");
    MemStore mem;
    Node a(base, mem);
    for (const char *n : {"kept.txt", "back.txt", "cancelled.txt", "gone.txt", "removed.txt", "never.txt"}) writeFile(a.root / n, std::string(n) + "\n");
    writeFile(a.root / "other.txt", "other\n");
    CHECK(a.dev->sync().ok());
    const DeviceId id = a.dev->id();
    a.dev.reset();
    writeLines(a.root, id, "kept.txt", "FM");       // the file is still there: nothing to sweep
    writeLines(a.root, id, "back.txt", "FMH");      // newest line H: it came back, and the person deleted it: a delete
    writeLines(a.root, id, "cancelled.txt", "FC");  // newest line C: never freed
    writeLines(a.root, id, "removed.txt", "FMD");   // D: the spare was removed; the file is still freed
    writeLines(a.root, id, "gone.txt", "F");        // F only: crashed before or after the move
    fs::remove(a.root / "back.txt");
    fs::remove(a.root / "cancelled.txt");
    fs::remove(a.root / "removed.txt");
    fs::remove(a.root / "gone.txt");
    fs::remove(a.root / "never.txt");  // a path the index does not know: an ordinary delete
    a.restart();
    CHECK(a.dev->open().ok());
    CHECK_EQ(DeviceIndexAccess::queued(*a.dev), size_t(2));
    auto p = a.dev->publish();
    CHECK(p.ok());
    std::vector<std::string> frees = ownFrees(mem, id);
    CHECK_EQ(frees.size(), size_t(2));
    CHECK(driveHas(mem, "gone.txt") && driveHas(mem, "removed.txt"));
    CHECK(!driveHas(mem, "back.txt") && !driveHas(mem, "cancelled.txt") && !driveHas(mem, "never.txt"));
    CHECK_EQ(ownDeletes(mem, id), size_t(3));
}

TEST(index_reconcile_reads_the_index_of_a_retired_id) {
    const fs::path base = freshDir("index_reconcile_retired");
    MemStore mem;
    Node a(base, mem);
    writeFile(a.root / "x.txt", "freed\n");
    writeFile(a.root / "y.txt", "y\n");
    CHECK(a.dev->sync().ok());
    const DeviceId old = a.dev->id();
    a.dev.reset();
    writeLines(a.root, old, "x.txt", "FM");
    fs::remove(a.root / "x.txt");
    {  // the identity given up, as retireIdentity leaves the files
        const std::string hex = toHex(old) + "\n";
        std::ofstream o(a.state / "retired", std::ios::binary | std::ios::trunc);
        o << hex;
    }
    DeviceId fresh = old;  // the new identity is written (as retireIdentity does), not minted by open(): U2 would drop the snapshot and the entry with it
    fresh[0] ^= 0x5a;
    {
        std::ofstream o(a.state / "device", std::ios::binary | std::ios::trunc);
        o << "JDDEVICE 1\n" << toHex(fresh) << "\nA\n";
    }
    a.restart();
    CHECK(a.dev->open().ok());
    CHECK(a.dev->id() == fresh);
    CHECK(a.dev->oo());
    CHECK(!DeviceIndexAccess::hasEntry(*a.dev, "x.txt"));
    CHECK(DeviceIndexAccess::hasEntry(*a.dev, "y.txt"));
    CHECK_EQ(DeviceIndexAccess::queued(*a.dev), size_t(1));
    CHECK(a.dev->publish().ok());
    CHECK_EQ(ownDeletes(mem, a.dev->id()), size_t(0));
    // (the new id's first batch carries the sequence after the old snapshot's, so it is read by its highest sequence, not from 1)
    CHECK(JournalReader(mem).highestSequence(a.dev->id()).value > 0);
    CHECK_EQ(DeviceIndexAccess::queued(*a.dev), size_t(0));
    CHECK(driveHas(mem, "x.txt"));
}

TEST(index_reconcile_no_index_means_the_delete_goes_out_as_today) {
    const fs::path base = freshDir("index_reconcile_noindex");
    MemStore mem;
    Node a(base, mem);
    writeFile(a.root / "x.txt", "gone\n");
    writeFile(a.root / "y.txt", "y\n");
    CHECK(a.dev->sync().ok());
    const DeviceId id = a.dev->id();
    a.dev.reset();
    fs::remove(a.root / "x.txt");
    a.restart();
    CHECK(a.dev->open().ok());
    CHECK(!a.dev->oo());
    auto p = a.dev->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.deletesJournaled, uint64_t(1));
    CHECK(ownFrees(mem, id).empty());
}

// The own batch that held the Free is lost from the bucket while the cache still has it: the next write finds the cache wrong and drops cache
// and snapshot, the whole own journal is read again, and the reconcile still finds the freed file.
TEST(index_reconcile_after_the_last_batch_is_lost_from_the_bucket_and_the_cache_is_dropped) {
    const fs::path base = freshDir("index_reconcile_cache");
    MemStore mem;
    Node a(base, mem);
    writeFile(a.root / "x.txt", "freed\n");
    writeFile(a.root / "y.txt", "y\n");
    CHECK(a.dev->sync().ok());
    const DeviceId id = a.dev->id();
    a.dev.reset();
    writeLines(a.root, id, "x.txt", "FM");
    {  // the Free batch, written and then lost
        JournalReader reader(mem);
        auto got = reader.readAfter(id, 0);
        uint64_t lamport = 0;
        for (const Batch &b : got.value) lamport = std::max(lamport, b.lamport);
        JournalWriter w(mem, id, "A", got.value.back().sequence + 1, lamport);
        auto r = w.append({}, 1700000100000, {}, {FreeRecord{"x.txt"}});
        CHECK(r.ok());
    }
    fs::remove(a.root / "x.txt");
    a.restart();
    CHECK(a.dev->publish().ok());  // reads the Free batch into the cache
    a.dev.reset();
    {
        JournalReader reader(mem);
        auto got = reader.readAfter(id, 0);
        CHECK(!got.value.back().freed.empty());
        CHECK(mem.remove(journalKey(id, got.value.back().sequence)).ok());  // lost
    }
    writeFile(a.root / "z.txt", "a new file, so that the next publish writes\n");
    a.restart();
    for (int i = 0; i < 3; ++i) (void)a.dev->publish();  // the first refuses (the cache disagrees), the next ones read it all again
    CHECK_EQ(ownDeletes(mem, id), size_t(0));
    CHECK(driveHas(mem, "x.txt"));
    CHECK(!ownFrees(mem, id).empty());
}

// U2: the identity file is gone while the feature was used: the snapshot and the cache are dropped, so no entry can look like a deleted file.
TEST(index_reconcile_u2_a_lost_identity_drops_the_snapshot_and_the_cache) {
    const fs::path base = freshDir("index_reconcile_u2");
    MemStore mem;
    Node a(base, mem, true);
    writeFile(a.root / "x.txt", "x\n");
    writeFile(a.root / "y.txt", "y\n");
    FolderPolicy keep;
    CHECK(a.dev->setPolicy(keep).ok());
    CHECK(a.dev->sync().ok());
    CHECK(fs::exists(a.state / "snapshot") && fs::exists(a.state / "cache"));
    const DeviceId old = a.dev->id();
    a.dev.reset();
    fs::remove(a.state / "device");
    fs::remove(a.root / "x.txt");
    a.restart();
    CHECK(a.dev->open().ok());
    CHECK(a.dev->id() != old);
    CHECK_EQ(DeviceIndexAccess::entries(*a.dev), size_t(0));
    CHECK_EQ(DeviceIndexAccess::l0(*a.dev), uint64_t(0));
    auto p = a.dev->publish();
    CHECK(p.ok());
    CHECK_EQ(ownDeletes(mem, a.dev->id()), size_t(0));
    CHECK(driveHas(mem, "x.txt"));
}

// Without the feature a lost identity file keeps today's behavior: the snapshot stands.
TEST(index_reconcile_u2_does_not_run_without_the_feature) {
    const fs::path base = freshDir("index_reconcile_u2_off");
    MemStore mem;
    Node a(base, mem);
    writeFile(a.root / "x.txt", "x\n");
    CHECK(a.dev->sync().ok());
    a.dev.reset();
    fs::remove(a.state / "device");
    a.restart();
    CHECK(a.dev->open().ok());
    CHECK(DeviceIndexAccess::entries(*a.dev) != 0);
}

TEST(index_reconcile_l0_is_the_snapshots_last_sequence_and_zero_when_it_is_lost) {
    const fs::path base = freshDir("index_reconcile_l0");
    MemStore mem;
    Node a(base, mem);
    writeFile(a.root / "x.txt", "x\n");
    CHECK(a.dev->sync().ok());
    a.dev.reset();
    a.restart();
    CHECK(a.dev->open().ok());
    CHECK(DeviceIndexAccess::l0(*a.dev) != 0);
    a.dev.reset();
    fs::remove(a.state / "snapshot");
    a.restart();
    CHECK(a.dev->open().ok());
    CHECK_EQ(DeviceIndexAccess::l0(*a.dev), uint64_t(0));
}
