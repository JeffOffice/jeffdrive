// An empty folder is not a deletion. When the folder holds no file anywhere under it and the snapshot records files, the disk is
// probably away and an empty folder stands in its place: no publish journals a Delete, and the person is asked. These tests cover
// the engine's part: when a walk holds, when the hold ends, and the person's Delete All (one durable record, used once).
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <unistd.h>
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
    bool restoreRecordFile() const { return fs::exists(state / "own-removal"); }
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

std::string textOfFile(const fs::path &p) {
    const Bytes b = readFile(p);
    return std::string(b.begin(), b.end());
}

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
    CHECK_EQ(changesIn(p.w.mem), before + 1);  // the new file is put (D6), and nothing is deleted
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    // A new file in a new folder, and a file where the recorded folder was, are no recorded path either.
    writeFile(p.a.root / "other/deep/er.txt", randomBytes(91, 400));
    CHECK(p.a.dev->publish().value.held);
    CHECK_EQ(changesIn(p.w.mem), before + 2);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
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
    CHECK(r.ok());  // not known: nothing goes out (the pass is skipped, and tried again)
    CHECK(!r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    CHECK_EQ(driveFiles(p.w.mem), size_t(3));
    // A folder that cannot be listed under it: its files are not "no file".
    fs::remove(x);
    CHECK(p.a.dev->publish().value.held);
}

// The only file lies under a folder the system will not describe: the publish is skipped, not failed. It journals nothing, no
// hold begins, and the next pass (when the system describes it) decides.
TEST(empty_a_file_under_a_folder_the_system_will_not_describe_skips_the_publish) {
    Pair p("empty_s1_skip");
    p.unplug();
    writeFile(p.a.root / "s/x.txt", randomBytes(4, 100));
    const fs::path s = p.a.root / "s";
    const size_t before = changesIn(p.w.mem);
    setFactsFault([&](const fs::path &q) { return q == s; });
    auto r = p.a.dev->publish();
    setFactsFault({});
    CHECK(r.ok());
    CHECK(!r.value.held);
    CHECK(!p.a.dev->held());
    CHECK(!p.a.holdFile());
    CHECK(r.value.skipped > 0);
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(changesIn(p.w.mem), before);
    CHECK_EQ(driveFiles(p.w.mem), size_t(3));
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
    CHECK(o.result == RestoreResult::FolderEmpty);  // (the app words it, translated, and says where to act)
    CHECK(filesOf(p.a.root).empty());
    CHECK(!fs::exists(p.a.root / "a.txt"));
}

// ---- S2: Delete All

// A walk that carries the click out but whose listing breaks off cannot account for the files: the click and the hold stay, and the
// next good walk deletes them and ends the hold (no new question, and nothing asked again).
TEST(empty_delete_all_walk_with_a_listing_that_breaks_off_keeps_click_and_hold) {
    Pair p("empty_s2_broken");
    p.unplug();
    fs::create_directories(p.a.root / "keep");  // (the listing has a name to break off at)
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    const uint64_t hold = r.value.holdId;
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    p.a.dev->hooks.breakListing = [&](const std::string &rel, size_t) { return rel.empty(); };
    r = p.a.dev->publish();
    p.a.dev->hooks.breakListing = nullptr;
    CHECK(r.ok());
    CHECK(r.value.held);
    CHECK_EQ(r.value.holdId, hold);
    CHECK(p.a.dev->held());
    CHECK(p.a.recordFile());
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    CHECK_EQ(DeviceEmptyAccess::recorded(*p.a.dev), size_t(3));
    r = p.a.dev->publish();  // the next walk lists the folder whole
    CHECK(r.ok() && !r.value.held);
    CHECK_EQ(r.value.deletesJournaled, uint64_t(3));
    CHECK_EQ(deletesIn(p.w.mem), size_t(3));
    CHECK(!p.a.recordFile());
    CHECK(!p.a.dev->held());
    CHECK_EQ(DeviceEmptyAccess::recorded(*p.a.dev), size_t(0));
}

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
    CHECK_EQ(changesIn(p.w.mem), before + 1);  // put (D6), and nothing deleted
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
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
    CHECK(p.a.restoreRecordFile());  // written by the restore itself, before the first removal
    CHECK(!p.a.holdFile());
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(!r.value.held);
    CHECK_EQ(r.value.deletesJournaled, uint64_t(3));
    CHECK_EQ(deletesIn(p.w.mem), size_t(3));
    CHECK_EQ(driveFiles(p.w.mem), size_t(0));
    CHECK(!p.a.restoreRecordFile());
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
    CHECK(p.a.restoreRecordFile());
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
        CHECK(p.a.restoreRecordFile());  // written before the first removal
        if (where == PublishAfterPacks) p.a.dev->hooks.stopAfterPacks = [] { return true; };
        if (where == PublishBeforeSnapshot) p.a.dev->hooks.stopBeforeSnapshot = [] { return true; };
        if (where == PublishBeforeRemoval) p.a.dev->hooks.stopBeforeDeleteAllRemoval = [] { return true; };
        if (!killedInRestore) CHECK(!p.a.dev->publish().ok());
        p.a.restart();
        const size_t removed = where == BeforeFirstRemoval ? 0 : where == AfterFirstRemoval ? 1 : 3;
        CHECK_EQ(filesOf(p.a.root).size(), 3 - removed);
        auto r = p.a.dev->publish();
        CHECK(r.ok());
        CHECK(!p.a.restoreRecordFile());
        if (where == AfterLastRemoval) {
            // Stopped inside the restore, with nothing left in the folder: the restore did not say it was done, so the folder looks
            // like a disk that went away. Nothing goes out until the person says so.
            CHECK(r.value.held);
            CHECK_EQ(deletesIn(p.w.mem), size_t(0));
            CHECK(p.a.dev->recordDeleteAll(3).ok());
            CHECK(p.a.dev->publish().ok());
            CHECK_EQ(deletesIn(p.w.mem), size_t(3));
            continue;
        }
        CHECK(!r.value.held);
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
        CHECK(f.folderEmpty);
        CHECK_EQ(f.movedToDeleted, uint64_t(0));
        CHECK(!p.a.recordFile());
        CHECK(p.a.dev->held());
        CHECK_EQ(fs::exists(p.a.root / "x.txt"), held == 1);
        auto r = p.a.dev->publish();
        CHECK(r.ok() && r.value.held);
        CHECK_EQ(deletesIn(p.w.mem), size_t(0));
        CHECK_EQ(driveFiles(p.w.mem), size_t(3 + held));  // (x.txt, made while held, is put)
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

// ---- Code review fixes (D7, D8, D3, D4): each of these failed before its fix

// D7: Device::pull() itself refuses while held, whoever calls it (the runner checks too), and after a restart before any look.
TEST(empty_review_pull_refuses_while_held) {
    for (int restart = 0; restart < 2; ++restart) {
        Pair p("empty_d7_pull_" + std::to_string(restart));
        writeFile(p.b.root / "from-b.txt", randomBytes(31, 500));
        p.b.sync();
        p.unplug();
        CHECK(p.a.dev->publish().value.held);
        if (restart) p.a.restart();  // the device has not looked at anything yet
        CHECK(p.a.dev->pull().ok());
        CHECK(filesOf(p.a.root).empty());  // nothing is written into the folder
        CHECK(p.a.dev->held());
        CHECK(p.a.dev->sync().ok());
        CHECK(filesOf(p.a.root).empty());
        CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    }
}

// D8: a hold that ends by itself takes any Delete All record for it with it, in the same step.
TEST(empty_review_a_hold_that_ends_without_delete_all_removes_its_record) {
    Pair p("empty_d8_record");
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    CHECK(p.a.recordFile());
    p.plugIn();  // the disk comes back (the very bytes, other times)
    uint64_t n = 0;
    CHECK(!p.a.dev->emptyNow(n));  // the look before a pull ends the hold
    CHECK(!p.a.dev->held());
    CHECK(!p.a.holdFile());
    CHECK(!p.a.recordFile());
    // The disk flaps: gone again before the next publish. The old click is no answer to this.
    p.unplug();
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    CHECK(!p.a.recordFile());
}

// D3: a hold whose Delete All would delete nothing is no question at all: it ends at once, also after a restart.
TEST(empty_review_a_hold_with_nothing_to_delete_ends) {
    for (int restart = 0; restart < 2; ++restart) {
        Pair p("empty_d3_zero_" + std::to_string(restart));
        int64_t now = 5000000;
        p.a.dev->hooks.clock = [&] { return now; };
        p.unplug();
        CHECK(p.a.dev->publish().value.held);
        p.b.dev->pull();
        for (const char *n : kNames) fs::remove(p.b.root / n);
        fs::remove(p.b.root / "sub");
        CHECK(p.b.dev->publish().value.held);
        CHECK(p.b.dev->recordDeleteAll(3).ok());
        CHECK(p.b.dev->publish().ok());
        CHECK_EQ(deletesIn(p.w.mem), size_t(3));
        if (restart) p.a.restart();
        else now += 60000;  // a held look reads the drive about as often as a poll
        auto r = p.a.dev->publish();
        CHECK(r.ok());
        CHECK(!r.value.held);
        CHECK(!p.a.dev->held());
        CHECK(!p.a.holdFile());
        CHECK_EQ(deletesIn(p.w.mem), size_t(3));  // nothing more went out
        // the same through the look before a pull
        uint64_t n = 0;
        CHECK(!p.a.dev->emptyNow(n));
    }
}

// D4: a subfolder that cannot be listed (a root-owned lost+found) is no evidence of files.
namespace {
// Takes the right to list `dir` away; false where this system will not (Windows, or a user who may list anything).
bool makeUnlistable(const fs::path &dir) {
    fs::permissions(dir, fs::perms::none, fs::perm_options::replace);
    std::error_code ec;
    fs::directory_iterator it(dir, ec);
    if (ec) return true;
    fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace);
    return false;
}
}  // namespace

TEST(empty_review_an_unlistable_subfolder_does_not_stop_the_hold) {
    Pair p("empty_d4_lostfound");
    p.unplug();
    fs::create_directories(p.a.root / "lost+found");
    if (!makeUnlistable(p.a.root / "lost+found")) { jdtest::skip("empty_review_an_unlistable_subfolder_does_not_stop_the_hold", "cannot make a folder unlistable here"); return; }
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(r.value.held);
    CHECK_EQ(r.value.heldFiles, uint64_t(3));
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    uint64_t n = 0;
    CHECK(p.a.dev->emptyNow(n));
    CHECK_EQ(n, uint64_t(3));
    fs::permissions(p.a.root / "lost+found", fs::perms::owner_all, fs::perm_options::replace);
}

// Files recorded under the unreadable folder are blocked, never counted as gone.
TEST(empty_review_files_under_an_unlistable_folder_are_not_counted_as_gone) {
    Pair p("empty_d4_under");
    fs::remove(p.a.root / "a.txt");
    fs::remove(p.a.root / "b.txt");
    if (!makeUnlistable(p.a.root / "sub")) { jdtest::skip("empty_review_files_under_an_unlistable_folder_are_not_counted_as_gone", "cannot make a folder unlistable here"); return; }
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(r.value.held);
    CHECK_EQ(r.value.heldFiles, uint64_t(2));  // a.txt and b.txt; sub/c.txt is not known to be gone
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    // The person's Delete All deletes those two and never sub/c.txt.
    CHECK(p.a.dev->recordDeleteAll(2).ok());
    r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(deletesIn(p.w.mem), size_t(2));
    CHECK_EQ(driveFiles(p.w.mem), size_t(1));
    fs::permissions(p.a.root / "sub", fs::perms::owner_all, fs::perm_options::replace);
}

// The root itself that cannot be listed stays unknown (A7).
TEST(empty_review_an_unlistable_root_is_unknown_not_empty) {
    Pair p("empty_d4_root");
    p.unplug();
    if (!makeUnlistable(p.a.root)) { jdtest::skip("empty_review_an_unlistable_root_is_unknown_not_empty", "cannot make a folder unlistable here"); return; }
    auto r = p.a.dev->publish();
    fs::permissions(p.a.root, fs::perms::owner_all, fs::perm_options::replace);
    CHECK(!r.ok());
    CHECK(!r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
}

// ---- D2: a recorded name is back only when the file looks like the recorded one

// A different file that takes a recorded name ends nothing: a blank replacement disk gets a Thumbs.db or a notes.txt that were once
// synced names, and every other recorded file would be deleted without a question.
TEST(empty_review_a_different_file_with_a_recorded_name_does_not_end_the_hold) {
    for (int restart = 0; restart < 2; ++restart) {
        Pair p("empty_d2_name_" + std::to_string(restart));
        p.unplug();
        CHECK(p.a.dev->publish().value.held);
        if (restart) p.a.restart();
        writeFile(p.a.root / "a.txt", randomBytes(777, 50));  // other bytes, other size
        auto r = p.a.dev->publish();
        CHECK(r.ok());
        CHECK(r.value.held);
        CHECK(p.a.dev->held());
        CHECK(p.a.holdFile());
        CHECK_EQ(deletesIn(p.w.mem), size_t(0));
        uint64_t n = 0;
        CHECK(p.a.dev->emptyNow(n));
        // The same size, even the very modification time, but other bytes: still not the recorded file.
        const int64_t mtime = p.a.entry("a.txt")->mtimeMs;
        const size_t size = p.a.entry("a.txt")->recipe.size;
        writeFile(p.a.root / "a.txt", randomBytes(778, size));
        setModifiedTime(p.a.root / "a.txt", mtime);
        r = p.a.dev->publish();
        CHECK(r.ok() && r.value.held);
        CHECK_EQ(deletesIn(p.w.mem), size_t(0));
        CHECK(p.a.dev->emptyNow(n));
    }
}

// The recorded file itself, made again elsewhere (other times, another identity): its bytes are the recorded version.
TEST(empty_review_a_copy_of_the_recorded_file_ends_the_hold_whatever_its_times) {
    Pair p("empty_d2_copy");
    const int64_t mtime = p.a.entry("b.txt")->mtimeMs;
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    writeFile(p.a.root / "b.txt", randomBytes(2, 900));  // the very bytes; writeFile gives it other times
    CHECK(fileFacts(p.a.root / "b.txt").mtimeMs != mtime);
    uint64_t n = 0;
    CHECK(!p.a.dev->emptyNow(n));
    CHECK(!p.a.dev->held());
}

// A file the program put while held (D6) is never taken for one that was recorded.
TEST(empty_review_the_hold_is_judged_against_the_snapshot_of_the_hold) {
    Pair p("empty_d2_frozen");
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    CHECK(fs::exists(p.a.state / "hold-snapshot"));
    p.a.restart();
    CHECK(p.a.dev->held());
    CHECK(fs::exists(p.a.state / "hold-snapshot"));
    writeFile(p.a.root / "a.txt", randomBytes(1, 800));  // the recorded bytes: back
    CHECK(p.a.dev->publish().ok());
    CHECK(!p.a.dev->held());
    CHECK(!fs::exists(p.a.state / "hold-snapshot"));
}

// ---- D1: a Delete All record never lets a Delete out by count alone, and never outlives what it answers

// The review's scenario: a restore killed before its first removal, a reboot, and the disk not yet mounted. The record the restore
// wrote must not let the three Deletes out.
TEST(empty_review_a_restore_killed_before_its_first_removal_then_a_vanished_disk_deletes_nothing) {
    Pair p("empty_d1_scenario");
    History h(*p.a.dev);
    ApplyOptions ao;
    ao.removeNewer = true;
    h.killAt = [](const std::string &at, const std::string &path) { return at == "removing" && path == "a.txt"; };
    FolderRestore f = h.applyAsOf(kBeforeEverything, "", ao);
    CHECK(f.cancelled);
    CHECK_EQ(filesOf(p.a.root).size(), size_t(3));  // nothing was removed
    p.a.restart();
    p.unplug();
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(r.value.held);
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    CHECK_EQ(driveFiles(p.w.mem), size_t(3));
    CHECK(!p.a.restoreRecordFile());
}

// A kill at every point inside the restore, then the disk is gone at the reboot: a restore that did not finish lets nothing out.
TEST(empty_review_a_restore_killed_inside_then_a_vanished_disk_never_lets_a_delete_out) {
    for (int where = 0; where < 3; ++where) {
        Pair p("empty_d1_kill_" + std::to_string(where));
        History h(*p.a.dev);
        ApplyOptions ao;
        ao.removeNewer = true;
        if (where == 0) h.killAt = [](const std::string &at, const std::string &path) { return at == "removing" && path == "a.txt"; };
        if (where == 1) h.killAt = [](const std::string &at, const std::string &path) { return at == "removed" && path == "a.txt"; };
        if (where == 2) h.killAt = [](const std::string &at, const std::string &path) { return at == "removed" && path == "sub/c.txt"; };
        CHECK(h.applyAsOf(kBeforeEverything, "", ao).cancelled);
        p.a.restart();
        p.unplug();  // what the restore left is gone as well
        auto r = p.a.dev->publish();
        CHECK(r.ok());
        CHECK(r.value.held);
        CHECK_EQ(deletesIn(p.w.mem), size_t(0));
        CHECK(!p.a.restoreRecordFile());
        // The person's own choice then lets all of them out, once.
        CHECK(p.a.dev->recordDeleteAll(3).ok());
        CHECK(p.a.dev->publish().ok());
        CHECK_EQ(deletesIn(p.w.mem), size_t(3));
    }
}

// A restore's record lets out the Deletes of the paths it lists, and of no other path.
TEST(empty_review_a_restores_record_covers_only_its_own_paths) {
    for (int all = 0; all < 2; ++all) {
        Pair p("empty_d1_paths_" + std::to_string(all));
        History h(*p.a.dev);
        ApplyOptions ao;
        ao.removeNewer = true;
        CHECK(h.applyAsOf(kBeforeEverything, "", ao).status.ok());
        CHECK(p.a.restoreRecordFile());
        CHECK(filesOf(p.a.root).empty());
        if (!all) {  // a recorded file the restore did not list is gone too (the record is cut down to two paths)
            std::string text = "JDOWNREMOVAL1 1 " + std::to_string(realNowMs()) + "\na.txt\nb.txt\n";
            std::ofstream(p.a.state / "own-removal", std::ios::binary | std::ios::trunc) << text;
        }
        p.a.restart();
        auto r = p.a.dev->publish();
        CHECK(r.ok());
        CHECK_EQ(r.value.held, all == 0);  // sub/c.txt is gone and not listed: not the restore's, so asked
        CHECK_EQ(deletesIn(p.w.mem), all ? size_t(3) : size_t(0));
        if (all) CHECK(!p.a.restoreRecordFile());
    }
}

// A click is bound to the hold it answers: a record of another hold, or of none, lets nothing out.
TEST(empty_review_a_click_of_another_hold_lets_nothing_out) {
    Pair p("empty_d1_click");
    int64_t now = 1000000;  // the clock stands still: the times of two holds are the same
    p.a.dev->hooks.clock = [&] { return now; };
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    const Bytes click = readFile(p.a.state / "delete-all");
    CHECK(!click.empty());
    p.plugIn();
    CHECK(p.a.dev->publish().ok());  // the hold ends
    CHECK(!p.a.recordFile());
    p.unplug();
    CHECK(p.a.dev->publish().value.held);  // another hold
    {
        std::ofstream o(p.a.state / "delete-all", std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char *>(click.data()), std::streamsize(click.size()));
    }
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    CHECK(!p.a.recordFile());
    // A record that names no hold at all (the count alone) is no answer either.
    std::ofstream(p.a.state / "delete-all", std::ios::binary | std::ios::trunc) << "JDDELETEALL1 3 " << now << "\n";
    r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    CHECK(!p.a.recordFile());
    // And the click of this hold still works.
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    CHECK(p.a.dev->publish().ok());
    CHECK_EQ(deletesIn(p.w.mem), size_t(3));
}

// ---- D6: while held, only Deletes and what writes into the folder are held; the person's new work goes out

namespace {
// Every file of the state folder with its size and times: a pass that writes nothing leaves all of it as it was.
std::string stateFingerprint(const fs::path &state) {
    std::string out;
    std::vector<fs::path> names;
    for (auto it = fs::directory_iterator(state); it != fs::directory_iterator(); ++it) names.push_back(it->path());
    std::sort(names.begin(), names.end());
    for (const fs::path &n : names) {
        const FileFacts f = fileFacts(n);
        out += n.filename().string() + ":" + std::to_string(f.size) + ":" + std::to_string(f.mtimeMs) + ":" + std::to_string(f.changeNs) + "\n";
    }
    return out;
}

size_t putsOf(ObjectStore &store, const std::string &path) {
    size_t n = 0;
    for (const Batch &b : allBatches(store))
        for (const Change &c : b.changes) n += c.kind == Change::Put && c.path == path;
    return n;
}
}  // namespace

TEST(empty_review_a_new_file_and_a_new_version_are_uploaded_while_held) {
    Pair p("empty_d6_upload");
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    writeFile(p.a.root / "new.txt", randomBytes(90, 400));
    writeFile(p.a.root / "a.txt", randomBytes(777, 650));  // a recorded name with other bytes: a new version of a.txt
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(r.value.held);
    CHECK_EQ(r.value.putsJournaled, uint64_t(2));
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(putsOf(p.w.mem, "new.txt"), size_t(1));
    CHECK_EQ(putsOf(p.w.mem, "a.txt"), size_t(2));
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    CHECK_EQ(r.value.heldFiles, uint64_t(2));  // a.txt is no longer gone: a Delete All would delete b.txt and sub/c.txt
    CHECK(p.a.dev->held());
    CHECK(p.a.holdFile());
    // Once is enough, and what the person made does not end the hold on the others.
    r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK_EQ(r.value.putsJournaled, uint64_t(0));
    CHECK_EQ(putsOf(p.w.mem, "new.txt"), size_t(1));
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    // Another computer sees it.
    CHECK(p.b.dev->pull().ok());
    CHECK(fs::exists(p.b.root / "new.txt"));
    // Delete All deletes the two that are gone, once, and not the files the person made.
    CHECK(p.a.dev->recordDeleteAll(2).ok());
    r = p.a.dev->publish();
    CHECK(r.ok() && !r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(2));
    CHECK_EQ(driveFiles(p.w.mem), size_t(2));  // new.txt and the new a.txt
    CHECK(fs::exists(p.a.root / "new.txt") && fs::exists(p.a.root / "a.txt"));
}

// A pass that has nothing to do writes nothing, held or not.
TEST(empty_review_a_held_pass_with_nothing_to_do_writes_nothing) {
    Pair p("empty_d6_quiet");
    int64_t now = 2000000;
    p.a.dev->hooks.clock = [&] { return now; };
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    const std::string before = stateFingerprint(p.a.state);
    const Bytes snap = snapshotBytes(p.a);
    const size_t changes = changesIn(p.w.mem);
    for (int i = 0; i < 3; ++i) {
        now += 5000;  // (inside a poll interval: no read of the drive either)
        auto r = p.a.dev->publish();
        CHECK(r.ok() && r.value.held);
        CHECK_EQ(r.value.batchesWritten, uint64_t(0));
        CHECK_EQ(r.value.storeRequests, uint64_t(0));
        CHECK_EQ(r.value.bytesUploaded, uint64_t(0));
    }
    CHECK(stateFingerprint(p.a.state) == before);
    CHECK(snapshotBytes(p.a) == snap);
    CHECK_EQ(changesIn(p.w.mem), changes);
    // A new file changes only what its put changes: the hold, its snapshot, and the doubt marker stay as they were.
    const std::string holdBefore = textOfFile(p.a.state / "hold");
    const std::string frozenBefore = textOfFile(p.a.state / "hold-snapshot");
    writeFile(p.a.root / "new.txt", randomBytes(90, 400));
    CHECK(p.a.dev->publish().ok());
    CHECK(textOfFile(p.a.state / "hold") == holdBefore);
    CHECK(textOfFile(p.a.state / "hold-snapshot") == frozenBefore);
}

// A held walk settles only what it put. It does not shrink the doubt marker, and it makes no kept copy.
TEST(empty_review_a_held_walk_does_not_shrink_the_doubt_and_makes_no_kept_copy) {
    Pair p("empty_d6_doubt");
    writeFile(p.b.root / "n.txt", randomBytes(60, 300));  // another computer's file, not yet pulled here
    p.b.sync();
    p.unplug();
    CHECK(p.a.dev->publish().value.held);
    { std::ofstream o(p.a.state / "doubt", std::ios::binary | std::ios::trunc); o << "something else"; }  // a marker that cannot be read: every path in doubt
    p.a.restart();
    CHECK(p.a.dev->held());
    writeFile(p.a.root / "n.txt", randomBytes(61, 310));  // the same name here, other bytes: a kept copy, were it not held
    writeFile(p.a.root / "own.txt", randomBytes(62, 200));
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(r.value.held);
    CHECK(fs::exists(p.a.state / "doubt"));  // (not shrunk: the paths it did not decide are still in doubt)
    CHECK_EQ(filesOf(p.a.root).size(), size_t(2));  // no "(kept copy)" file, nothing pulled
    CHECK(fs::exists(p.a.root / "n.txt") && fs::exists(p.a.root / "own.txt"));
    CHECK_EQ(putsOf(p.w.mem, "n.txt"), size_t(1));  // only B's
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    // The recorded files come back: an ordinary walk decides everything, and the marker goes.
    p.plugIn();
    r = p.a.dev->publish();
    CHECK(r.ok() && !r.value.held);
    CHECK(!fs::exists(p.a.state / "doubt"));
}

// A stop between any two steps of a held upload: the file is on the drive once, nothing is deleted, the hold stays.
TEST(empty_review_a_held_upload_stopped_at_every_step_goes_out_once) {
    enum Where { AfterPacks, AfterBatch, BeforeSnapshot, Steps };
    for (int where = 0; where < Steps; ++where) {
        Pair p("empty_d6_kill_" + std::to_string(where));
        p.unplug();
        CHECK(p.a.dev->publish().value.held);
        writeFile(p.a.root / "new.txt", randomBytes(90, 400));
        if (where == AfterPacks) p.a.dev->hooks.stopAfterPacks = [] { return true; };
        if (where == AfterBatch) p.a.dev->hooks.stopAfterBatch = [](size_t n) { return n >= 1; };
        if (where == BeforeSnapshot) p.a.dev->hooks.stopBeforeSnapshot = [] { return true; };
        CHECK(!p.a.dev->publish().ok());
        p.a.restart();
        CHECK(p.a.dev->held());
        auto r = p.a.dev->publish();
        CHECK(r.ok() && r.value.held);
        CHECK_EQ(putsOf(p.w.mem, "new.txt"), size_t(1));
        CHECK_EQ(deletesIn(p.w.mem), size_t(0));
        CHECK_EQ(driveFiles(p.w.mem), size_t(4));
        CHECK(p.a.holdFile());
    }
}

// ---- D10: the notice's count is read from the drive while held (a poll interval apart)

TEST(empty_review_the_count_is_refreshed_while_held) {
    Pair p("empty_d10_count");
    int64_t now = 3000000;
    p.a.dev->hooks.clock = [&] { return now; };
    p.unplug();
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK_EQ(r.value.heldFiles, uint64_t(3));
    // Another computer, whose folder is not empty, deletes one file.
    p.b.dev->pull();
    fs::remove(p.b.root / "b.txt");
    CHECK(p.b.dev->publish().ok());
    CHECK_EQ(deletesIn(p.w.mem), size_t(1));
    now += 5000;  // inside the interval: the drive is not read again
    r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK_EQ(r.value.heldFiles, uint64_t(3));
    CHECK_EQ(r.value.storeRequests, uint64_t(0));
    now += 60000;
    r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK_EQ(r.value.heldFiles, uint64_t(2));
    uint64_t n = 0;
    now += 60000;
    CHECK(p.a.dev->emptyNow(n));  // the look before a pull reads it too
    CHECK_EQ(n, uint64_t(2));
}

// ---- G1: a recorded file of zero bytes never ends a hold by its content

// Anything on a blank disk can make an empty file with a recorded name (.gitkeep, __init__.py): its bytes are the recorded bytes, which
// is no evidence of anything. It is a new file, and the other recorded files are not deleted.
TEST(empty_fix_a_recorded_empty_file_made_again_does_not_end_the_hold) {
    World w("empty_g1_zero");
    Node a(w.base, "A", w.mem);
    writeFile(a.root / "a.txt", randomBytes(1, 800));
    writeFile(a.root / "keep.txt", Bytes());
    a.sync();
    CHECK_EQ(a.entry("keep.txt")->recipe.size, size_t(0));
    fs::remove(a.root / "a.txt");
    fs::remove(a.root / "keep.txt");
    CHECK(a.dev->publish().value.held);
    for (int restart = 0; restart < 2; ++restart) {
        if (restart) a.restart();
        writeFile(a.root / "keep.txt", Bytes());  // other times, another identity
        auto r = a.dev->publish();
        CHECK(r.ok());
        CHECK(r.value.held);
        CHECK(a.dev->held());
        CHECK_EQ(deletesIn(w.mem), size_t(0));
        uint64_t n = 0;
        CHECK(a.dev->emptyNow(n));
    }
}

// ---- G2: a hold whose frozen snapshot is missing or damaged is never ended by what the live snapshot looks like

TEST(empty_fix_a_missing_or_damaged_hold_snapshot_keeps_the_hold) {
    for (int how = 0; how < 2; ++how) {  // 0: the file is gone, 1: it is cut short
        Pair p("empty_g2_" + std::to_string(how));
        p.unplug();
        CHECK(p.a.dev->publish().value.held);
        if (how == 0) fs::remove(p.a.state / "hold-snapshot");
        else {
            const Bytes whole = readFile(p.a.state / "hold-snapshot");
            CHECK(whole.size() > 8);
            std::ofstream o(p.a.state / "hold-snapshot", std::ios::binary | std::ios::trunc);
            o.write(reinterpret_cast<const char *>(whole.data()), std::streamsize(whole.size() / 2));
        }
        p.a.restart();
        CHECK(p.a.dev->held());
        writeFile(p.a.root / "new.txt", randomBytes(90, 400));
        auto r = p.a.dev->publish();  // the new file is put, and is recorded in the live snapshot now
        CHECK(r.ok() && r.value.held);
        r = p.a.dev->publish();       // it must not look like a recorded file
        CHECK(r.ok());
        CHECK(r.value.held);
        CHECK(p.a.dev->held());
        CHECK_EQ(deletesIn(p.w.mem), size_t(0));
        uint64_t n = 0;
        CHECK(p.a.dev->emptyNow(n));
        p.a.restart();
        CHECK(p.a.dev->held());
        CHECK(p.a.dev->publish().value.held);
        CHECK_EQ(deletesIn(p.w.mem), size_t(0));
        // The person's Delete All still works, and deletes what is gone (not the new file).
        CHECK(p.a.dev->recordDeleteAll(3).ok());
        r = p.a.dev->publish();
        CHECK(r.ok() && !r.value.held);
        CHECK_EQ(deletesIn(p.w.mem), size_t(3));
        CHECK(fs::exists(p.a.root / "new.txt"));
    }
}

// ---- G3: a finished record of the program's own removals is used by the first publish after its restore, and never again

// The record is gone as soon as a path it lists is a file again (a pull, or the person), even if that path is gone once more
// before anyone looks: it cannot meet a later emptying.
TEST(empty_fix_an_own_removal_record_goes_when_a_listed_path_is_back) {
    Pair p("empty_g3_back");
    History h(*p.a.dev);
    ApplyOptions ao;
    ao.removeNewer = true;
    CHECK(h.applyAsOf(kBeforeEverything, "", ao).status.ok());
    CHECK(p.a.restoreRecordFile());
    CHECK(filesOf(p.a.root).empty());
    writeFile(p.a.root / "a.txt", randomBytes(1, 800));  // back
    CHECK(p.a.dev->pull().ok());
    CHECK(!p.a.restoreRecordFile());
    fs::remove(p.a.root / "a.txt");  // and gone again: this is a vanished disk, not the restore
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
}

// A folder where a removed file stood is not the file back (sim seed 34410: a restore stopped after its removals had made a folder
// in place of a removed file): after a restart the record still answers, so the restore's removals are journalled, not held.
TEST(empty_fix_a_folder_where_a_removed_file_stood_keeps_the_own_removal_record) {
    Pair p("empty_g3_folder");
    History h(*p.a.dev);
    ApplyOptions ao;
    ao.removeNewer = true;
    CHECK(h.applyAsOf(kBeforeEverything, "", ao).status.ok());
    CHECK(p.a.restoreRecordFile());
    CHECK(filesOf(p.a.root).empty());
    fs::create_directory(p.a.root / "a.txt");
    p.a.restart();
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(!r.value.held);
    CHECK(deletesIn(p.w.mem) > size_t(0));
}

// A publish that holds the folder uses the record for nothing, and removes it.
TEST(empty_fix_a_held_publish_removes_the_own_removal_record) {
    Pair p("empty_g3_held");
    History h(*p.a.dev);
    ApplyOptions ao;
    ao.removeNewer = true;
    CHECK(h.applyAsOf(kBeforeEverything, "", ao).status.ok());
    CHECK(p.a.restoreRecordFile());
    // A record that lists only two of the three (the third is gone and not the restore's): the folder is held.
    std::string text = "JDOWNREMOVAL1 1 " + std::to_string(realNowMs()) + "\na.txt\nb.txt\n";
    std::ofstream(p.a.state / "own-removal", std::ios::binary | std::ios::trunc) << text;
    p.a.restart();
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK(!p.a.restoreRecordFile());
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
}

// ---- G5: a hold that begins right after a restore that was stopped or cancelled says so

TEST(empty_fix_a_hold_after_a_stopped_restore_says_so_and_a_plain_one_does_not) {
    for (int where = 0; where < 3; ++where) {  // 0: killed after the last removal, 1: cancelled at the second file, 2: no restore at all
        Pair p("empty_g5_" + std::to_string(where));
        if (where < 2) {
            History h(*p.a.dev);
            ApplyOptions ao;
            ao.removeNewer = true;
            if (where == 0) h.killAt = [](const std::string &at, const std::string &path) { return at == "removed" && path == "sub/c.txt"; };
            if (where == 1) h.killAt = [](const std::string &at, const std::string &path) { return at == "removed" && path == "b.txt"; };
            CHECK(h.applyAsOf(kBeforeEverything, "", ao).cancelled);
            if (where == 1) p.unplug();  // (what the restore left is gone as well)
        } else {
            p.unplug();
        }
        p.a.restart();
        auto r = p.a.dev->publish();
        CHECK(r.ok() && r.value.held);
        CHECK_EQ(p.a.dev->holdAfterStoppedRestore(), where < 2);
        p.a.restart();  // the hold, and what began it, are remembered
        CHECK(p.a.dev->held());
        CHECK_EQ(p.a.dev->holdAfterStoppedRestore(), where < 2);
        CHECK_EQ(deletesIn(p.w.mem), size_t(0));
        p.plugIn();  // the hold ends: nothing is left of it
        CHECK(p.a.dev->publish().ok());
        CHECK(!p.a.dev->held());
        CHECK(!p.a.dev->holdAfterStoppedRestore());
        CHECK(!fs::exists(p.a.state / "hold-restore"));
        // A later emptying is not the restore's.
        p.unplug();
        CHECK(p.a.dev->publish().value.held);
        CHECK(!p.a.dev->holdAfterStoppedRestore());
    }
}

// ---- Delete All kept across walks when a listing breaks off (F1-F3)

namespace {
// A hold with the click made (shown 3), the folder otherwise empty but for a name the listing can break off at.
struct KeptSetup {
    Pair p;
    uint64_t hold = 0;
    explicit KeptSetup(const std::string &name) : p(name) {
        p.unplug();
        fs::create_directories(p.a.root / "keep");
        auto r = p.a.dev->publish();
        CHECK(r.ok() && r.value.held);
        hold = r.value.holdId;
        CHECK(p.a.dev->recordDeleteAll(3).ok());
    }
    PublishSummary brokenRoot() {
        p.a.dev->hooks.breakListing = [](const std::string &rel, size_t) { return rel.empty(); };
        auto r = p.a.dev->publish();
        p.a.dev->hooks.breakListing = nullptr;
        CHECK(r.ok());
        return r.value;
    }
};
std::string clickText(const Node &n) { return textOfFile(n.state / "delete-all"); }
}  // namespace

// Only part of the folder breaks off: the files that are known gone are deleted, the one that is not stays asked for, and the
// next good walk finishes it.
TEST(empty_kept_partial_break_in_a_subfolder_journals_the_rest_and_keeps_one) {
    Pair p("empty_f1_partial");
    p.unplug();
    fs::create_directories(p.a.root / "sub");
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    writeFile(p.a.root / "sub" / "new.txt", randomBytes(60, 300));  // (the listing of sub has a name to break at)
    p.a.dev->hooks.breakListing = [](const std::string &rel, size_t) { return rel == "sub"; };
    r = p.a.dev->publish();
    p.a.dev->hooks.breakListing = nullptr;
    CHECK(r.ok() && r.value.held);
    CHECK(r.value.heldNotRead);
    CHECK_EQ(r.value.heldFiles, uint64_t(1));
    CHECK_EQ(deletesIn(p.w.mem), size_t(2));  // a.txt and b.txt
    CHECK(p.a.recordFile());
    CHECK(p.a.dev->held());
    r = p.a.dev->publish();
    CHECK(r.ok() && !r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(3));
    CHECK(!p.a.recordFile());
    CHECK(!p.a.dev->held());
    CHECK(fs::exists(p.a.root / "sub" / "new.txt"));
}

// A subfolder the system will not list at all is not a broken listing: its recorded files are not counted, and the hold ends.
TEST(empty_kept_an_unlistable_folder_ends_the_hold_as_before) {
    if (geteuid() == 0) return;  // (root lists any folder)
    Pair p("empty_f1_unlistable");
    p.unplug();
    fs::create_directories(p.a.root / "sub");
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    fs::permissions(p.a.root / "sub", fs::perms::none);
    r = p.a.dev->publish();
    fs::permissions(p.a.root / "sub", fs::perms::owner_all);
    CHECK(r.ok() && !r.value.held);
    CHECK(!r.value.heldNotRead);
    CHECK_EQ(deletesIn(p.w.mem), size_t(2));
    CHECK(!p.a.recordFile());
    CHECK(!p.a.dev->held());
    CHECK_EQ(DeviceEmptyAccess::recorded(*p.a.dev), size_t(1));  // sub/c.txt: not known gone
}

// A file that is on the disk but was not listed is not gone: the click does not wait for it, and it is not deleted.
TEST(empty_kept_a_file_present_but_not_listed_is_skipped) {
    Pair p("empty_f1_present");
    p.unplug();
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    writeFile(p.a.root / "sub" / "c.txt", randomBytes(61, 400));  // other bytes than the recorded file
    p.a.dev->hooks.breakListing = [](const std::string &rel, size_t) { return rel == "sub"; };
    r = p.a.dev->publish();
    p.a.dev->hooks.breakListing = nullptr;
    CHECK(r.ok() && !r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(2));
    CHECK(!p.a.recordFile());
    CHECK(!p.a.dev->held());
    CHECK(p.a.dev->publish().ok());
    CHECK_EQ(deletesIn(p.w.mem), size_t(2));
    CHECK(fs::exists(p.a.root / "sub" / "c.txt"));
}

// A recorded file that is back ends the hold and takes the click with it; one made again with other bytes is never deleted.
TEST(empty_kept_a_recreated_file_ends_the_hold_and_is_never_deleted) {
    for (int sameBytes = 0; sameBytes < 2; ++sameBytes) {
        KeptSetup k("empty_f1_recreated_" + std::to_string(sameBytes));
        PublishSummary s = k.brokenRoot();
        CHECK(s.held && s.heldNotRead);
        CHECK(k.p.a.recordFile());
        if (sameBytes) {
            k.p.plugIn();
            auto r = k.p.a.dev->publish();
            CHECK(r.ok() && !r.value.held);
            CHECK(!k.p.a.recordFile() && !k.p.a.dev->held());
            CHECK_EQ(deletesIn(k.p.w.mem), size_t(0));
            CHECK_EQ(filesOf(k.p.a.root).size(), size_t(3));
        } else {
            writeFile(k.p.a.root / "a.txt", randomBytes(62, 500));
            auto r = k.p.a.dev->publish();
            CHECK(r.ok() && !r.value.held);
            CHECK_EQ(deletesIn(k.p.w.mem), size_t(2));  // b.txt and sub/c.txt, not a.txt
            CHECK(fs::exists(k.p.a.root / "a.txt"));
            CHECK(!k.p.a.recordFile() && !k.p.a.dev->held());
        }
    }
}

// A listing that always breaks off lets the click go after three kept walks, which survive a restart; the person is asked again.
TEST(empty_kept_a_listing_that_always_breaks_off_is_bounded) {
    KeptSetup k("empty_f2_bound");
    for (int walk = 1; walk <= 3; ++walk) {
        PublishSummary s = k.brokenRoot();
        CHECK(s.held && s.heldNotRead);
        CHECK_EQ(s.holdId, k.hold);
        CHECK(k.p.a.recordFile());
        CHECK(clickText(k.p.a).find(" " + std::to_string(walk) + "\n") != std::string::npos);  // the count is in the record
        if (walk == 2) {
            k.p.a.restart();  // (the count and the hold are kept)
            CHECK(k.p.a.dev->held());
            CHECK_EQ(k.p.a.dev->holdId(), k.hold);
            CHECK(k.p.a.recordFile());
        }
    }
    PublishSummary s = k.brokenRoot();  // the fourth lets it go
    CHECK(s.held && s.heldNotRead);
    CHECK_EQ(s.holdId, k.hold);
    CHECK(!k.p.a.recordFile());
    CHECK(k.p.a.dev->held());
    CHECK_EQ(deletesIn(k.p.w.mem), size_t(0));
    auto r = k.p.a.dev->publish();  // a good listing now asks again, deleting nothing
    CHECK(r.ok() && r.value.held && !r.value.heldNotRead);
    CHECK_EQ(deletesIn(k.p.w.mem), size_t(0));
    CHECK(k.p.a.dev->recordDeleteAll(3).ok());  // and a new click carries out
    r = k.p.a.dev->publish();
    CHECK(r.ok() && !r.value.held);
    CHECK_EQ(deletesIn(k.p.w.mem), size_t(3));
}

// A kept click answers only what it was shown: a file recorded after it is never deleted by it; the person is asked again.
TEST(empty_kept_a_stale_click_does_not_delete_a_file_recorded_after_it) {
    Pair p("empty_f1_stale");
    p.unplug();
    fs::create_directories(p.a.root / "sub");
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    writeFile(p.a.root / "sub" / "x.txt", randomBytes(63, 300));
    writeFile(p.a.root / "new.txt", randomBytes(64, 300));  // recorded after the click
    p.a.dev->hooks.breakListing = [](const std::string &rel, size_t) { return rel == "sub"; };
    r = p.a.dev->publish();
    p.a.dev->hooks.breakListing = nullptr;
    CHECK(r.ok() && r.value.held);
    CHECK(p.a.recordFile());
    CHECK(p.a.entry("new.txt") != nullptr);
    CHECK_EQ(deletesIn(p.w.mem), size_t(2));
    fs::remove(p.a.root / "new.txt");  // the folder is empty again (the disk went away, or the person deleted it)
    fs::remove_all(p.a.root / "sub");
    r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(2));  // no more than before: new.txt and sub/c.txt wait for the person
    CHECK(!p.a.recordFile());
    CHECK(p.a.dev->held());
}

// A click that is more than a day old is let go.
TEST(empty_kept_an_old_click_is_not_carried_out) {
    Pair p("empty_f1_old");
    int64_t now = 5000000;
    p.a.dev->hooks.clock = [&] { return now; };
    p.unplug();
    fs::create_directories(p.a.root / "keep");
    CHECK(p.a.dev->publish().value.held);
    CHECK(p.a.dev->recordDeleteAll(3).ok());
    p.a.dev->hooks.breakListing = [](const std::string &rel, size_t) { return rel.empty(); };
    CHECK(p.a.dev->publish().value.held);
    p.a.dev->hooks.breakListing = nullptr;
    CHECK(p.a.recordFile());
    now += 25LL * 3600 * 1000;
    auto r = p.a.dev->publish();
    CHECK(r.ok() && r.value.held);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
    CHECK(!p.a.recordFile());
}

// A restore's record is kept the same way, and bounded the same way.
TEST(empty_kept_a_restores_record_survives_a_broken_listing_but_not_for_ever) {
    for (int bound = 0; bound < 2; ++bound) {
        Pair p("empty_f3_own_" + std::to_string(bound));
        History h(*p.a.dev);
        ApplyOptions ao;
        ao.removeNewer = true;
        CHECK(h.applyAsOf(kBeforeEverything, "", ao).status.ok());
        CHECK(p.a.restoreRecordFile());
        fs::create_directories(p.a.root / "keep");
        p.a.restart();
        auto broken = [&] {
            p.a.dev->hooks.breakListing = [](const std::string &rel, size_t) { return rel.empty(); };
            auto r = p.a.dev->publish();
            p.a.dev->hooks.breakListing = nullptr;
            CHECK(r.ok());
            return r.value;
        };
        const int walks = bound ? 4 : 1;
        for (int i = 0; i < walks; ++i) {
            PublishSummary s = broken();
            CHECK(!s.held);
            CHECK_EQ(deletesIn(p.w.mem), size_t(0));
            CHECK_EQ(p.a.restoreRecordFile(), i < 3);
        }
        auto r = p.a.dev->publish();
        if (bound) {
            CHECK(r.ok() && r.value.held);  // let go: the emptying is asked about
            CHECK_EQ(deletesIn(p.w.mem), size_t(0));
        } else {
            CHECK(r.ok() && !r.value.held);  // kept: the restore's own removal goes out
            CHECK_EQ(deletesIn(p.w.mem), size_t(3));
            CHECK(!p.a.restoreRecordFile());
        }
    }
}
