// An empty folder is not a deletion. When the folder holds no file anywhere under it and the snapshot records files, the disk is
// probably away and an empty folder stands in its place: no publish journals a Delete, and the person is asked. These tests cover
// the engine's part: when a walk holds, when the hold ends, and the person's Delete All (one durable record, used once).
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include "check.h"
#include "device.h"
#include "drivestate.h"
#include "history.h"
#include "memstore.h"
#include "platform.h"

namespace jd {
// Tests only: the entries of a device's snapshot.
struct DeviceEmptyAccess {
    static Device::Entry *entry(Device &d, const std::string &p) {
        auto it = d.snap_.files.find(p);
        return it == d.snap_.files.end() ? nullptr : &it->second;
    }
    static size_t recorded(Device &d) { return d.snap_.files.size(); }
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
    size_t perBatch = 0;
    Node(const fs::path &base, const std::string &name, ObjectStore &s) : root(base / name / "folder"), state(base / name / "state"), store(&s) {
        fs::create_directories(root);
        restart();
    }
    void restart() {
        Device::Options o;
        o.displayName = root.parent_path().filename().string();
        o.reserveBytes = 1 << 20;
        if (perBatch) o.changesPerBatch = perBatch;
        dev.reset(new Device(*store, root, state, o));
    }
    void sync() { CHECK(dev->sync().ok()); }
    auto *entry(const std::string &p) { return DeviceEmptyAccess::entry(*dev, p); }
    bool recordFile() const { return fs::exists(state / "delete-all"); }
    bool holdFile() const { return fs::exists(state / "hold"); }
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
        for (const Change &c : b.changes) n += c.kind == Change::Delete && !c.base.none();
    return n;
}

size_t changesIn(ObjectStore &store) {
    size_t n = 0;
    for (const Batch &b : allBatches(store)) n += b.changes.size();
    return n;
}

size_t driveFolders(ObjectStore &store) {
    DriveState ds;
    for (Batch &b : allBatches(store)) ds.addBatch(std::move(b));
    return ds.state().folders.size();
}

size_t driveFiles(ObjectStore &store) {
    DriveState ds;
    for (Batch &b : allBatches(store)) ds.addBatch(std::move(b));
    return ds.state().files.size();
}

std::set<std::string> filesOf(const fs::path &root) {
    std::set<std::string> out;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_regular_file()) out.insert(fs::relative(it->path(), root).generic_string());
    return out;
}

const char *const kNames[] = {"a.txt", "b.txt", "sub/c.txt"};

// Node A with three synced files (one in a folder), and node B that has them too.
struct Pair {
    World w;
    Node a, b;
    explicit Pair(const std::string &name, size_t perBatch = 0) : w(name), a(w.base, "A", w.mem), b(w.base, "B", w.mem) {
        a.perBatch = perBatch;
        a.restart();
        uint64_t seed = 1;
        for (const char *n : kNames) writeFile(a.root / n, randomBytes(seed++, 700 + 100 * seed));
        a.sync();
        b.sync();
        a.sync();
    }
    // The disk goes away: its files are not there, an empty folder is.
    void unplug() {
        for (const char *n : kNames) fs::remove(a.root / n);
        fs::remove(a.root / "sub");
    }
    void plugIn() {
        uint64_t seed = 1;
        for (const char *n : kNames) writeFile(a.root / n, randomBytes(seed++, 700 + 100 * seed));
    }
};

Bytes snapshotBytes(const Node &n) { return readFile(n.state / "snapshot"); }

}  // namespace

// ---- S1: the engine's guard

TEST(empty_an_emptied_folder_journals_no_delete_and_says_held) {
    Pair p("empty_s1_basic");
    const size_t before = changesIn(p.w.mem);
    p.unplug();
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(r.value.held);
    CHECK_EQ(r.value.heldFiles, uint64_t(3));
    CHECK(p.a.dev->held());
    CHECK_EQ(r.value.batchesWritten, uint64_t(0));
    CHECK_EQ(changesIn(p.w.mem), before);
    CHECK_EQ(driveFiles(p.w.mem), size_t(3));
    CHECK_EQ(p.a.dev->knownFileCount(), uint64_t(3));
}

// The disk is away at a restart: the snapshot is not loaded until the first publish opens the device, and the count read before
// that would be zero. The engine asks after it has loaded it.
TEST(empty_a_restart_with_the_disk_away_journals_no_delete) {
    Pair p("empty_s1_reboot");
    p.unplug();
    p.a.restart();
    CHECK(!p.a.dev->held());
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(r.value.held);
    CHECK_EQ(r.value.heldFiles, uint64_t(3));
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    CHECK_EQ(driveFiles(p.w.mem), size_t(3));
}

// The disk goes away in the middle of the walk: the folder was listed, then each file reads as gone.
TEST(empty_a_disk_lost_in_the_middle_of_a_walk_journals_no_delete) {
    for (size_t at = 0; at < 3; ++at) {  // lost before the first file, after one, after two
        Pair p("empty_s1_midwalk_" + std::to_string(at));
        writeFile(p.a.root / "a.txt", randomBytes(77, 500));  // a change to keep the walk busy
        p.a.dev->hooks.breakListing = [&](const std::string &rel, size_t listed) {
            if (rel.empty() && listed == at) p.unplug();
            return false;
        };
        auto r = p.a.dev->publish();
        CHECK(r.ok());
        CHECK(r.value.held);
        CHECK_EQ(r.value.heldFiles, uint64_t(3));
        CHECK_EQ(deletesIn(p.w.mem), size_t(0));
        CHECK_EQ(driveFiles(p.w.mem), size_t(3));
        p.a.dev->hooks.breakListing = nullptr;
    }
}

// Files lost after the walk has read them all: the last look before the Deletes go out finds nothing.
TEST(empty_a_disk_lost_after_the_walk_is_caught_by_the_last_look) {
    Pair p("empty_s1_lastlook");
    fs::remove(p.a.root / "b.txt");  // a real deletion by the person is in this walk too
    p.a.dev->hooks.stopAfterPacks = [&] {
        p.unplug();
        return false;
    };
    writeFile(p.a.root / "a.txt", randomBytes(78, 600));  // a put, so the walk packs something
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    CHECK_EQ(driveFiles(p.w.mem), size_t(3));
}

TEST(empty_a_held_walk_saves_nothing) {
    Pair p("empty_s1_nosave");
    const Bytes snap = snapshotBytes(p.a);
    p.unplug();
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK(snapshotBytes(p.a) == snap);
    CHECK_EQ(DeviceEmptyAccess::recorded(*p.a.dev), size_t(3));
}

TEST(empty_one_new_file_while_held_does_not_end_the_hold) {
    Pair p("empty_s1_unknown");
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    writeFile(p.a.root / "new.txt", randomBytes(90, 400));
    const size_t before = changesIn(p.w.mem);
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(r.value.held);
    CHECK_EQ(r.value.heldFiles, uint64_t(3));
    CHECK_EQ(changesIn(p.w.mem), before);  // the new file is not put, and nothing is deleted
    // A new file in a new folder, and a file where the recorded folder was, are no recorded path either.
    writeFile(p.a.root / "other/deep/er.txt", randomBytes(91, 400));
    CHECK(p.a.dev->publish().value.held);
    CHECK_EQ(changesIn(p.w.mem), before);
}

TEST(empty_a_recorded_file_back_ends_the_hold_and_the_others_are_deleted_only_if_absent) {
    // All of them back: nothing is deleted.
    {
        Pair p("empty_s1_allback");
        p.unplug();
        CHECK(p.a.dev->publish().value.held);
        p.plugIn();
        auto r = p.a.dev->publish();
        CHECK(r.ok());
        CHECK(!r.value.held);
        CHECK(!p.a.dev->held());
        CHECK_EQ(deletesIn(p.w.mem), size_t(0));
        CHECK_EQ(driveFiles(p.w.mem), size_t(3));
        CHECK_EQ(filesOf(p.a.root).size(), size_t(3));
    }
    // One back (the others stay absent, as the person's own choice or a slow disk): the hold ends, and the file that is there is
    // never deleted.
    {
        Pair p("empty_s1_oneback");
        p.unplug();
        CHECK(p.a.dev->publish().value.held);
        writeFile(p.a.root / "a.txt", randomBytes(1, 800));  // the very bytes it had
        auto r = p.a.dev->publish();
        CHECK(r.ok());
        CHECK(!r.value.held);
        CHECK(fs::exists(p.a.root / "a.txt"));
        for (const Batch &b : allBatches(p.w.mem))
            for (const Change &c : b.changes) CHECK(!(c.kind == Change::Delete && c.path == "a.txt"));
    }
}

TEST(empty_a_folder_with_only_folders_in_it_is_empty) {
    Pair p("empty_s1_lostfound");
    p.unplug();
    fs::create_directories(p.a.root / "lost+found");
    fs::create_directories(p.a.root / "sub" / "empty");
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
}

TEST(empty_the_programs_own_names_are_no_files) {
    Pair p("empty_s1_jdnames");
    p.unplug();
    writeFile(p.a.root / ".jd-tmp-1", randomBytes(3, 100));
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
}

TEST(empty_a_folder_that_held_one_file_is_held) {
    World w("empty_s1_one");
    Node a(w.base, "A", w.mem);
    writeFile(a.root / "only.txt", randomBytes(5, 300));
    a.sync();
    fs::remove(a.root / "only.txt");
    auto r = a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK_EQ(r.value.heldFiles, uint64_t(1));
    CHECK_EQ(deletesIn(w.mem), size_t(0));
}

TEST(empty_a_folder_that_only_ever_had_no_file_is_never_held) {
    World w("empty_s1_zero");
    Node a(w.base, "A", w.mem);
    for (int i = 0; i < 2; ++i) {
        auto r = a.dev->publish();
        CHECK(r.ok());
        CHECK(!r.value.held);
    }
    // A folder made and removed is today's behavior: its record goes out. No file was ever recorded.
    fs::create_directories(a.root / "d");
    CHECK(a.dev->publish().ok());
    fs::remove(a.root / "d");
    auto r = a.dev->publish();
    CHECK(r.ok());
    CHECK(!r.value.held);
}

// A listing that fails is unknown: not an empty folder, and no Delete either.
TEST(empty_a_listing_that_fails_is_not_empty_and_deletes_nothing) {
    Pair p("empty_s1_error");
    p.unplug();
    writeFile(p.a.root / "x.txt", randomBytes(4, 100));
    const fs::path x = p.a.root / "x.txt";
    setFactsFault([&](const fs::path &q) { return q == x; });  // the system will not say what x.txt is
    auto r = p.a.dev->publish();
    setFactsFault({});
    CHECK(!r.ok());  // not known: nothing goes out, and it is tried again
    CHECK(!r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    CHECK_EQ(driveFiles(p.w.mem), size_t(3));
    // A folder that cannot be listed under it: its files are not "no file".
    fs::remove(x);
    CHECK(p.a.dev->publish().value.held);
}

// What a Delete All would not delete is not counted, and a folder where nothing could be deleted is not held.
TEST(empty_files_no_walk_would_delete_are_not_counted) {
    Pair p("empty_s1_unverified");
    p.b.sync();
    p.unplug();
    // Another computer replaced one file: the record is a stale version, no deletion by a person.
    writeFile(p.b.root / "a.txt", randomBytes(60, 650));
    p.b.sync();
    p.a.restart();
    CHECK(p.a.dev->open().ok());
    CHECK(p.a.dev->poll().ok());
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK_EQ(r.value.heldFiles, uint64_t(2));
}

TEST(empty_a_restore_is_refused_while_held) {
    Pair p("empty_s1_restore");
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    HistoryOptions ho;
    History h(*p.a.dev, ho);
    auto o = h.restoreDeleted("a.txt");
    CHECK(o.result == RestoreResult::Failed);
    CHECK(o.detail.find("This folder is empty") == 0);
    CHECK(filesOf(p.a.root).empty());
    CHECK(!fs::exists(p.a.root / "a.txt"));
}

// ---- S2: Delete All

TEST(empty_delete_all_deletes_exactly_the_recorded_files_once) {
    Pair p("empty_s2_once");
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    CHECK(!p.a.recordFile());
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    CHECK(p.a.recordFile());
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(!r.value.held);
    CHECK_EQ(r.value.deletesJournaled, uint64_t(3));
    CHECK_EQ(deletesIn(p.w.mem), size_t(3));
    CHECK_EQ(driveFiles(p.w.mem), size_t(0));
    CHECK(!p.a.recordFile());
    CHECK(!p.a.dev->held());
    CHECK_EQ(DeviceEmptyAccess::recorded(*p.a.dev), size_t(0));
    // Once: the next publish has nothing to say, and a file made later is an ordinary new file.
    r = p.a.dev->publish();
    CHECK(r.ok() && !r.value.held);
    CHECK_EQ(r.value.batchesWritten, uint64_t(0));
    writeFile(p.a.root / "later.txt", randomBytes(8, 200));
    r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.putsJournaled, uint64_t(1));
    CHECK_EQ(deletesIn(p.w.mem), size_t(3));
    // The other computer follows.
    CHECK(p.b.dev->pull().ok());
    CHECK(!fs::exists(p.b.root / "a.txt"));
    CHECK(fs::exists(p.b.root / "later.txt"));
}

TEST(empty_a_click_with_no_hold_does_nothing) {
    Pair p("empty_s2_nohold");
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    CHECK(!p.a.recordFile());
    p.unplug();
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);  // a click before the hold left nothing behind to use
}

TEST(empty_delete_all_is_discarded_when_a_recorded_file_is_back) {
    Pair p("empty_s2_back");
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    p.plugIn();
    auto r = p.a.dev->publish();
    CHECK(r.ok() && !r.value.held);
    CHECK(!p.a.recordFile());
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    // The disk goes away again: asked again, the old choice does not apply.
    p.unplug();
    r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
}

TEST(empty_delete_all_applies_only_while_the_walk_still_finds_no_file) {
    Pair p("empty_s2_walk");
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    // A file the walk finds, put back by the person's other program: a recorded one, so the hold ends and nothing is deleted.
    writeFile(p.a.root / "b.txt", randomBytes(2, 900));
    auto r = p.a.dev->publish();
    CHECK(r.ok() && !r.value.held);
    CHECK(!p.a.recordFile());
    CHECK(fs::exists(p.a.root / "b.txt"));
    for (const Batch &b : allBatches(p.w.mem))
        for (const Change &c : b.changes) CHECK(!(c.kind == Change::Delete && c.path == "b.txt"));
}

// A record from an earlier hold is no answer to a later one.
TEST(empty_a_record_older_than_the_hold_is_discarded) {
    Pair p("empty_s2_old");
    int64_t now = 1000000;
    p.a.dev->hooks.clock = [&] { return now; };
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    // The disk is back for a moment (and the walk discards the record), then away again: a new hold.
    p.plugIn();
    CHECK(p.a.dev->publish().ok());
    CHECK(!p.a.recordFile());
    now += 5000;
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    // A record that somehow stayed and is older than this hold.
    std::ofstream(p.a.state / "delete-all") << "JDDELETEALL1 3 " << (now - 3000) << "\n";
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK(!p.a.recordFile());
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
}

// A kill between every pair of steps: the click's record, the packs, each batch, the snapshot, the removal of the record.
TEST(empty_delete_all_survives_a_stop_at_every_step_and_deletes_once) {
    enum Where { AfterClick, AfterPacks, AfterFirstBatch, BeforeSnapshot, BeforeRemoval, Steps };
    for (int where = 0; where < Steps; ++where) {
        Pair p("empty_s2_kill_" + std::to_string(where), 1);  // one change to a batch: three batches
        p.unplug();
        CHECK(p.a.dev->publish().value.held);
        CHECK(p.a.dev->recordDeleteAll(3).ok());
        if (where == AfterClick) {
            p.a.restart();  // killed after the click, before any publish
        } else {
            if (where == AfterPacks) p.a.dev->hooks.stopAfterPacks = [] { return true; };
            if (where == AfterFirstBatch) p.a.dev->hooks.stopAfterBatch = [](size_t n) { return n >= 1; };
            if (where == BeforeSnapshot) p.a.dev->hooks.stopBeforeSnapshot = [] { return true; };
            if (where == BeforeRemoval) p.a.dev->hooks.stopBeforeDeleteAllRemoval = [] { return true; };
            CHECK(!p.a.dev->publish().ok());
            CHECK(p.a.recordFile());  // not used up: the publish did not end
            p.a.restart();
        }
        auto r = p.a.dev->publish();
        CHECK(r.ok());
        CHECK(!r.value.held);
        CHECK(!p.a.recordFile());
        CHECK_EQ(deletesIn(p.w.mem), size_t(3));  // each recorded file once, whatever was stopped
        CHECK_EQ(driveFiles(p.w.mem), size_t(0));
        CHECK_EQ(DeviceEmptyAccess::recorded(*p.a.dev), size_t(0));
        // Used up: files recorded again and gone again are asked about again.
        writeFile(p.a.root / "n.txt", randomBytes(9, 300));
        CHECK(p.a.dev->publish().ok());
        fs::remove(p.a.root / "n.txt");
        r = p.a.dev->publish();
        CHECK(r.ok() && r.value.held);
        CHECK_EQ(deletesIn(p.w.mem), size_t(3));
    }
}

// The stop after the snapshot and before the record's removal leaves a record that nothing in the snapshot can use.
TEST(empty_a_record_left_after_the_save_is_removed_and_never_applies_to_a_later_hold) {
    Pair p("empty_s2_left");
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    p.a.dev->hooks.stopBeforeDeleteAllRemoval = [] { return true; };
    CHECK(!p.a.dev->publish().ok());
    p.a.restart();
    writeFile(p.a.root / "n.txt", randomBytes(9, 300));
    auto r = p.a.dev->publish();  // the first publish after the stop
    CHECK(r.ok());
    CHECK(!p.a.recordFile());
    fs::remove(p.a.root / "n.txt");
    r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);  // asked again
    CHECK_EQ(deletesIn(p.w.mem), size_t(3));
}

// ---- C3: every regular file counts

// A name on the Leave Out list is still a file on the disk: it proves the disk is there, so the folder is not empty and the
// person's other deletions are an ordinary publish.
TEST(empty_a_left_out_file_makes_the_folder_not_empty) {
    for (int deep = 0; deep < 2; ++deep) {
        Pair p("empty_c3_leftout_" + std::to_string(deep));
        p.a.dev->setLeaveOut({"*.tmp"});
        p.unplug();
        writeFile(p.a.root / (deep ? "other/deeper/scratch.tmp" : "scratch.tmp"), randomBytes(5, 100));
        uint64_t n = 0;
        CHECK(!p.a.dev->emptyNow(n));
        CHECK(!p.a.dev->held());
        auto r = p.a.dev->publish();
        CHECK(r.ok());
        CHECK(!r.value.held);
        CHECK(!p.a.dev->held());
        CHECK_EQ(deletesIn(p.w.mem), size_t(3));  // the files the person removed, as in any publish
        CHECK_EQ(driveFiles(p.w.mem), size_t(0));
    }
}

// The same left-out file does not end a hold that began without it, and the folder with only `.jd-` names and folders is empty.
TEST(empty_only_the_programs_own_names_do_not_count_as_files) {
    Pair p("empty_c3_jd");
    p.a.dev->setLeaveOut({"*.tmp"});
    p.unplug();
    writeFile(p.a.root / ".jd-pull-1", randomBytes(5, 100));
    fs::create_directories(p.a.root / "lost+found");
    uint64_t n = 0;
    CHECK(p.a.dev->emptyNow(n));
    CHECK_EQ(n, uint64_t(3));
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    writeFile(p.a.root / "scratch.tmp", randomBytes(6, 100));  // a left-out file is no recorded path: still held
    CHECK(p.a.dev->publish().value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
}

// ---- C2: the hold is durable

TEST(empty_a_hold_survives_a_restart_and_a_new_file_does_not_end_it) {
    Pair p("empty_c2_restart");
    CHECK(!p.a.holdFile());
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    CHECK(p.a.holdFile());  // written when the hold began
    p.a.restart();
    CHECK(p.a.dev->held());  // before anything has been looked at
    writeFile(p.a.root / "new.txt", randomBytes(90, 400));
    const size_t before = changesIn(p.w.mem);
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(r.value.held);
    CHECK_EQ(r.value.heldFiles, uint64_t(3));
    CHECK_EQ(changesIn(p.w.mem), before);  // not put, and nothing deleted
    CHECK(p.a.holdFile());
    p.a.restart();
    CHECK(p.a.dev->held());
    CHECK(p.a.dev->publish().value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
}

TEST(empty_after_a_restart_a_recorded_file_ends_the_hold_and_removes_its_file) {
    Pair p("empty_c2_back");
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    p.a.restart();
    writeFile(p.a.root / "b.txt", randomBytes(2, 900));  // the very bytes it had
    auto r = p.a.dev->publish();
    CHECK(r.ok() && !r.value.held);
    CHECK(!p.a.dev->held());
    CHECK(!p.a.holdFile());
    CHECK_EQ(deletesIn(p.w.mem), size_t(2));  // a.txt and sub/c.txt are gone: an ordinary publish
    for (const Batch &b : allBatches(p.w.mem))
        for (const Change &c : b.changes) CHECK(!(c.kind == Change::Delete && c.path == "b.txt"));
    p.a.restart();
    CHECK(!p.a.dev->held());
}

TEST(empty_after_a_restart_delete_all_still_deletes_the_recorded_files_once) {
    Pair p("empty_c2_deleteall");
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    p.a.restart();
    CHECK(p.a.dev->recordDeleteAll(3).ok());  // the click reaches a device that has not looked yet
    p.a.restart();                            // and a kill before the publish
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(!r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(3));
    CHECK_EQ(driveFiles(p.w.mem), size_t(0));
    CHECK(!p.a.holdFile());
    CHECK(!p.a.recordFile());
    p.a.restart();
    CHECK(!p.a.dev->held());
    CHECK(p.a.dev->publish().ok());
    CHECK_EQ(deletesIn(p.w.mem), size_t(3));
}

// The stop after the snapshot was saved and before the hold's file was removed: nothing is recorded any more, so nothing is held.
TEST(empty_a_hold_file_left_by_a_stop_after_the_save_ends_at_the_next_start) {
    Pair p("empty_c2_left");
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    p.a.dev->hooks.stopBeforeDeleteAllRemoval = [] { return true; };
    CHECK(!p.a.dev->publish().ok());
    CHECK(p.a.holdFile());
    p.a.restart();
    CHECK(p.a.dev->open().ok());
    CHECK(!p.a.dev->held());
    CHECK(!p.a.holdFile());
    writeFile(p.a.root / "n.txt", randomBytes(9, 300));
    CHECK(p.a.dev->publish().ok());
    fs::remove(p.a.root / "n.txt");
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);  // a new hold, asked again
}

// A Delete All older than the hold that is now on is no answer to it, across a restart too.
TEST(empty_a_delete_all_older_than_the_hold_is_discarded_after_a_restart) {
    Pair p("empty_c2_old");
    int64_t now = 1000000;
    p.a.dev->hooks.clock = [&] { return now; };
    p.unplug();
    CHECK(p.a.dev->publish().value.held);  // the hold began at 1000000
    now += 5000;
    p.a.restart();
    p.a.dev->hooks.clock = [&] { return now; };
    std::ofstream(p.a.state / "delete-all") << "JDDELETEALL1 3 " << int64_t(999000) << "\n";
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK(!p.a.recordFile());
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    // A click made after the restart is newer than the hold, and is used.
    now += 100;
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    r = p.a.dev->publish();
    CHECK(r.ok() && !r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(3));
}

// ---- C1: the person's own restore is not held

namespace {
int64_t realNowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
constexpr int64_t kBeforeEverything = 1000;  // a moment before the drive had any file: a restore to it removes them all
}  // namespace

TEST(empty_a_restore_that_removes_every_newer_file_is_not_held_and_its_deletes_go_out_once) {
    Pair p("empty_c1_all");
    History h(*p.a.dev);
    ApplyOptions ao;
    ao.removeNewer = true;
    FolderRestore f = h.applyAsOf(kBeforeEverything, "", ao);
    CHECK(f.status.ok());
    CHECK_EQ(f.movedToDeleted, uint64_t(3));
    CHECK(filesOf(p.a.root).empty());
    CHECK(p.a.recordFile());  // written by the restore itself, before the first removal
    CHECK(!p.a.holdFile());
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(!r.value.held);
    CHECK_EQ(r.value.deletesJournaled, uint64_t(3));
    CHECK_EQ(deletesIn(p.w.mem), size_t(3));
    CHECK_EQ(driveFiles(p.w.mem), size_t(0));
    CHECK(!p.a.recordFile());
    CHECK(!p.a.dev->held());
    r = p.a.dev->publish();
    CHECK(r.ok() && !r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(3));
    CHECK(p.b.dev->pull().ok());
    CHECK(filesOf(p.b.root).empty());
    // Once it is over, an emptied folder is asked about again as any other.
    writeFile(p.a.root / "n.txt", randomBytes(9, 300));
    CHECK(p.a.dev->publish().ok());
    fs::remove(p.a.root / "n.txt");
    CHECK(p.a.dev->publish().value.held);
}

// The runner looks at the folder before a pull: a restore's removals waiting for their publish are no emptiness to hold.
TEST(empty_the_look_before_a_pull_does_not_hold_a_restores_removals) {
    Pair p("empty_c1_look");
    History h(*p.a.dev);
    ApplyOptions ao;
    ao.removeNewer = true;
    CHECK(h.applyAsOf(kBeforeEverything, "", ao).status.ok());
    uint64_t n = 0;
    CHECK(!p.a.dev->emptyNow(n));
    CHECK(!p.a.dev->held());
    CHECK(p.a.recordFile());
    CHECK_EQ(p.a.dev->publish().value.deletesJournaled, uint64_t(3));
}

// A stop between writing the record, the removals, and the publish: the deletes go out once, or none go out when no file was removed.
TEST(empty_a_restore_stopped_at_every_step_journals_each_delete_at_most_once) {
    enum Where { BeforeFirstRemoval, AfterFirstRemoval, AfterLastRemoval, PublishAfterPacks, PublishBeforeSnapshot, PublishBeforeRemoval, Steps };
    for (int where = 0; where < Steps; ++where) {
        Pair p("empty_c1_kill_" + std::to_string(where));
        History h(*p.a.dev);
        ApplyOptions ao;
        ao.removeNewer = true;
        if (where == BeforeFirstRemoval) h.killAt = [](const std::string &at, const std::string &path) { return at == "removing" && path == "a.txt"; };
        if (where == AfterFirstRemoval) h.killAt = [](const std::string &at, const std::string &path) { return at == "removed" && path == "a.txt"; };
        if (where == AfterLastRemoval) h.killAt = [](const std::string &at, const std::string &path) { return at == "removed" && path == "sub/c.txt"; };
        FolderRestore f = h.applyAsOf(kBeforeEverything, "", ao);
        const bool killedInRestore = where <= AfterLastRemoval;
        CHECK_EQ(f.cancelled, killedInRestore);
        CHECK(p.a.recordFile());  // written before the first removal
        if (where == PublishAfterPacks) p.a.dev->hooks.stopAfterPacks = [] { return true; };
        if (where == PublishBeforeSnapshot) p.a.dev->hooks.stopBeforeSnapshot = [] { return true; };
        if (where == PublishBeforeRemoval) p.a.dev->hooks.stopBeforeDeleteAllRemoval = [] { return true; };
        if (!killedInRestore) CHECK(!p.a.dev->publish().ok());
        p.a.restart();
        const size_t removed = where == BeforeFirstRemoval ? 0 : where == AfterFirstRemoval ? 1 : 3;
        CHECK_EQ(filesOf(p.a.root).size(), 3 - removed);
        auto r = p.a.dev->publish();
        CHECK(r.ok());
        CHECK(!r.value.held);
        CHECK(!p.a.recordFile());
        CHECK_EQ(deletesIn(p.w.mem), removed);  // each removed file once, whatever was stopped; none for a file still there
        CHECK_EQ(driveFiles(p.w.mem), 3 - removed);
        CHECK(!p.a.dev->held());
        CHECK(!p.a.holdFile());
        CHECK(p.a.dev->publish().ok());
        CHECK_EQ(deletesIn(p.w.mem), removed);
    }
}

// Files the restore leaves in the folder: the record has nothing to do and goes at once.
TEST(empty_a_restore_that_leaves_files_leaves_no_record) {
    Pair p("empty_c1_some");
    p.a.dev->hooks.clock = [] { return realNowMs() + 100000; };
    writeFile(p.a.root / "later.txt", randomBytes(70, 400));
    CHECK(p.a.dev->publish().ok());
    History h(*p.a.dev);
    ApplyOptions ao;
    ao.removeNewer = true;
    FolderRestore f = h.applyAsOf(realNowMs() + 50000, "", ao);
    CHECK(f.status.ok());
    CHECK_EQ(f.movedToDeleted, uint64_t(1));
    CHECK(!fs::exists(p.a.root / "later.txt"));
    CHECK_EQ(filesOf(p.a.root).size(), size_t(3));
    CHECK(!p.a.recordFile());
    auto r = p.a.dev->publish();
    CHECK(r.ok() && !r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(1));
}

// A restore into a folder that was already held, or is found empty where files are recorded, is refused.
TEST(empty_a_restore_into_a_held_or_empty_folder_is_refused_and_writes_no_record) {
    for (int held = 0; held < 2; ++held) {
        Pair p("empty_c1_refused_" + std::to_string(held));
        p.unplug();
        if (held) CHECK(p.a.dev->publish().value.held);
        writeFile(p.a.root / "x.txt", randomBytes(4, 100));  // (a file nothing records: it ends no hold)
        if (!held) fs::remove(p.a.root / "x.txt");
        History h(*p.a.dev);
        ApplyOptions ao;
        ao.removeNewer = true;
        FolderRestore f = h.applyAsOf(kBeforeEverything, "", ao);
        CHECK(!f.status.ok());
        CHECK_EQ(f.movedToDeleted, uint64_t(0));
        CHECK(!p.a.recordFile());
        CHECK(p.a.dev->held());
        CHECK_EQ(fs::exists(p.a.root / "x.txt"), held == 1);
        auto r = p.a.dev->publish();
        CHECK(r.ok() && r.value.held);
        CHECK_EQ(deletesIn(p.w.mem), size_t(0));
        CHECK_EQ(driveFiles(p.w.mem), size_t(3));
    }
}

// ---- What the engine itself does while not held

// Another computer deleted every file (by its person's Delete All) and this one pulls: the folder is empty because the drive's state
// arrived, not because a disk is away. The pull updates the snapshot, so nothing is recorded, nothing is held, nothing is journaled.
TEST(empty_a_pull_that_removes_the_last_files_is_not_a_missing_disk) {
    Pair p("empty_pull_all_gone");
    for (const char *n : kNames) fs::remove(p.b.root / n);
    fs::remove(p.b.root / "sub");
    CHECK(p.b.dev->publish().value.held);  // B's own emptying asks
    CHECK(p.b.dev->recordDeleteAll(3).ok());
    CHECK(p.b.dev->publish().ok());
    CHECK_EQ(deletesIn(p.w.mem), size_t(3));
    const size_t before = changesIn(p.w.mem);
    CHECK(p.a.dev->pull().ok());
    CHECK(filesOf(p.a.root).empty());
    CHECK_EQ(DeviceEmptyAccess::recorded(*p.a.dev), size_t(0));
    uint64_t n = 0;
    CHECK(!p.a.dev->emptyNow(n));
    CHECK(!p.a.dev->held());
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(!r.value.held);
    CHECK_EQ(r.value.batchesWritten, uint64_t(0));
    CHECK_EQ(changesIn(p.w.mem), before);
    CHECK(!p.a.holdFile());
    p.a.restart();  // and after a restart too
    CHECK(!p.a.dev->held());
    CHECK(p.a.dev->publish().ok());
    CHECK_EQ(changesIn(p.w.mem), before);
}

// The same, one pull at a time: the pull removes the files one batch after another, and the folder is empty only at the end.
TEST(empty_a_pull_that_removes_files_over_several_passes_never_holds) {
    Pair p("empty_pull_steps", 1);
    p.b.perBatch = 1;
    p.b.restart();
    for (const char *n : kNames) fs::remove(p.b.root / n);
    fs::remove(p.b.root / "sub");
    CHECK(p.b.dev->publish().value.held);
    CHECK(p.b.dev->recordDeleteAll(3).ok());
    CHECK(p.b.dev->publish().ok());
    const size_t before = changesIn(p.w.mem);
    for (int i = 0; i < 2; ++i) {
        CHECK(p.a.dev->pull().ok());
        auto r = p.a.dev->publish();
        CHECK(r.ok() && !r.value.held);
    }
    CHECK(filesOf(p.a.root).empty());
    CHECK_EQ(changesIn(p.w.mem), before);
}

// ---- Delete every file, through Delete All (the behaviors that used to need no question)

TEST(empty_delete_all_of_a_one_file_folder_deletes_that_file_once) {
    World w("empty_da_one");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "only.txt", randomBytes(5, 300));
    a.sync();
    b.sync();
    fs::remove(a.root / "only.txt");
    CHECK(a.dev->publish().value.held);
    CHECK_EQ(deletesIn(w.mem), size_t(0));
    CHECK(a.dev->recordDeleteAll(1).ok());
    auto r = a.dev->publish();
    CHECK(r.ok() && !r.value.held);
    CHECK_EQ(r.value.deletesJournaled, uint64_t(1));
    CHECK_EQ(deletesIn(w.mem), size_t(1));
    CHECK_EQ(driveFiles(w.mem), size_t(0));
    CHECK(a.dev->publish().ok());
    CHECK_EQ(deletesIn(w.mem), size_t(1));
    b.sync();
    CHECK(!fs::exists(b.root / "only.txt"));
}

// Every folder the disk had goes with its files: nothing is left on the drive, and nothing comes back to the other computer.
TEST(empty_delete_all_takes_the_folders_with_the_files) {
    Pair p("empty_da_folders");
    fs::create_directories(p.a.root / "empty-one");
    p.a.sync();
    p.b.sync();
    CHECK_EQ(driveFolders(p.w.mem), size_t(2));
    p.unplug();
    fs::remove(p.a.root / "empty-one");
    CHECK(p.a.dev->publish().value.held);
    CHECK_EQ(driveFolders(p.w.mem), size_t(2));
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    CHECK(p.a.dev->publish().ok());
    CHECK_EQ(deletesIn(p.w.mem), size_t(3));
    CHECK_EQ(driveFiles(p.w.mem), size_t(0));
    CHECK_EQ(driveFolders(p.w.mem), size_t(0));
    p.b.sync();
    p.a.sync();
    CHECK(filesOf(p.b.root).empty());
    CHECK(!fs::exists(p.b.root / "sub") && !fs::exists(p.b.root / "empty-one"));
    CHECK(filesOf(p.a.root).empty());
}
