// Free records (journal version 4) in a computer's own state: fold() erases the entry of every freed path, by path, whatever version the
// snapshot holds, and a snapshot that is behind a Free batch is brought to it by the journal, so a freed file is never journaled as deleted.
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include "check.h"
#include "device.h"
#include "drivestate.h"
#include "memstore.h"
#include "platform.h"

namespace jd {
// Tests only: fold(), and the entries of a device's snapshot.
struct DeviceFoldAccess {
    using Snapshot = Device::Snapshot;
    using Entry = Device::Entry;
    static void fold(Snapshot &s, const Batch &b, bool replay = false) { Device::fold(s, b, replay); }
    static bool hasEntry(Device &d, const std::string &p) { return d.snap_.files.count(p) != 0; }
    static Status save(Device &d) { return d.saveSnapshot(); }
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

struct Node {
    fs::path root, state;
    ObjectStore *store;
    std::unique_ptr<Device> dev;
    Node(const fs::path &base, ObjectStore &s) : root(base / "folder"), state(base / "state"), store(&s) {
        fs::create_directories(root);
        restart();
    }
    void restart() {
        Device::Options o;
        o.displayName = "A";
        o.reserveBytes = 1 << 20;
        dev.reset(new Device(*store, root, state, o));
    }
};

// A Free-only batch in the bucket as this computer's next own batch.
void writeFreeBatch(ObjectStore &store, const DeviceId &id, const std::vector<std::string> &paths) {
    JournalReader reader(store);
    auto got = reader.readAfter(id, 0);
    CHECK(got.ok() && !got.value.empty());
    uint64_t lamport = 0;
    for (const Batch &b : got.value) lamport = std::max(lamport, b.lamport);
    JournalWriter w(store, id, "A", got.value.back().sequence + 1, lamport);
    std::vector<FreeRecord> freed;
    for (const std::string &p : paths) freed.push_back({p});
    auto r = w.append({}, 1700000100000, {}, freed);
    CHECK(r.ok());
}

size_t ownDeletes(ObjectStore &store, const DeviceId &id) {
    JournalReader reader(store);
    size_t n = 0;
    for (const Batch &b : reader.readAfter(id, 0).value)
        for (const Change &c : b.changes) n += c.kind == Change::Delete;
    return n;
}

DeviceFoldAccess::Entry entryAt(uint64_t seq) {
    DeviceFoldAccess::Entry e;
    e.version.sequence = seq;
    e.version.device[0] = 1;
    return e;
}

}  // namespace

TEST(free_fold_erases_the_entry_by_path_whatever_its_version_and_touches_nothing_else) {
    DeviceFoldAccess::Snapshot s;
    s.files["a"] = entryAt(1);   // an old version
    s.files["b"] = entryAt(9);   // a version newer than the batch
    s.files["c"] = entryAt(2);
    s.parked["p"] = entryAt(3);
    s.folders.insert("dir");
    s.dirs.insert("dir");
    s.lastSequence = 4;
    Batch b;
    b.version = 4;
    b.device[0] = 1;
    b.sequence = 5;
    b.lamport = 50;
    b.freed = {{"a"}, {"b"}, {"missing"}, {"a"}, {"p"}, {"dir"}};  // a path may repeat; a path with no entry is nothing; parked and folders are not files
    DeviceFoldAccess::fold(s, b, true);
    CHECK(!s.files.count("a") && !s.files.count("b"));
    CHECK(s.files.count("c") != 0);
    CHECK(s.parked.count("p") != 0);       // parked entries are untouched
    CHECK(s.folders.count("dir") != 0 && s.dirs.count("dir") != 0);
    CHECK_EQ(s.lastSequence, uint64_t(5));
    CHECK_EQ(s.lamport, uint64_t(50));
}

TEST(free_fold_records_apply_after_the_changes_of_the_same_batch) {
    DeviceFoldAccess::Snapshot s;
    Batch b;
    b.version = 4;
    b.device[0] = 1;
    b.sequence = 1;
    Change put;
    put.kind = Change::Put;
    put.path = "x";
    b.changes.push_back(put);
    b.freed = {{"x"}};
    DeviceFoldAccess::fold(s, b);
    CHECK(!s.files.count("x"));  // the put, then the Free
    // A batch without records folds as it did.
    Batch plain;
    plain.device[0] = 1;
    plain.sequence = 2;
    plain.changes.push_back(put);
    DeviceFoldAccess::fold(s, plain);
    CHECK(s.files.count("x") != 0);
}

TEST(free_fold_a_stale_snapshot_is_brought_to_the_free_and_the_freed_file_is_not_deleted) {
    const fs::path base = freshDir("free_fold_stale");
    MemStore mem;
    Node a(base, mem);
    writeFile(a.root / "x.txt", "the freed file\n");
    writeFile(a.root / "y.txt", "the other file\n");
    CHECK(a.dev->sync().ok());
    const DeviceId id = a.dev->id();
    CHECK(DeviceFoldAccess::hasEntry(*a.dev, "x.txt") && DeviceFoldAccess::hasEntry(*a.dev, "y.txt"));
    // The Free batch is in the bucket; the computer's snapshot (the verified entries of the last sync) was saved before it.
    writeFreeBatch(mem, id, {"x.txt"});
    a.restart();
    fs::remove(a.root / "x.txt");  // the bytes are gone from this disk: that is what a Free is for
    auto p = a.dev->publish();
    CHECK(p.ok());
    CHECK(!DeviceFoldAccess::hasEntry(*a.dev, "x.txt"));
    CHECK(DeviceFoldAccess::hasEntry(*a.dev, "y.txt"));
    CHECK_EQ(p.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(ownDeletes(mem, id), size_t(0));
    // The drive still holds the file: nothing was deleted from it.
    DriveState ds;
    JournalReader reader(mem);
    for (const DeviceId &d : reader.devices().value)
        for (Batch &b : reader.readAfter(d, 0).value) ds.addBatch(std::move(b));
    CHECK(ds.state().files.count("x.txt") != 0);
}

TEST(free_fold_the_cache_and_a_dropped_snapshot_reach_the_same_result) {
    const fs::path base = freshDir("free_fold_cache");
    MemStore mem;
    Node a(base, mem);
    writeFile(a.root / "x.txt", "freed\n");
    CHECK(a.dev->sync().ok());
    const DeviceId id = a.dev->id();
    writeFreeBatch(mem, id, {"x.txt"});
    fs::remove(a.root / "x.txt");
    a.restart();
    CHECK(a.dev->publish().ok());  // reads the Free batch (and keeps it in the cache)
    CHECK(!DeviceFoldAccess::hasEntry(*a.dev, "x.txt"));
    // Snapshot gone: the whole own journal is replayed from the cache; the put, then the Free.
    a.dev.reset();
    std::error_code ec;
    fs::remove(a.state / "snapshot", ec);
    a.restart();
    auto p = a.dev->publish();
    CHECK(p.ok());
    CHECK(!DeviceFoldAccess::hasEntry(*a.dev, "x.txt"));
    CHECK_EQ(ownDeletes(mem, id), size_t(0));
    // Cache and snapshot both gone: replayed from the bucket.
    a.dev.reset();
    fs::remove(a.state / "snapshot", ec);
    fs::remove_all(a.state / "cache", ec);
    a.restart();
    CHECK(a.dev->publish().ok());
    CHECK(!DeviceFoldAccess::hasEntry(*a.dev, "x.txt"));
    CHECK_EQ(ownDeletes(mem, id), size_t(0));
}
