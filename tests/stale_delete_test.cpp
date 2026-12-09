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
    static std::set<std::string> &folders(Device &d) { return d.snap_.folders; }
    static std::set<std::string> &unverifiedFolders(Device &d) { return d.snap_.unverifiedFolders; }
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

// Deletes with no base: a folder's removal (a file's Delete always names the version it replaces).
size_t folderDeletesIn(ObjectStore &store) {
    size_t n = 0;
    for (const Batch &b : allBatches(store))
        for (const Change &c : b.changes) n += c.kind == Change::Delete && c.base.none();
    return n;
}

std::set<std::string> driveFolders(ObjectStore &store) {
    DriveState ds;
    for (Batch &b : allBatches(store)) ds.addBatch(std::move(b));
    return ds.state().folders;
}

std::set<std::string> dirsOf(const fs::path &root) {
    std::set<std::string> out;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_directory()) out.insert(fs::relative(it->path(), root).generic_string());
    return out;
}

Bytes snapshotBytes(const fs::path &state) {
    std::ifstream in(state / "snapshot", std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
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
    writeFile(a.root / "zz-keep.txt", randomBytes(99, 100));  // (a folder that loses its last file is asked about)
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

// ---- g, h: rules 3 and 4 (a Delete names a version only if it is a current put head)

TEST(stale_a_delete_of_a_version_the_drive_has_replaced_is_not_journaled_and_the_newer_version_comes_back) {
    Pair p("stale_superseded");
    const Bytes newer = randomBytes(21, 1500);
    writeFile(p.b.root / "f1.txt", newer);  // B replaces f1: its put names A's version as the base
    p.b.sync();
    CHECK(p.a.entry("f1.txt") && !p.a.entry("f1.txt")->unverified);  // A's record is a verified one, and old
    fs::remove(p.a.root / "f1.txt");
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    CHECK(!p.a.entry("f1.txt"));
    CHECK(p.a.dev->pull().ok());
    CHECK(fs::exists(p.a.root / "f1.txt") && readFile(p.a.root / "f1.txt") == newer);
}

TEST(stale_a_delete_of_a_version_the_drive_does_not_know_is_not_journaled) {
    World w("stale_unknown");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem), c(w.base, "C", w.mem);
    writeFile(b.root / "v.txt", randomBytes(1, 1000));  // V, B's put
    b.sync();
    a.sync();
    c.sync();
    const std::string vKey = newestBatchKey(w.mem, b.dev->id());
    CHECK(!vKey.empty());
    writeFile(c.root / "v.txt", randomBytes(2, 1100));  // W, C's put, with V as its base
    c.sync();
    CHECK(a.entry("v.txt") && !a.entry("v.txt")->unverified && a.entry("v.txt")->version.device == b.dev->id());
    // B's batch of V cannot be read (the only batch of B's journal), and A's cache is lost so that the bucket is read again
    w.mem.objects[vKey] = Bytes{1, 2, 3, 4};
    std::error_code ec;
    fs::remove_all(a.state / "cache", ec);
    a.restart();
    fs::remove(a.root / "v.txt");
    auto r = a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(deletesIn(w.mem), size_t(0));
}

// ---- i: guards, passing before and after the change

TEST(stale_guard_a_persons_delete_of_a_head_a_conflict_copy_and_a_kept_copy_is_journaled_once_each) {
    {
        Pair p("stale_guard_head");
        fs::remove(p.a.root / "f1.txt");
        auto r = p.a.dev->publish();
        CHECK(r.ok());
        CHECK_EQ(r.value.deletesJournaled, uint64_t(1));
        p.a.sync();
        p.b.sync();
        CHECK(!fs::exists(p.b.root / "f1.txt"));
    }
    // a conflict copy: B's version, fetched by A (the entry's version belongs to the original path)
    World w("stale_guard_copy");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "f.txt", randomBytes(1, 1000));
    a.sync();
    b.sync();
    writeFile(a.root / "f.txt", randomBytes(10, 1200));
    writeFile(b.root / "f.txt", randomBytes(11, 1300));
    a.sync();
    b.sync();
    // B's edit lost: the copy is B's own file, renamed on B and published as a copy; A has not fetched it yet
    a.sync();
    std::string copy;
    for (const std::string &f : filesOf(a.root))
        if (f.find(" (changed on ") != std::string::npos) copy = f;
    CHECK(!copy.empty());
    CHECK(a.entry(copy) && a.entry(copy)->conflictCopy);
    fs::remove(a.root / copy);
    auto r = a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.deletesJournaled, uint64_t(1));
}

TEST(stale_guard_a_persons_delete_of_a_kept_copy_is_journaled) {
    World w("stale_guard_keep");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "f.txt", randomBytes(1, 1000));
    a.sync();
    b.sync();
    writeFile(a.root / "f.txt", randomBytes(10, 1200));
    writeFile(b.root / "f.txt", randomBytes(11, 1300));
    a.sync();
    b.sync();  // B's version is the conflict copy; A has not fetched it
    writeFile(a.root / "f.txt", randomBytes(12, 1400));
    a.sync();  // A edits again: its publish keeps B's copy (a put of its own at the copy's path), and the pull fetches it
    std::string copy;
    for (const std::string &f : filesOf(a.root))
        if (f.find(" (changed on ") != std::string::npos) copy = f;
    CHECK(!copy.empty());
    CHECK(a.entry(copy) && a.entry(copy)->version.device == a.dev->id());  // a keep: A's own put at the copy's path
    fs::remove(a.root / copy);
    auto r = a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.deletesJournaled, uint64_t(1));
}

TEST(stale_guard_a_persons_delete_of_a_same_bytes_twin_ends_with_the_file_gone_everywhere_after_at_most_two_deletions) {
    World w("stale_guard_twin");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    const Bytes same = randomBytes(5, 1000);
    writeFile(a.root / "t.txt", same);
    CHECK(b.dev->publish().ok());  // (B's first look at its folder ends its doubt: a computer in doubt does not put the drive's own bytes again)
    writeFile(b.root / "t.txt", same);
    // B stores its file; before B looks at the drive again, A publishes the same bytes: both puts are on the drive, neither
    // names the other
    bool aWent = false;
    b.dev->hooks.afterStore = [&](const std::string &) {
        if (aWent) return;
        aWent = true;
        CHECK(a.dev->publish().ok());
    };
    CHECK(b.dev->publish().ok());
    b.dev->hooks.afterStore = nullptr;
    a.sync();
    b.sync();
    a.sync();
    CHECK(fs::exists(a.root / "t.txt") && fs::exists(b.root / "t.txt"));
    {
        DriveState ds;
        for (Batch &bt : allBatches(w.mem)) ds.addBatch(std::move(bt));
        CHECK_EQ(ds.liveHeads("t.txt"), size_t(2));  // two puts of the same bytes: one of them is hidden
    }
    size_t deletions = 0;
    for (int round = 0; round < 4; ++round) {
        Node *who = nullptr;
        for (Node *n : {&a, &b})
            if (!who && !fs::exists(n->root / "t.txt")) continue;
            else if (!who) who = n;
        if (!who) break;  // gone from both
        fs::remove(who->root / "t.txt");  // a person deletes it where it still is
        ++deletions;
        for (int i = 0; i < 3; ++i) { a.sync(); b.sync(); }
    }
    CHECK(!fs::exists(a.root / "t.txt") && !fs::exists(b.root / "t.txt"));
    CHECK(deletions <= 2);
    std::printf("twin walk: %zu deletions by persons, %zu Deletes on the drive\n", deletions, deletesIn(w.mem));
}

// ---- j: (b-lite), the run-54 shape

TEST(stale_a_pull_stopped_after_removing_a_file_does_not_delete_it_when_the_superseder_is_unreadable_at_the_next_open) {
    Pair p("stale_blite_run54");
    fs::remove(p.b.root / "f1.txt");
    p.b.sync();  // B's Delete of f1 is the only batch of B's journal
    const std::string deleteKey = newestBatchKey(p.w.mem, p.b.dev->id());
    CHECK(!deleteKey.empty());
    // A's pull removes the file and is stopped before the entry is erased
    p.a.dev->hooks.afterDiskChange = [](const std::string &path) { return path == "f1.txt"; };
    CHECK(!p.a.dev->pull().ok());
    CHECK(!fs::exists(p.a.root / "f1.txt"));
    // At the next open B's Delete cannot be read (that is how the superseder is made unreadable: its object in the bucket is
    // overwritten with four bytes, and A's cache is lost so that the bucket is read again), so f1's version looks like a head
    p.w.mem.objects[deleteKey] = Bytes{1, 2, 3, 4};
    std::error_code ec;
    fs::remove_all(p.a.state / "cache", ec);
    p.a.restart();
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
}

// ---- k: (b-lite), the loop ending early

namespace {
// B deletes f1 and f2; A's pull ends early in the way `how` says; the one of the two it did not remove is the survivor.
// The deletion of the survivor that follows a new put of that path is journaled once, after the file came back once.
void earlyReturn(const std::string &how, bool survivorStaysFlagged) {
    Pair p("stale_early_" + how);
    Device::Options o;
    o.displayName = "A";
    o.reserveBytes = 1 << 20;
    o.saveEvery = 1;
    p.a.dev.reset(new Device(p.w.mem, p.a.root, p.a.state, o));
    fs::remove(p.b.root / "f1.txt");
    fs::remove(p.b.root / "f2.txt");
    p.b.sync();
    std::string first;  // the file the pull removes first
    Device &d = *p.a.dev;
    const std::string held = "f1.txt";
    if (how == "held") {
        d.hooks.moveAsideBusy = [&](const std::string &path) { return path == held; };
        d.hooks.busyPause = [](int) {};
    } else if (how == "changed") {
        writeFile(p.a.root / "f1.txt", randomBytes(77, 950));
    } else if (how == "pause") {
        d.hooks.afterDiskChange = [&](const std::string &path) { first = path; d.requestPause(); return false; };
    } else if (how == "error") {
        d.hooks.afterDiskChange = [&](const std::string &path) {
            first = path;
            std::error_code ec;
            fs::remove(p.a.state / "snapshot", ec);
            fs::create_directories(p.a.state / "snapshot" / "x", ec);  // the next save of the snapshot fails
            return false;
        };
    } else if (how == "stop") {
        d.hooks.afterDiskChange = [&](const std::string &path) { first = path; return true; };
    }
    auto r = d.pull();
    d.hooks.moveAsideBusy = nullptr;
    d.hooks.afterDiskChange = nullptr;
    if (how == "error") {
        CHECK(!r.ok());
        std::error_code ec;
        fs::remove_all(p.a.state / "snapshot", ec);
    }
    if (how == "stop") CHECK(!r.ok());
    if (how != "stop" && how != "error") CHECK(r.ok());
    const std::string survivor = (how == "held" || how == "changed") ? "f1.txt" : (first == "f1.txt" ? "f2.txt" : "f1.txt");
    CHECK(fs::exists(p.a.root / survivor));
    auto *e = p.a.entry(survivor);
    CHECK(e != nullptr);
    if (e) CHECK_EQ(e->unverified, survivorStaysFlagged);
    if (how == "stop") p.a.restart();  // killed: the snapshot on the disk is what is there
    // another computer puts the survivor's path again; the person deletes the survivor on A at once
    writeFile(p.b.root / survivor, randomBytes(88, 1234));
    p.b.sync();
    fs::remove(p.a.root / survivor);
    uint64_t deletes = 0;
    auto pub = p.a.dev->publish();
    CHECK(pub.ok());
    deletes += pub.value.deletesJournaled;
    CHECK_EQ(deletes, uint64_t(0));  // the old version was deleted by B already: nothing for A to journal
    CHECK(p.a.dev->pull().ok());
    CHECK(fs::exists(p.a.root / survivor) && readFile(p.a.root / survivor) == randomBytes(88, 1234));  // it came back once
    CHECK(p.a.entry(survivor) && !p.a.entry(survivor)->unverified);
    fs::remove(p.a.root / survivor);
    pub = p.a.dev->publish();
    CHECK(pub.ok());
    deletes += pub.value.deletesJournaled;
    CHECK_EQ(deletes, uint64_t(1));
    p.a.sync();
    p.b.sync();
    CHECK(!fs::exists(p.b.root / survivor));
}
}  // namespace

TEST(stale_blite_a_survivor_of_a_held_open_file_is_not_left_flagged) { earlyReturn("held", false); }
TEST(stale_blite_a_survivor_of_a_changed_file_is_not_left_flagged) { earlyReturn("changed", false); }
TEST(stale_blite_a_survivor_of_a_pause_is_not_left_flagged) { earlyReturn("pause", false); }
TEST(stale_blite_a_survivor_of_a_failed_snapshot_save_is_not_left_flagged) { earlyReturn("error", false); }
TEST(stale_blite_a_survivor_of_a_stopped_pull_stays_flagged_until_a_scan_and_no_delete_is_swallowed_for_good) { earlyReturn("stop", true); }

// ---- l: amendment A4

TEST(stale_a_flagged_keep_entry_whose_file_is_absent_is_fetched_by_the_next_pull_without_a_scan) {
    World w("stale_a4");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "f.txt", randomBytes(1, 1000));
    a.sync();
    b.sync();
    writeFile(a.root / "f.txt", randomBytes(10, 1200));
    writeFile(b.root / "f.txt", randomBytes(11, 1300));
    a.sync();
    b.sync();
    writeFile(a.root / "f.txt", randomBytes(12, 1400));
    a.sync();  // a keep of B's copy, fetched
    std::string copy;
    for (const std::string &f : filesOf(a.root))
        if (f.find(" (changed on ") != std::string::npos) copy = f;
    CHECK(!copy.empty());
    CHECK(a.entry(copy) && a.entry(copy)->version.device == a.dev->id());
    const Bytes held = readFile(a.root / copy);
    fs::remove(a.root / copy);
    a.entry(copy)->unverified = true;
    // the scan cannot reach the sweep: every listing breaks off
    a.dev->hooks.breakListing = [](const std::string &, size_t) { return true; };
    auto pub = a.dev->publish();
    CHECK(pub.ok());
    CHECK_EQ(pub.value.deletesJournaled, uint64_t(0));
    CHECK(a.entry(copy) && a.entry(copy)->unverified);  // still there and flagged: the sweep did not run
    a.dev->hooks.breakListing = nullptr;
    auto pr = a.dev->pull();
    CHECK(pr.ok());
    CHECK(fs::exists(a.root / copy) && readFile(a.root / copy) == held);
    CHECK(a.entry(copy) && !a.entry(copy)->unverified);
    CHECK_EQ(deletesIn(w.mem), size_t(0));
}

// ---- n..r: folder records (the same promise for folders: no folder deletion nobody made)

namespace {
const Bytes kX = randomBytes(31, 1500);

// A pull removes an empty folder and is cut off before the record is erased; another computer then makes the folder again
// (with a file in it, or as an empty folder with a record of its own); this computer restarts and publishes.
void folderCutOff(bool withFile) {
    World w(withFile ? "stale_folder_cut_file" : "stale_folder_cut_empty");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    fs::create_directories(a.root / "e");
    a.sync();
    b.sync();
    CHECK(fs::is_directory(b.root / "e"));
    fs::remove(b.root / "e");
    b.sync();  // B's deletion of e: the only folder Delete
    CHECK_EQ(folderDeletesIn(w.mem), size_t(1));
    a.dev->hooks.afterDiskChange = [](const std::string &path) { return path == "e"; };
    CHECK(!a.dev->pull().ok());  // the power cut: e is gone from the disk, its record is not erased
    a.dev->hooks.afterDiskChange = nullptr;
    CHECK(!fs::exists(a.root / "e"));
    Node c(w.base, "C", w.mem);  // another computer, which never knew e
    c.sync();
    if (withFile) writeFile(c.root / "e/x.txt", kX);
    else fs::create_directories(c.root / "e");
    c.sync();
    a.restart();
    auto r = a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(folderDeletesIn(w.mem), size_t(1));  // still B's alone
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    a.sync();
    b.sync();
    c.sync();
    a.sync();
    for (Node *n : {&a, &b, &c}) {
        CHECK(fs::is_directory(n->root / "e"));
        if (withFile) CHECK(fs::exists(n->root / "e/x.txt") && readFile(n->root / "e/x.txt") == kX);
    }
    CHECK(driveFolders(w.mem).count("e"));
    CHECK_EQ(folderDeletesIn(w.mem), size_t(1));
}

// The snapshot is lost and rebuilt from the journal after this computer's pull removed a folder another computer deleted, and
// another computer made the folder again meanwhile.
void folderRebuilt(bool withFile) {
    World w(withFile ? "stale_folder_rebuilt_file" : "stale_folder_rebuilt_empty");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    fs::create_directories(a.root / "e");
    a.sync();
    b.sync();
    fs::remove(b.root / "e");
    b.sync();
    a.sync();  // the pull removes e
    CHECK(!fs::exists(a.root / "e"));
    Node c(w.base, "C", w.mem);
    c.sync();
    if (withFile) writeFile(c.root / "e/x.txt", kX);
    else fs::create_directories(c.root / "e");
    c.sync();
    fs::remove(a.state / "snapshot");
    a.restart();
    auto r = a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(folderDeletesIn(w.mem), size_t(1));  // B's alone
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    a.sync();
    b.sync();
    c.sync();
    for (Node *n : {&a, &b, &c}) {
        CHECK(fs::is_directory(n->root / "e"));
        if (withFile) CHECK(fs::exists(n->root / "e/x.txt"));
    }
    CHECK(driveFolders(w.mem).count("e"));
}
}  // namespace

TEST(stale_n_a_pull_cut_off_after_removing_an_empty_folder_does_not_delete_the_folder_another_computer_made_with_a_file) { folderCutOff(true); }
TEST(stale_n_a_pull_cut_off_after_removing_an_empty_folder_does_not_delete_the_folder_another_computer_made_empty) { folderCutOff(false); }
TEST(stale_o_a_rebuilt_snapshot_does_not_delete_a_folder_the_computer_removed_and_another_made_with_a_file) { folderRebuilt(true); }
TEST(stale_o_a_rebuilt_snapshot_does_not_delete_a_folder_the_computer_removed_and_another_made_empty) { folderRebuilt(false); }

// ---- p: the review's B(3), a whole folder deleted right after a rebuild

TEST(stale_p_a_whole_folder_deleted_right_after_a_rebuild_journals_nothing_comes_back_everywhere_and_the_second_deletion_holds) {
    World w("stale_p");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    fs::create_directories(a.root / "d");
    a.sync();  // d has its own record
    writeFile(a.root / "d/a.txt", randomBytes(41, 1000));
    writeFile(a.root / "zz-keep.txt", randomBytes(99, 100));  // (a folder that loses its last file is asked about)
    writeFile(a.root / "d/b.txt", randomBytes(42, 1100));
    a.sync();
    b.sync();
    CHECK(DeviceStaleAccess::folders(*a.dev).count("d"));
    fs::remove(a.state / "snapshot");
    a.restart();  // rebuilt from the journal: the records of d and of both files are unverified
    fs::remove_all(a.root / "d");  // a person deletes the whole folder before any scan has seen it
    auto r = a.dev->publish();
    CHECK(r.ok());
    // nothing is journaled: no file Delete, no folder Delete, no batch
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(r.value.batchesWritten, uint64_t(0));
    CHECK_EQ(deletesIn(w.mem), size_t(0));
    CHECK_EQ(folderDeletesIn(w.mem), size_t(0));
    // the files and the folder come back to this computer; the other computer never lost them
    CHECK(a.dev->pull().ok());
    b.sync();
    Node c(w.base, "C", w.mem);
    c.sync();
    for (Node *n : {&a, &b, &c}) {
        CHECK(fs::exists(n->root / "d/a.txt") && readFile(n->root / "d/a.txt") == randomBytes(41, 1000));
        CHECK(fs::exists(n->root / "d/b.txt") && readFile(n->root / "d/b.txt") == randomBytes(42, 1100));
    }
    CHECK(dirsOf(a.root) == dirsOf(b.root) && dirsOf(b.root) == dirsOf(c.root));
    // the person deletes the folder again: now it is a deletion, of two files and of the folder, and it holds everywhere
    a.sync();
    fs::remove_all(a.root / "d");
    r = a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.deletesJournaled, uint64_t(2));  // the two files; the folder's is counted with the folder records
    CHECK_EQ(r.value.foldersJournaled, uint64_t(1));
    for (int i = 0; i < 2; ++i)
        for (Node *n : {&a, &b, &c}) n->sync();
    CHECK_EQ(deletesIn(w.mem), size_t(3));
    CHECK_EQ(folderDeletesIn(w.mem), size_t(1));
    for (Node *n : {&a, &b, &c}) CHECK(!fs::exists(n->root / "d"));
    CHECK(!driveFolders(w.mem).count("d"));
}

// ---- q: guards, passing before and after

TEST(stale_guard_a_person_removing_an_empty_folder_journals_one_folder_delete_and_it_goes_everywhere) {
    World w("stale_q1");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    fs::create_directories(a.root / "e");
    a.sync();
    b.sync();
    fs::remove(a.root / "e");
    auto r = a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.foldersJournaled, uint64_t(1));
    CHECK_EQ(folderDeletesIn(w.mem), size_t(1));
    b.sync();
    a.sync();
    CHECK(!fs::exists(a.root / "e") && !fs::exists(b.root / "e"));
    CHECK(!driveFolders(w.mem).count("e"));
}

TEST(stale_guard_a_person_removing_a_folder_with_files_journals_the_files_deletes_and_the_folders) {
    World w("stale_q2");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    fs::create_directories(a.root / "d");
    a.sync();
    writeFile(a.root / "d/a.txt", randomBytes(51, 1000));
    writeFile(a.root / "zz-keep.txt", randomBytes(99, 100));  // (a folder that loses its last file is asked about)
    writeFile(a.root / "d/b.txt", randomBytes(52, 1100));
    a.sync();
    b.sync();
    fs::remove_all(a.root / "d");
    auto r = a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.deletesJournaled, uint64_t(2));  // the two files; the folder's is counted with the folder records
    CHECK_EQ(r.value.foldersJournaled, uint64_t(1));
    CHECK_EQ(deletesIn(w.mem), size_t(3));
    CHECK_EQ(folderDeletesIn(w.mem), size_t(1));
    b.sync();
    a.sync();
    CHECK(!fs::exists(a.root / "d") && !fs::exists(b.root / "d"));
    CHECK(driveFolders(w.mem).empty());
}

TEST(stale_guard_a_person_renaming_a_folder_gives_the_new_folder_and_the_old_ones_deletion_everywhere) {
    World w("stale_q3");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    fs::create_directories(a.root / "e");
    fs::create_directories(a.root / "d");
    writeFile(a.root / "d/a.txt", randomBytes(61, 900));
    a.sync();
    b.sync();
    fs::rename(a.root / "e", a.root / "g");  // an empty folder
    fs::rename(a.root / "d", a.root / "h");  // a folder with a file
    auto r = a.dev->publish();
    CHECK(r.ok());
    a.sync();
    b.sync();
    a.sync();
    for (Node *n : {&a, &b}) {
        CHECK(fs::is_directory(n->root / "g") && fs::is_directory(n->root / "h"));
        CHECK(!fs::exists(n->root / "e") && !fs::exists(n->root / "d"));
        CHECK(fs::exists(n->root / "h/a.txt"));
    }
    CHECK(filesOf(a.root) == filesOf(b.root));
    const std::set<std::string> folders = driveFolders(w.mem);
    CHECK(folders.count("g") && folders.count("h") && !folders.count("e") && !folders.count("d"));
    CHECK_EQ(folderDeletesIn(w.mem), size_t(1));  // the empty folder e; d has no record of its own to retract
}

// ---- r: a snapshot written by the build before the folder flag

TEST(stale_r_a_snapshot_without_the_folder_flag_loads_with_every_folder_record_verified) {
    World w("stale_r");
    Node a(w.base, "A", w.mem);
    fs::create_directories(a.root / "e");
    fs::create_directories(a.root / "f");
    a.sync();
    CHECK(DeviceStaleAccess::folders(*a.dev).count("e"));
    CHECK(DeviceStaleAccess::unverifiedFolders(*a.dev).empty());
    CHECK(DeviceStaleAccess::save(*a.dev).ok());
    const Bytes before = snapshotBytes(a.state);  // with nothing flagged the bytes are the format of the build before the flag
    // flagged records add a trailing section; the same snapshot with the flag cleared is the old bytes again
    DeviceStaleAccess::unverifiedFolders(*a.dev).insert("f");
    CHECK(DeviceStaleAccess::save(*a.dev).ok());
    const Bytes with = snapshotBytes(a.state);
    CHECK(with.size() > before.size());
    CHECK(Bytes(with.begin(), with.begin() + std::ptrdiff_t(before.size())) == before);
    a.restart();
    DeviceStaleAccess::load(*a.dev);
    CHECK(DeviceStaleAccess::folders(*a.dev).count("e") && DeviceStaleAccess::folders(*a.dev).count("f"));
    CHECK(DeviceStaleAccess::unverifiedFolders(*a.dev) == std::set<std::string>{"f"});
    DeviceStaleAccess::unverifiedFolders(*a.dev).clear();
    CHECK(DeviceStaleAccess::save(*a.dev).ok());
    CHECK(snapshotBytes(a.state) == before);
    a.restart();
    DeviceStaleAccess::load(*a.dev);
    CHECK(DeviceStaleAccess::unverifiedFolders(*a.dev).empty());
    // verified: a person removing a folder is journaled
    fs::remove(a.root / "e");
    auto r = a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(folderDeletesIn(w.mem), size_t(1));
}

// ---- review fixes: s (folder emptied by the pull), t (saves), u (parked path), v (same bytes, new version)

// A pull removes the file the drive deleted, which empties the folder, then the folder; it is cut off before the record is
// erased. Another computer makes the folder again; this computer restarts and publishes.
TEST(stale_s_a_pull_that_empties_a_folder_in_step_one_and_is_cut_off_does_not_delete_the_folder_another_computer_made) {
    World w("stale_s");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    fs::create_directories(b.root / "e");
    b.sync();
    a.sync();  // A has a record for e
    CHECK(fs::is_directory(a.root / "e"));
    writeFile(b.root / "e/x.txt", kX);
    writeFile(b.root / "zz-keep.txt", randomBytes(99, 100));  // (a folder that loses its last file is asked about)
    b.sync();
    a.sync();
    CHECK(fs::exists(a.root / "e/x.txt"));
    fs::remove_all(b.root / "e");
    b.sync();  // B's deletions: the file and the folder
    const size_t folderDeletes = folderDeletesIn(w.mem);
    CHECK_EQ(folderDeletes, size_t(1));
    a.dev->hooks.afterDiskChange = [](const std::string &path) { return path == "e"; };
    CHECK(!a.dev->pull().ok());  // the power cut: x.txt and e are gone from the disk, e's record is not erased
    a.dev->hooks.afterDiskChange = nullptr;
    CHECK(!fs::exists(a.root / "e"));
    Node c(w.base, "C", w.mem);
    c.sync();
    fs::create_directories(c.root / "e");
    c.sync();
    a.restart();
    auto r = a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(folderDeletesIn(w.mem), folderDeletes);
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    for (int i = 0; i < 2; ++i)
        for (Node *n : {&a, &b, &c}) n->sync();
    for (Node *n : {&a, &b, &c}) CHECK(fs::is_directory(n->root / "e"));
    CHECK(driveFolders(w.mem).count("e"));
    CHECK_EQ(folderDeletesIn(w.mem), folderDeletes);
}

// A survivor that stays (a held-open file; a folder that cannot be removed) is saved flagged by the first pull, and the
// pulls after it do not save the snapshot again.
TEST(stale_t_a_held_open_survivor_costs_no_snapshot_save_on_the_second_and_third_pull) {
    Pair p("stale_t1");
    fs::remove(p.b.root / "f1.txt");
    p.b.sync();
    Device &d = *p.a.dev;
    int saves = 0;
    d.hooks.snapshotSaved = [&] { ++saves; };
    d.hooks.moveAsideBusy = [](const std::string &path) { return path == "f1.txt"; };
    d.hooks.busyPause = [](int) {};
    CHECK(d.pull().ok());
    CHECK(fs::exists(p.a.root / "f1.txt"));
    CHECK(saves >= 1);
    saves = 0;
    CHECK(d.pull().ok());
    CHECK_EQ(saves, 0);
    CHECK(d.pull().ok());
    CHECK_EQ(saves, 0);
    CHECK(fs::exists(p.a.root / "f1.txt"));
    CHECK(p.a.entry("f1.txt") && !p.a.entry("f1.txt")->unverified);
}

TEST(stale_t_a_folder_that_cannot_be_removed_costs_no_snapshot_save_on_the_second_and_third_pull) {
    World w("stale_t2");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    fs::create_directories(a.root / "d");
    a.sync();
    b.sync();
    fs::remove(b.root / "d");
    b.sync();
    Device &d = *a.dev;
    int saves = 0;
    d.hooks.snapshotSaved = [&] { ++saves; };
    d.hooks.removeFails = [](const std::string &path) { return path == "d" ? std::make_error_code(std::errc::permission_denied) : std::error_code(); };
    CHECK(d.pull().ok());
    CHECK(fs::is_directory(a.root / "d"));
    CHECK(saves >= 1);
    saves = 0;
    CHECK(d.pull().ok());
    CHECK_EQ(saves, 0);
    CHECK(d.pull().ok());
    CHECK_EQ(saves, 0);
    CHECK(DeviceStaleAccess::unverifiedFolders(d).empty());
    // once it can go, it goes
    d.hooks.removeFails = nullptr;
    CHECK(d.pull().ok());
    CHECK(!fs::exists(a.root / "d"));
}

// A path whose file is parked (put aside by a pull and not back yet) keeps its unverified entry: the pull does not drop it, so
// when the file returns it is the synced version, not a new file against the drive's head.
TEST(stale_u_a_parked_path_keeps_its_unverified_entry_and_the_returned_file_makes_no_put_and_no_conflict_copy) {
    World w("stale_u");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    const Bytes v1 = randomBytes(91, 1000), v2 = randomBytes(92, 1200);
    writeFile(a.root / "f.txt", v1);
    a.sync();
    b.sync();
    writeFile(b.root / "f.txt", v2);
    b.sync();
    auto putsInDrive = [&] {
        size_t n = 0;
        for (const Batch &bt : allBatches(w.mem))
            for (const Change &c : bt.changes) n += c.kind == Change::Put;
        return n;
    };
    const size_t puts = putsInDrive();
    // a pull stopped after moving the file aside, and another program holds the name when this computer starts again
    a.entry("f.txt")->unverified = true;
    CHECK(DeviceStaleAccess::save(*a.dev).ok());
    const std::string id8 = toHex(a.dev->id()).substr(0, 8);
    fs::rename(a.root / "f.txt", a.root / (".jd-" + id8 + "-1.jdq.f.txt"));
    a.restart();
    a.dev->hooks.probeHold = [](const std::string &) { return Hold::Open; };
    a.dev->hooks.moveAsideBusy = [](const std::string &) { return true; };
    a.dev->hooks.busyPause = [](int) {};
    CHECK(a.dev->pull().ok());
    CHECK(!fs::exists(a.root / "f.txt"));
    CHECK(a.entry("f.txt") != nullptr);  // kept: the path is parked, not gone
    a.dev->hooks.probeHold = nullptr;
    a.dev->hooks.moveAsideBusy = nullptr;
    a.sync();
    a.sync();
    CHECK_EQ(putsInDrive(), puts);  // A put nothing
    for (const std::string &f : filesOf(a.root)) CHECK(f.find("(changed on") == std::string::npos);
    CHECK(filesOf(a.root) == std::set<std::string>({"f.txt"}));
    CHECK(readFile(a.root / "f.txt") == v2);
}

// "Same bytes, new version": the record changes only, and the file there was looked at, so one deletion by the person is one Delete.
TEST(stale_v_a_same_bytes_new_version_adopt_leaves_the_entry_verified_and_one_deletion_journals_one_delete) {
    World w("stale_v");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    const Bytes v1 = randomBytes(95, 1500);
    writeFile(a.root / "f.txt", v1);
    writeFile(a.root / "zz-keep.txt", randomBytes(99, 100));  // (a folder that loses its last file is asked about)
    a.sync();
    b.sync();
    a.entry("f.txt")->unverified = true;
    const VersionId driveVersion = a.entry("f.txt")->version;
    a.entry("f.txt")->version.sequence += 1000;  // this computer's record names another version of the same bytes
    const VersionId before = a.entry("f.txt")->version;
    CHECK(a.dev->pull().ok());
    CHECK(a.entry("f.txt") != nullptr && a.entry("f.txt")->version == driveVersion && driveVersion != before);
    CHECK(!a.entry("f.txt")->unverified);
    fs::remove(a.root / "f.txt");
    auto r = a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.deletesJournaled, uint64_t(1));
    CHECK_EQ(deletesIn(w.mem), size_t(1));
}

// A folder's removal (a Delete with no base) retracts the folder's record only. A folder that a file replaced is retracted after
// the file is already recorded: the file's record stays, so the unchanged file is not put again as new.
TEST(stale_a_folder_retraction_met_by_a_file_at_the_same_path_leaves_the_files_record) {
    World w("stale_retract_file");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "a.txt", randomBytes(1, 800));
    writeFile(a.root / "b.txt", randomBytes(2, 900));
    writeFile(a.root / "sub/c.txt", randomBytes(3, 1000));
    fs::create_directories(a.root / "d1");
    a.sync();
    b.sync();
    CHECK(fs::is_directory(b.root / "d1"));
    fs::remove_all(a.root / "d1");
    writeFile(a.root / "d1", randomBytes(77, 1500));
    // the listing breaks after d1 (before "sub"): the file is put, and the folder's retraction waits for a whole look
    a.dev->hooks.breakListing = [](const std::string &rel, size_t listed) { return rel.empty() && listed == 3; };
    CHECK(a.dev->publish().ok());
    a.dev->hooks.breakListing = nullptr;
    writeFile(b.root / "d1/e.bin", randomBytes(5, 900));
    CHECK(b.dev->publish().ok());
    for (int round = 0; round < 3; ++round) CHECK(a.dev->publish().ok());
    size_t filePuts = 0;
    for (const Batch &bt : allBatches(w.mem))
        for (const Change &c : bt.changes) filePuts += c.kind == Change::Put && c.path == "d1";
    CHECK_EQ(filePuts, size_t(1));  // the file is journaled once
}
