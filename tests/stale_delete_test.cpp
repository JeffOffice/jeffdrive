// A gone file whose snapshot entry was made from the journal, not from a look at the file, is never deleted (the entry is
// "unverified"): it is erased, and the next pull puts the file back if the drive has it.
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
#include "drivestate.h"
#include "memstore.h"
#include "platform.h"

namespace jd {
// Tests only: the entries of a device's snapshot.
struct DeviceStaleAccess {
    static Device::Entry *entry(Device &d, const std::string &p) {
        auto it = d.snap_.files.find(p);
        return it == d.snap_.files.end() ? nullptr : &it->second;
    }
    static Device::Entry *parked(Device &d, const std::string &p) {
        auto it = d.snap_.parked.find(p);
        return it == d.snap_.parked.end() ? nullptr : &it->second;
    }
    static void toParked(Device &d, const std::string &p) {
        d.snap_.parked[p] = d.snap_.files.at(p);
        d.snap_.files.erase(p);
    }
    static Status save(Device &d) { return d.saveSnapshot(); }
    static void load(Device &d) { d.loadSnapshot(); }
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
        if (!b.empty()) o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    setModifiedTime(p, 1700000000000LL + int64_t(++counter) * 1000 + 123);
}

Bytes readFile(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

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
    auto *entry(const std::string &p) { return DeviceStaleAccess::entry(*dev, p); }
};

struct World {
    fs::path base;
    MemStore mem;
    explicit World(const std::string &name) : base(freshDir(name)) {}
    ~World() {
        std::error_code ec;
        fs::remove_all(base, ec);
    }
};

std::vector<Batch> allBatches(ObjectStore &store) {
    std::vector<Batch> out;
    JournalReader reader(store);
    auto devs = reader.devices();
    CHECK(devs.ok());
    for (const DeviceId &d : devs.value) {
        auto got = reader.readAfter(d, 0);
        for (Batch &b : got.value) out.push_back(std::move(b));
    }
    return out;
}

size_t deletesIn(ObjectStore &store) {
    size_t n = 0;
    for (const Batch &b : allBatches(store))
        for (const Change &c : b.changes) n += c.kind == Change::Delete;
    return n;
}

std::set<std::string> driveFiles(ObjectStore &store) {
    DriveState ds;
    for (Batch &b : allBatches(store)) ds.addBatch(std::move(b));
    std::set<std::string> out;
    for (const auto &kv : ds.state().files) out.insert(kv.first);
    return out;
}

// The key of a computer's newest batch in the bucket.
std::string newestBatchKey(MemStore &mem, const DeviceId &d) {
    const std::string prefix = journalPrefix(d);
    std::string last;
    for (const auto &kv : mem.objects)
        if (kv.first.compare(0, prefix.size(), prefix) == 0) last = std::max(last, kv.first);
    return last;
}

std::set<std::string> filesOf(const fs::path &root) {
    std::set<std::string> out;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_regular_file()) out.insert(fs::relative(it->path(), root).generic_string());
    return out;
}

// A and B with three synced files.
struct Pair {
    World w;
    Node a, b;
    explicit Pair(const std::string &name) : w(name), a(w.base, "A", w.mem), b(w.base, "B", w.mem) {
        writeFile(a.root / "f1.txt", randomBytes(1, 900));
        writeFile(a.root / "f2.txt", randomBytes(2, 1100));
        writeFile(a.root / "f3.txt", randomBytes(3, 1300));
        a.sync();
        b.sync();
        a.sync();
    }
};

}  // namespace

// ---- a: the flag

TEST(stale_the_flag_is_saved_and_loaded_with_every_other_flag_bit_set_and_a_snapshot_without_it_loads_verified) {
    Pair p("stale_flag");
    Device &d = *p.a.dev;
    CHECK(p.a.entry("f1.txt") && !p.a.entry("f1.txt")->unverified);  // made from files that were seen
    auto *e = p.a.entry("f1.txt");
    e->executable = e->conflictCopy = e->unverified = true;
    DeviceStaleAccess::toParked(d, "f2.txt");  // the parked entries are saved the same way
    DeviceStaleAccess::parked(d, "f2.txt")->unverified = true;
    DeviceStaleAccess::parked(d, "f2.txt")->executable = true;
    CHECK(DeviceStaleAccess::save(d).ok());
    Bytes withFlag;
    {
        std::ifstream in(p.a.state / "snapshot", std::ios::binary);
        withFlag.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    p.a.restart();
    DeviceStaleAccess::load(*p.a.dev);
    e = p.a.entry("f1.txt");
    CHECK(e && e->unverified && e->executable && e->conflictCopy);
    CHECK(p.a.entry("f3.txt") && !p.a.entry("f3.txt")->unverified);
    auto *q = DeviceStaleAccess::parked(*p.a.dev, "f2.txt");
    CHECK(q && q->unverified && q->executable && !q->conflictCopy);
    // the same snapshot with the flag cleared differs in one byte, by the value 4 (bit 4 of the flags word)
    e->unverified = false;
    q->unverified = false;
    CHECK(DeviceStaleAccess::save(*p.a.dev).ok());
    Bytes without;
    {
        std::ifstream in(p.a.state / "snapshot", std::ios::binary);
        without.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    CHECK_EQ(without.size(), withFlag.size());
    size_t differing = 0;
    for (size_t i = 0; i < std::min(without.size(), withFlag.size()); ++i)
        if (without[i] != withFlag[i]) { ++differing; CHECK_EQ(int(withFlag[i] ^ without[i]), 4); }
    CHECK_EQ(differing, size_t(2));  // one entry in the files, one parked
    p.a.restart();
    DeviceStaleAccess::load(*p.a.dev);
    e = p.a.entry("f1.txt");
    CHECK(e && !e->unverified && e->executable && e->conflictCopy);  // a snapshot without the bit loads as verified
    q = DeviceStaleAccess::parked(*p.a.dev, "f2.txt");
    CHECK(q && !q->unverified && q->executable);
}

TEST(stale_a_scan_that_sees_the_file_clears_the_flag_whether_it_reads_it_or_trusts_it) {
    for (int trust = 0; trust < 2; ++trust) {
        World w(trust ? "stale_clear_trust" : "stale_clear_read");
        Node a(w.base, "A", w.mem);
        // entries stamped ten seconds after the files changed, so that the scan trusts them
        a.dev->hooks.clock = [] { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() + 10000; };
        writeFile(a.root / "f1.txt", randomBytes(1, 900));
        writeFile(a.root / "f2.txt", randomBytes(2, 900));
        a.sync();
        a.entry("f1.txt")->unverified = true;
        a.entry("f2.txt")->unverified = true;
        if (!trust) { a.entry("f1.txt")->recordedAtMs = 0; a.entry("f2.txt")->recordedAtMs = 0; }
        auto r = a.dev->publish();
        CHECK(r.ok());
        if (trust) CHECK_EQ(r.value.filesStored, uint64_t(0));  // never read: the trusted skip
        else CHECK_EQ(r.value.filesRechecked, uint64_t(2));      // read and compared: stamped
        CHECK(!a.entry("f1.txt")->unverified && !a.entry("f2.txt")->unverified);
        CHECK_EQ(r.value.batchesWritten, uint64_t(0));
    }
}

// ---- d: a flagged entry the scan did not see stays flagged

TEST(stale_a_flagged_entry_whose_path_is_blocked_left_out_or_behind_a_paused_scan_stays_flagged) {
    Pair p("stale_unseen");
    writeFile(p.a.root / "d/x.dat", randomBytes(7, 800));
    writeFile(p.a.root / "d/y.dat", randomBytes(6, 800));
    writeFile(p.a.root / "z.txt", randomBytes(8, 800));
    p.a.sync();
    p.b.sync();
    // blocked: the listing of "d" breaks off before x.dat, and y.dat is gone
    p.a.entry("d/y.dat")->unverified = true;
    fs::remove(p.a.root / "d/y.dat");
    p.a.dev->hooks.breakListing = [](const std::string &rel, size_t listed) { return rel == "d" && listed == 0; };
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    CHECK(p.a.entry("d/y.dat") && p.a.entry("d/y.dat")->unverified);
    p.a.dev->hooks.breakListing = nullptr;
    // paused: a new file named before z.txt is stored, the scan is asked to stop, and z.txt (gone) is never reached
    p.a.entry("z.txt")->unverified = true;
    fs::remove(p.a.root / "z.txt");
    writeFile(p.a.root / "a_new.txt", randomBytes(9, 700));
    p.a.dev->hooks.afterStore = [&](const std::string &) { p.a.dev->requestPause(); };
    r = p.a.dev->publish();
    CHECK(r.ok() && r.value.paused);
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    CHECK(p.a.entry("z.txt") && p.a.entry("z.txt")->unverified);
    p.a.dev->hooks.afterStore = nullptr;
    // left out: the entry is parked with its flag, and nothing is journaled
    p.a.entry("f1.txt")->unverified = true;
    fs::remove(p.a.root / "f1.txt");
    p.a.dev->setLeaveOut({"f1.*"});
    r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    CHECK(!p.a.entry("f1.txt") && DeviceStaleAccess::parked(*p.a.dev, "f1.txt") && DeviceStaleAccess::parked(*p.a.dev, "f1.txt")->unverified);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
}

// ---- b: a lost snapshot, a person's delete before the first publish

TEST(stale_after_a_lost_snapshot_a_delete_before_the_first_publish_journals_nothing_and_the_second_delete_sticks) {
    Pair p("stale_lost_snapshot");
    fs::remove(p.a.state / "snapshot");
    p.a.restart();  // the snapshot is rebuilt from the journal at the first publish
    fs::remove(p.a.root / "f2.txt");
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(r.value.batchesWritten, uint64_t(0));
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    CHECK(p.a.dev->pull().ok());
    CHECK(fs::exists(p.a.root / "f2.txt"));  // the drive still has it: it comes back once
    CHECK(readFile(p.a.root / "f2.txt") == randomBytes(2, 1100));
    p.b.sync();
    CHECK(fs::exists(p.b.root / "f2.txt"));
    // the person deletes it again: now it is a deletion, and it holds everywhere
    fs::remove(p.a.root / "f2.txt");
    r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.deletesJournaled, uint64_t(1));
    p.a.sync();
    p.b.sync();
    p.a.sync();
    CHECK_EQ(deletesIn(p.w.mem), size_t(1));
    CHECK(!fs::exists(p.a.root / "f2.txt") && !fs::exists(p.b.root / "f2.txt"));
    CHECK(filesOf(p.a.root) == filesOf(p.b.root));
}

// ---- c: the run-27 shape

TEST(stale_a_keep_journaled_before_a_power_cut_is_not_deleted_when_the_cache_is_lost_and_the_base_cannot_be_read) {
    World w("stale_run27");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "f.txt", randomBytes(1, 1000));
    a.sync();
    b.sync();
    const Bytes a1 = randomBytes(10, 1200), b1 = randomBytes(11, 1300), a2 = randomBytes(12, 1400);
    writeFile(a.root / "f.txt", a1);
    writeFile(b.root / "f.txt", b1);
    a.sync();
    b.sync();  // B's version is the conflict copy; A has not fetched it
    writeFile(a.root / "f.txt", a2);
    // A journals its edit and the keep of B's copy, and is killed before its cache write and its snapshot
    a.dev->hooks.stopBeforeCacheWrite = [] { return true; };
    CHECK(!a.dev->publish().ok());
    // the cache is lost, and B's batch (the base of the keep) cannot be read
    std::error_code ec;
    fs::remove_all(a.state / "cache", ec);
    const std::string key = newestBatchKey(w.mem, b.dev->id());
    CHECK(!key.empty());
    const Bytes held = w.mem.objects[key];
    w.mem.objects.erase(key);
    a.restart();
    auto p = a.dev->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(deletesIn(w.mem), size_t(0));
    // the batch can be read again: the copy is fetched
    w.mem.objects[key] = held;
    a.sync();
    b.sync();
    a.sync();
    CHECK(filesOf(a.root) == filesOf(b.root));
    size_t copies = 0;
    for (const std::string &f : filesOf(a.root))
        if (f.find(" (changed on ") != std::string::npos) {
            ++copies;
            CHECK(readFile(a.root / f) == b1);
        }
    CHECK_EQ(copies, size_t(1));
    CHECK(readFile(a.root / "f.txt") == a2);
}

// ---- e: amendment A1

TEST(stale_a_version_that_retire_rewrites_is_not_deleted_when_the_file_the_pull_removed_is_gone) {
    World w("stale_retire");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "f.txt", randomBytes(1, 1000));
    a.sync();
    b.sync();
    writeFile(a.root / "f.txt", randomBytes(2, 1200));  // P: A's put
    a.sync();
    b.sync();
    const std::string pKey = newestBatchKey(w.mem, a.dev->id());
    fs::remove(b.root / "f.txt");  // another computer deletes P
    b.sync();
    // A's pull removes the file, and the power is cut before the entry is erased
    a.dev->hooks.afterDiskChange = [](const std::string &path) { return path == "f.txt"; };
    CHECK(!a.dev->pull().ok());
    CHECK(!fs::exists(a.root / "f.txt"));
    // A's own journal is then found damaged at P
    w.mem.objects[pKey] = Bytes{1, 2, 3, 4};
    std::error_code ec;
    fs::remove_all(a.state / "cache", ec);  // the cache is lost, so the journal is read again from the bucket and the damage is found
    const DeviceId before = a.dev->id();
    a.restart();
    auto r = a.dev->publish();
    CHECK(r.ok());
    CHECK(!r.value.damagedJournalKeys.empty());
    CHECK(a.dev->id() != before);  // the identity was retired
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    // the only Delete there is B's
    CHECK_EQ(deletesIn(w.mem), size_t(1));
}

// ---- f: a rename in the rebuild window

TEST(stale_a_rename_in_the_rebuild_window_gives_both_files_and_no_delete_and_nothing_old_replaces_new) {
    Pair p("stale_rename");
    fs::remove(p.a.state / "snapshot");
    p.a.restart();
    fs::rename(p.a.root / "f1.txt", p.a.root / "g1.txt");
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(r.value.putsJournaled, uint64_t(1));
    p.a.sync();
    p.b.sync();
    p.a.sync();
    for (Node *n : {&p.a, &p.b}) {
        CHECK(fs::exists(n->root / "f1.txt") && fs::exists(n->root / "g1.txt"));
        CHECK(readFile(n->root / "f1.txt") == randomBytes(1, 900));
        CHECK(readFile(n->root / "g1.txt") == randomBytes(1, 900));
        CHECK_EQ(filesOf(n->root).size(), size_t(4));
    }
    CHECK_EQ(driveFiles(p.w.mem).size(), size_t(4));
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    // and the old name can be deleted afterwards
    fs::remove(p.a.root / "f1.txt");
    p.a.sync();
    p.b.sync();
    CHECK(!fs::exists(p.b.root / "f1.txt") && fs::exists(p.b.root / "g1.txt"));
}
