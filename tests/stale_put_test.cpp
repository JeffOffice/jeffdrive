// A computer publishes what a person wrote and nothing else. After a stop in the middle of a pull, a lost snapshot or journal
// cache, or a new identity, what the snapshot says about a file may be older than the file: these tests cover the records
// that say so (the placement record, the doubt marker) and what a publish does with a file it cannot show a person wrote.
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
#include "gcguard.h"
#include "history.h"
#include "memstore.h"
#include "platform.h"
#include "policy.h"
#include "sim/sim.h"

namespace jd {
// Tests only: the entries of a device's snapshot.
struct DevicePutAccess {
    static Device::Entry *entry(Device &d, const std::string &p) {
        auto it = d.snap_.files.find(p);
        return it == d.snap_.files.end() ? nullptr : &it->second;
    }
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
    size_t doubtMax = 0;  // Options::doubtMax for the next restart()
    Node(const fs::path &base, const std::string &name, ObjectStore &s) : root(base / name / "folder"), state(base / name / "state"), store(&s) {
        fs::create_directories(root);
        restart();
    }
    void restart() {
        Device::Options o;
        o.displayName = root.parent_path().filename().string();
        o.reserveBytes = 1 << 20;
        o.doubtMax = doubtMax;
        dev.reset(new Device(*store, root, state, o));
    }
    void sync() { CHECK(dev->sync().ok()); }
    auto *entry(const std::string &p) { return DevicePutAccess::entry(*dev, p); }
    bool placingFile() const { return fs::exists(state / "placing"); }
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

size_t putsIn(ObjectStore &store) {
    size_t n = 0;
    for (const Batch &b : allBatches(store))
        for (const Change &c : b.changes) n += c.kind == Change::Put;
    return n;
}

std::set<std::string> filesOf(const fs::path &root) {
    std::set<std::string> out;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_regular_file()) out.insert(fs::relative(it->path(), root).generic_string());
    return out;
}

// The version of the path the drive shows.
VersionId driveVersion(ObjectStore &store, const std::string &path) {
    DriveState ds;
    for (Batch &b : allBatches(store)) ds.addBatch(std::move(b));
    const State st = ds.state();  // state() returns by value: an iterator into it would dangle
    auto it = st.files.find(path);
    return it == st.files.end() ? VersionId() : it->second.version;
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
    // B edits `path`; A has not heard of it yet.
    void bEdits(const std::string &path, uint64_t seed) {
        writeFile(b.root / path, randomBytes(seed, 1000 + seed));
        b.sync();
    }
};

}  // namespace

// ---- S1: the placement record

// A pull that was stopped after it renamed a file and before it saved the snapshot: the file is the drive's newer version, and
// the snapshot still names the older one. Without the record the next publish takes the newer bytes for an edit of the older
// version and puts them as that.
TEST(put_a_pull_stopped_after_a_rename_is_known_at_the_next_open_and_nothing_is_put) {
    Pair p("put_s1_after_rename");
    p.bEdits("f1.txt", 10);
    const VersionId newest = driveVersion(p.w.mem, "f1.txt");
    p.a.dev->hooks.afterDiskChange = [](const std::string &) { return true; };
    CHECK(!p.a.dev->pull().ok());
    CHECK(p.a.placingFile());
    CHECK(readFile(p.a.root / "f1.txt") == randomBytes(10, 1010));
    const size_t puts = putsIn(p.w.mem);
    p.a.restart();
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.batchesWritten, uint64_t(0));
    CHECK_EQ(putsIn(p.w.mem), puts);
    CHECK(p.a.entry("f1.txt") && p.a.entry("f1.txt")->version == newest);
    CHECK(!p.a.entry("f1.txt")->unverified);  // the scan looked at the file and stamped it
    CHECK(!p.a.placingFile());
    p.a.sync();
    p.b.sync();
    CHECK(filesOf(p.a.root) == filesOf(p.b.root));
    for (const std::string &f : filesOf(p.a.root)) CHECK(f.find("(changed on") == std::string::npos);
}

TEST(put_a_stop_before_any_rename_leaves_no_trace_and_the_record_is_dropped) {
    for (int where = 0; where < 2; ++where) {
        Pair p(where ? "put_s1_durable" : "put_s1_restored");
        p.bEdits("f1.txt", 11);
        const VersionId old = p.a.entry("f1.txt")->version;
        if (where) p.a.dev->hooks.stopAfterGroupDurable = [] { return true; };
        else p.a.dev->hooks.stopAfterGroupRestored = [] { return true; };
        CHECK(!p.a.dev->pull().ok());
        CHECK_EQ(p.a.placingFile(), where == 1);  // the record is written once the group is durable, before the first rename
        p.a.restart();
        auto r = p.a.dev->publish();
        CHECK(r.ok());
        CHECK_EQ(r.value.batchesWritten, uint64_t(0));
        CHECK(p.a.entry("f1.txt")->version == old);  // the file was never replaced: the record matches nothing
        CHECK(readFile(p.a.root / "f1.txt") == randomBytes(1, 900));
        CHECK(!p.a.placingFile());
        p.a.sync();
        CHECK(readFile(p.a.root / "f1.txt") == randomBytes(11, 1011));
    }
}

// Two files in one group, stopped after the first rename: each file is judged by its own record.
TEST(put_a_group_stopped_between_two_renames_records_the_first_and_ignores_the_second) {
    Pair p("put_s1_two");
    writeFile(p.b.root / "f1.txt", randomBytes(21, 1021));
    writeFile(p.b.root / "f2.txt", randomBytes(22, 1022));
    p.b.sync();
    const VersionId new1 = driveVersion(p.w.mem, "f1.txt"), old2 = p.a.entry("f2.txt")->version;
    p.a.dev->hooks.afterDiskChange = [](const std::string &) { return true; };
    CHECK(!p.a.dev->pull().ok());
    p.a.restart();
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.batchesWritten, uint64_t(0));
    CHECK(p.a.entry("f1.txt")->version == new1);
    CHECK(p.a.entry("f2.txt")->version == old2);
    CHECK(readFile(p.a.root / "f2.txt") == randomBytes(2, 1100));
}

TEST(put_a_record_whose_file_has_another_time_or_identity_is_ignored) {
    for (int how = 0; how < 2; ++how) {
        Pair p(how ? "put_s1_identity" : "put_s1_time");
        p.bEdits("f1.txt", 31);
        const VersionId old = p.a.entry("f1.txt")->version;
        p.a.dev->hooks.afterDiskChange = [](const std::string &) { return true; };
        CHECK(!p.a.dev->pull().ok());
        if (how == 0) {
            setModifiedTime(p.a.root / "f1.txt", 1600000000000LL);  // another time: not the file the pull placed
        } else {
            const Bytes mine = readFile(p.a.root / "f1.txt");  // a new file of the same size and time: another identity
            const int64_t at = fileFacts(p.a.root / "f1.txt").mtimeMs;
            { std::ofstream o(p.a.root / "f1.new", std::ios::binary); o.write(reinterpret_cast<const char *>(mine.data()), std::streamsize(mine.size())); }
            setModifiedTime(p.a.root / "f1.new", at);
            fs::rename(p.a.root / "f1.new", p.a.root / "f1.txt");  // (while the old file still lives, so the number is another)
        }
        p.a.restart();
        CHECK(p.a.dev->open().ok());
        CHECK(p.a.entry("f1.txt")->version == old);
        CHECK(!p.a.placingFile());
    }
}

// The record is removed only after a snapshot holding its entries has been saved.
TEST(put_the_record_stays_until_the_snapshot_that_holds_its_entries_is_saved) {
    Pair p("put_s1_kept");
    p.bEdits("f1.txt", 41);
    const VersionId newest = driveVersion(p.w.mem, "f1.txt");
    p.a.dev->hooks.afterDiskChange = [](const std::string &) { return true; };
    CHECK(!p.a.dev->pull().ok());
    fs::create_directory(p.a.state / "snapshot.tmp");  // the save cannot be written
    p.a.restart();
    CHECK(p.a.dev->open().ok());
    CHECK(p.a.entry("f1.txt")->version == newest);  // known in memory
    CHECK(p.a.placingFile());                        // and still written down: the snapshot on the disk does not hold it
    p.a.restart();
    CHECK(p.a.dev->open().ok());                     // a second stop: the entry is made again from the record
    CHECK(p.a.entry("f1.txt")->version == newest);
    fs::remove_all(p.a.state / "snapshot.tmp");
    p.a.restart();
    CHECK(p.a.dev->open().ok());
    CHECK(p.a.entry("f1.txt")->version == newest);
    CHECK(!p.a.placingFile());
    p.a.restart();
    CHECK(p.a.dev->open().ok());
    CHECK(p.a.entry("f1.txt")->version == newest);  // the snapshot on the disk now holds it
}

// A record that cannot be written stops the group before it renames anything.
TEST(put_a_record_that_cannot_be_written_stops_the_group_before_any_rename) {
    Pair p("put_s1_unwritable");
    p.bEdits("f1.txt", 51);
    fs::create_directory(p.a.state / "placing.tmp");
    CHECK(!p.a.dev->pull().ok());
    CHECK(readFile(p.a.root / "f1.txt") == randomBytes(1, 900));
    for (const auto &e : fs::directory_iterator(p.a.root)) CHECK(e.path().filename().string().compare(0, 4, ".jd-") != 0);
    fs::remove_all(p.a.state / "placing.tmp");
    p.a.sync();
    CHECK(readFile(p.a.root / "f1.txt") == randomBytes(51, 1051));
}

// A computer that is not stopped never has the record after a pull, and a sync with nothing to do writes none.
TEST(put_a_healthy_pull_leaves_no_record_and_a_quiet_sync_makes_none) {
    Pair p("put_s1_healthy");
    p.bEdits("f1.txt", 61);
    p.a.sync();
    CHECK(!p.a.placingFile());
    p.a.sync();
    CHECK(!p.a.placingFile());
    CHECK(readFile(p.a.root / "f1.txt") == randomBytes(61, 1061));
}

// ---- S2: the doubt marker

namespace {

std::string textOf(const fs::path &p) {
    const Bytes b = readFile(p);
    return std::string(b.begin(), b.end());
}

bool markerAll(const fs::path &state) { return textOf(state / "doubt").find("\nall\n") != std::string::npos; }

// The batch objects of one computer, the newest damaged (its magic broken, so it is damaged whatever the batch holds).
void damageNewestBatch(MemStore &mem, const DeviceId &d) {
    const std::string prefix = journalPrefix(d);
    std::string last;
    for (const auto &kv : mem.objects)
        if (kv.first.compare(0, prefix.size(), prefix) == 0) last = std::max(last, kv.first);
    CHECK(!last.empty());
    Bytes &b = mem.objects[last];
    b[0] ^= 0x55;
}

}  // namespace

TEST(put_a_computer_that_finds_no_usable_snapshot_writes_the_marker_before_any_decision_and_one_walk_ends_it) {
    for (int how = 0; how < 3; ++how) {
        Pair p("put_s2_lost_" + std::to_string(how));
        CHECK(!fs::exists(p.a.state / "doubt"));  // healthy: never made
        if (how == 0) fs::remove(p.a.state / "snapshot");
        else if (how == 1) { std::ofstream o(p.a.state / "snapshot", std::ios::binary); o << "JDSNAP not a snapshot"; }
        else { Bytes s = readFile(p.a.state / "snapshot"); s.resize(s.size() - 7); std::ofstream o(p.a.state / "snapshot", std::ios::binary | std::ios::trunc); o.write(reinterpret_cast<const char *>(s.data()), std::streamsize(s.size())); }
        p.a.restart();
        CHECK(p.a.dev->open().ok());
        CHECK(fs::exists(p.a.state / "doubt") && markerAll(p.a.state));
        auto r = p.a.dev->publish();
        CHECK(r.ok());
        CHECK_EQ(r.value.batchesWritten, uint64_t(0));  // (nothing was written by a person)
        CHECK(!fs::exists(p.a.state / "doubt"));  // every path was decided
    }
}

TEST(put_a_retired_identity_puts_every_path_in_doubt_before_the_entries_are_rewritten) {
    Pair p("put_s2_retire");
    writeFile(p.a.root / "g.txt", randomBytes(70, 800));
    p.a.sync();
    const DeviceId old = p.a.dev->id();
    damageNewestBatch(p.w.mem, old);
    p.a.restart();
    CHECK(p.a.dev->verify().ok());  // (reads every journal again, the cache too)
    CHECK(p.a.dev->id() != old);
    CHECK(fs::exists(p.a.state / "doubt") && markerAll(p.a.state));
    CHECK(p.a.dev->publish().ok());
    CHECK(!fs::exists(p.a.state / "doubt"));
}

TEST(put_a_record_of_a_pull_or_a_marker_that_cannot_be_read_puts_every_path_in_doubt) {
    for (int how = 0; how < 4; ++how) {
        Pair p("put_s2_unreadable_" + std::to_string(how));
        if (how == 0) { std::ofstream o(p.a.state / "placing", std::ios::binary); o << "garbage that is no record"; }
        else if (how == 1) { std::ofstream o(p.a.state / "doubt", std::ios::binary); o << "JDDOUBT 1\nset\n+f1.txt\n"; }  // torn: no end
        else if (how == 2) { std::ofstream o(p.a.state / "doubt", std::ios::binary); o << "something else"; }
        else fs::create_directory(p.a.state / "doubt");  // a name that cannot be read as a file
        p.a.restart();
        CHECK(p.a.dev->open().ok());
        if (how == 0) { CHECK(markerAll(p.a.state)); CHECK(!fs::exists(p.a.state / "placing")); }
        else CHECK(fs::exists(p.a.state / "doubt"));  // (kept as it was until a walk has decided every path)
        // (what a damaged marker means is in force: every path is in doubt)
        writeFile(p.a.root / "f2.txt", randomBytes(95, 1195));  // a person's edit, with another computer's newer file at the name
        writeFile(p.b.root / "f2.txt", randomBytes(96, 1196));
        p.b.sync();
        CHECK(p.a.dev->publish().ok());
        CHECK(fs::exists(p.a.root / "f2 (kept copy 1).txt"));
        // it ends only when a walk has decided every path
        CHECK(p.a.dev->publish().ok());
        CHECK(!fs::exists(p.a.state / "doubt"));
    }
}

TEST(put_a_healthy_computer_never_makes_the_marker_and_a_quiet_sync_writes_nothing_in_the_state_folder) {
    Pair p("put_s2_healthy");
    p.a.restart();
    // The files changed a moment ago (same size and modification time, a new change time), as when a computer is busy and a sync follows
    // right after a write. A look inside the change-time window (kRacyChangeMs) reads them again and saves the snapshot: that is the
    // engine's rule, and it holds until a look is made past the window. So the clock is set past it: the first sync below settles the
    // files and the next ones are quiet, however fast or slow this machine runs.
    for (const char *f : {"f1.txt", "f2.txt", "f3.txt"}) CHECK(setModifiedTime(p.a.root / f, fileFacts(p.a.root / f).mtimeMs));
    p.a.dev->hooks.clock = [] { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() + 100000; };
    CHECK(p.a.dev->open().ok());
    CHECK(!fs::exists(p.a.state / "doubt") && !fs::exists(p.a.state / "placing"));
    p.a.sync();
    const Bytes snap = readFile(p.a.state / "snapshot");
    const uint64_t inode = fileFacts(p.a.state / "snapshot").inode;
    std::set<std::string> names;
    for (const auto &e : fs::directory_iterator(p.a.state)) names.insert(e.path().filename().string());
    p.a.sync();
    p.a.sync();
    CHECK(!fs::exists(p.a.state / "doubt") && !fs::exists(p.a.state / "placing"));
    CHECK(readFile(p.a.state / "snapshot") == snap && fileFacts(p.a.state / "snapshot").inode == inode);
    std::set<std::string> after;
    for (const auto &e : fs::directory_iterator(p.a.state)) after.insert(e.path().filename().string());
    CHECK(after == names);
}

// What a walk could not look at stays in doubt; the rest ends. The marker is not rewritten when nothing in it changes.
TEST(put_a_path_the_walk_could_not_decide_stays_in_doubt_and_ends_when_a_later_walk_decides_it) {
    Pair p("put_s2_per_path");
    writeFile(p.a.root / "d/x.dat", randomBytes(80, 700));
    writeFile(p.a.root / "e/y.dat", randomBytes(81, 700));
    p.a.sync();
    auto lose = [&] {
        fs::remove(p.a.state / "snapshot");
        p.a.restart();
    };
    // held back by the caller
    lose();
    CHECK(p.a.dev->publish({"f1.txt"}).ok());
    CHECK(textOf(p.a.state / "doubt").find("+f1.txt\n") != std::string::npos && !markerAll(p.a.state));
    CHECK(textOf(p.a.state / "doubt").find("f2.txt") == std::string::npos);
    const uint64_t inode = fileFacts(p.a.state / "doubt").inode;
    CHECK(p.a.dev->publish({"f1.txt"}).ok());
    CHECK_EQ(fileFacts(p.a.state / "doubt").inode, inode);  // not rewritten: nothing in it changed
    CHECK(p.a.dev->publish().ok());
    CHECK(!fs::exists(p.a.state / "doubt"));
    // a folder left out, then a folder that will not list
    lose();
    p.a.dev->setLeaveOut({"d"});
    CHECK(p.a.dev->publish().ok());
    CHECK(textOf(p.a.state / "doubt").find("+d/\n") != std::string::npos);
    CHECK(textOf(p.a.state / "doubt").find("e/") == std::string::npos);
    p.a.dev->setLeaveOut({});
    CHECK(p.a.dev->publish().ok());
    CHECK(!fs::exists(p.a.state / "doubt"));
    lose();
    p.a.dev->hooks.breakListing = [](const std::string &rel, size_t listed) { return rel == "e" && listed == 0; };
    CHECK(p.a.dev->publish().ok());
    CHECK(textOf(p.a.state / "doubt").find("+e/\n") != std::string::npos);
    p.a.dev->hooks.breakListing = nullptr;
    CHECK(p.a.dev->publish().ok());
    CHECK(!fs::exists(p.a.state / "doubt"));
    // a listing of the top folder that breaks keeps all of it
    lose();
    p.a.dev->hooks.breakListing = [](const std::string &rel, size_t listed) { return rel.empty() && listed == 1; };
    CHECK(p.a.dev->publish().ok());
    CHECK(markerAll(p.a.state));
    p.a.dev->hooks.breakListing = nullptr;
    CHECK(p.a.dev->publish().ok());
    CHECK(!fs::exists(p.a.state / "doubt"));
}

// A path this program pulled in the window is no longer in doubt (it is kept in the file until a walk has ended it).
TEST(put_a_path_this_program_pulled_or_put_since_is_no_longer_in_doubt) {
    Pair p("put_s2_done");
    p.bEdits("f1.txt", 90);
    fs::remove(p.a.state / "snapshot");
    p.a.restart();
    CHECK(p.a.dev->pull().ok());
    CHECK(readFile(p.a.root / "f1.txt") == randomBytes(90, 1090));
    CHECK(textOf(p.a.state / "doubt").find("-f1.txt\n") != std::string::npos);
    CHECK(markerAll(p.a.state));
    p.a.restart();  // (the snapshot was saved by the pull: nothing is lost this time)
    CHECK(p.a.dev->open().ok());
    CHECK(markerAll(p.a.state) && textOf(p.a.state / "doubt").find("-f1.txt\n") != std::string::npos);
    CHECK(p.a.dev->publish().ok());
    CHECK(!fs::exists(p.a.state / "doubt"));
}

// ---- S3: what a publish does with a file it cannot show a person wrote

namespace {

// The first version of a path with this many bytes, as the drive holds it.
VersionId versionWithSize(ObjectStore &store, const std::string &path, uint64_t size) {
    for (const Batch &b : allBatches(store))
        for (uint32_t i = 0; i < b.changes.size(); ++i) {
            const Change &c = b.changes[i];
            if (c.kind != Change::Put || c.path != path || c.recipe.size != size) continue;
            VersionId v;
            v.device = b.device;
            v.sequence = b.sequence;
            v.index = i;
            return v;
        }
    return VersionId();
}

size_t keptCopiesIn(const fs::path &root) {
    size_t n = 0;
    for (const std::string &f : filesOf(root)) n += f.find("(kept copy") != std::string::npos;
    return n;
}

bool anyNested(const fs::path &root) {
    for (const std::string &f : filesOf(root)) {
        const size_t a = f.find("(kept copy");
        if (a != std::string::npos && f.find("(kept copy", a + 1) != std::string::npos) return true;
    }
    return false;
}

// A holds the first edit of f1 (1010 bytes) and has lost its snapshot; the drive's f1 is newer (v2, 1020 bytes) or deleted.
struct Lost {
    Pair p;
    explicit Lost(const std::string &name, bool deleted = false) : p(name) {
        p.bEdits("f1.txt", 10);  // v1 (1010 bytes)
        p.a.sync();              // A has v1
        if (deleted) {
            fs::remove(p.b.root / "f1.txt");
            p.b.sync();
        } else {
            p.bEdits("f1.txt", 20);  // v2 (1020 bytes)
        }
        fs::remove(p.a.state / "snapshot");
        p.a.restart();
    }
};

}  // namespace

// enc 5: the snapshot is gone, the file is an older version the drive still holds, and another computer deleted the path.
TEST(put_enc5_a_lost_snapshot_does_not_bring_back_a_file_another_computer_deleted) {
    Lost l("put_s3_enc5", true);
    const size_t puts = putsIn(l.p.w.mem);
    auto r = l.p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(putsIn(l.p.w.mem), puts);
    CHECK_EQ(r.value.batchesWritten, uint64_t(0));
    CHECK_EQ(r.value.keptCopies, uint64_t(0));
    CHECK(l.p.a.dev->pull().ok());
    CHECK(!fs::exists(l.p.a.root / "f1.txt"));  // followed the drive: the file goes (its bytes are in History)
    l.p.b.sync();
    CHECK(!fs::exists(l.p.b.root / "f1.txt"));
    CHECK(filesOf(l.p.a.root) == filesOf(l.p.b.root));
    CHECK_EQ(deletesIn(l.p.w.mem), size_t(1));
}

// O2, and "a person restores an old copy by hand": older bytes the drive holds are replaced by the drive's file, quietly.
TEST(put_a_person_restoring_an_old_copy_by_hand_in_a_doubt_window_is_followed_to_the_drives_file) {
    Lost l("put_s3_by_hand");
    const size_t puts = putsIn(l.p.w.mem);
    auto r = l.p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(putsIn(l.p.w.mem), puts);
    CHECK_EQ(r.value.keptCopies, uint64_t(0));
    CHECK(l.p.a.dev->pull().ok());
    CHECK(readFile(l.p.a.root / "f1.txt") == randomBytes(20, 1020));
    CHECK_EQ(keptCopiesIn(l.p.a.root), size_t(0));
    // the older bytes are still in History
    const VersionId v1 = versionWithSize(l.p.w.mem, "f1.txt", 1010);
    CHECK(!v1.none());
    History h(*l.p.a.dev);
    auto page = h.versions("f1.txt", 0, 10);
    CHECK(page.ok());
    bool found = false;
    for (const VersionInfo &vi : page.value.items) found = found || vi.id == v1;
    CHECK(found);
}

// The same file on a computer with a trusted entry and no doubt: today's rules (a person's edit is put).
TEST(put_a_computer_not_in_doubt_publishes_an_edit_to_old_bytes_as_today) {
    Pair p("put_s3_healthy_old");
    p.bEdits("f1.txt", 10);
    p.a.sync();  // A has v1
    p.bEdits("f1.txt", 20);
    writeFile(p.a.root / "f1.txt", randomBytes(1, 900));  // a person writes the very first bytes back
    const size_t puts = putsIn(p.w.mem);
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(putsIn(p.w.mem), puts + 1);
    CHECK(!fs::exists(p.a.state / "doubt"));
}

// O1: bytes equal to the drive's file at that name are not put.
TEST(put_bytes_equal_to_the_drives_file_are_not_put_and_the_record_becomes_that_version) {
    Lost l("put_s3_o1");
    writeFile(l.p.a.root / "f1.txt", randomBytes(20, 1020));  // a copy of the drive's newest, made by hand
    const size_t puts = putsIn(l.p.w.mem);
    auto r = l.p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(putsIn(l.p.w.mem), puts);
    CHECK_EQ(r.value.adopted, uint64_t(1));
    CHECK(l.p.a.entry("f1.txt") && l.p.a.entry("f1.txt")->version == driveVersion(l.p.w.mem, "f1.txt"));
    CHECK(l.p.a.dev->pull().ok());
    CHECK(readFile(l.p.a.root / "f1.txt") == randomBytes(20, 1020));
}

// Equal bytes with another executable flag, with the record in doubt: the flag is as likely a stale one as a person's change, so the drive's
// flag is adopted and nothing is put (review F1; before it, the flag was put over the drive's).
TEST(put_equal_bytes_with_another_flag_follow_the_drives_flag_and_are_not_put) {
    if (!hasExecutableFlag()) return;
    Lost l("put_s3_flag");
    writeFile(l.p.a.root / "f1.txt", randomBytes(20, 1020));
    setExecutable(l.p.a.root / "f1.txt", true);
    const size_t puts = putsIn(l.p.w.mem);
    auto r = l.p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(putsIn(l.p.w.mem), puts);
    CHECK_EQ(r.value.keptCopies, uint64_t(0));
    CHECK(!fileFacts(l.p.a.root / "f1.txt").executable);  // the drive's file has no flag
    CHECK(readFile(l.p.a.root / "f1.txt") == randomBytes(20, 1020));
}

// B6: an older version whose pieces the bucket no longer has is no safe copy: the bytes are the person's, and are kept.
TEST(put_older_bytes_whose_pieces_are_gone_from_the_bucket_are_kept_not_followed) {
    Lost l("put_s3_b6");
    const VersionId v1 = versionWithSize(l.p.w.mem, "f1.txt", 1010);
    for (const Batch &b : allBatches(l.p.w.mem))
        for (const Change &c : b.changes)
            if (c.kind == Change::Put && c.path == "f1.txt" && c.recipe.size == 1010)
                for (const Fingerprint &n : b.packs) l.p.w.mem.objects.erase(packKeyOfName(n));
    CHECK(!v1.none());
    const size_t puts = putsIn(l.p.w.mem);
    auto r = l.p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.keptCopies, uint64_t(1));
    CHECK_EQ(putsIn(l.p.w.mem), puts + 1);  // the bytes, at the kept name
    CHECK(readFile(l.p.a.root / "f1 (kept copy 1).txt") == randomBytes(10, 1010));
    CHECK(l.p.a.dev->pull().ok());
    CHECK(readFile(l.p.a.root / "f1.txt") == randomBytes(20, 1020));
}

// O5: bytes the drive has never seen, another file at the name: the drive's file keeps the name, the bytes become a kept copy.
TEST(put_new_bytes_on_a_computer_in_doubt_beside_a_different_drive_file_become_a_kept_copy) {
    Pair p("put_s3_o5");
    p.bEdits("f1.txt", 10);                                 // the drive's f1 is B's
    writeFile(p.a.root / "f1.txt", randomBytes(77, 777));   // A's own edit of the older f1, never published
    fs::remove(p.a.state / "snapshot");
    p.a.restart();
    std::vector<std::pair<std::string, std::string>> told;
    p.a.dev->observer.kept = [&](const std::string &path, const std::string &as, bool cut) { told.push_back({path, as}); CHECK(!cut); };
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.keptCopies, uint64_t(1));
    CHECK_EQ(told.size(), size_t(1));
    CHECK(told.size() == 1 && told[0].first == "f1.txt" && told[0].second == "f1 (kept copy 1).txt");
    CHECK(readFile(p.a.root / "f1 (kept copy 1).txt") == randomBytes(77, 777));
    CHECK(!fs::exists(p.a.root / "f1.txt"));
    CHECK(p.a.dev->pull().ok());
    CHECK(readFile(p.a.root / "f1.txt") == randomBytes(10, 1010));
    p.b.sync();
    p.a.sync();
    CHECK(filesOf(p.a.root) == filesOf(p.b.root));
    CHECK(readFile(p.b.root / "f1 (kept copy 1).txt") == randomBytes(77, 777));
    for (const std::string &f : filesOf(p.a.root)) CHECK(f.find("(changed on") == std::string::npos);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
}

// A kept copy whose pieces are the drive's own, in a pack a cleaner has named: the before-check hits, the copy is stored in a new pack, and
// the next walk makes it; the drive keeps its file and the pack is not written again.
TEST(put_a_kept_copy_whose_pieces_are_in_a_pack_a_cleaner_named_is_stored_in_a_new_pack) {
    World w("put_gc_kept");
    DeviceId cleaner{};
    cleaner[0] = 9;
    CHECK(writePolicy(w.mem, nullptr, cleaner, 30).ok());
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    const Bytes big = randomBytes(10, 3000000);
    Bytes bigTail = big;
    const Bytes tail = randomBytes(11, 600000);
    bigTail.insert(bigTail.end(), tail.begin(), tail.end());
    writeFile(a.root / "f1.txt", randomBytes(1, 900));
    a.sync();
    b.sync();
    a.sync();
    writeFile(b.root / "f1.txt", big);   // the drive's f1 is B's
    b.sync();
    a.sync();   // A has the drive's f1 and knows its pack
    std::map<std::string, Bytes> before;
    IntentBody body;
    for (const auto &kv : w.mem.objects)
        if (kv.first.compare(0, 6, "packs/") == 0) {
            before[kv.first] = kv.second;
            Fingerprint n;
            CHECK(packNameOfKey(kv.first, n));
            body.packs.push_back(n);
        }
    CHECK(w.mem.put(intentKey(cleaner, 1), encodeIntent(body, cleaner, 1, nullptr)).ok());
    writeFile(a.root / "f1.txt", bigTail);   // A's own edit of the older f1 (a kept copy): the drive's bytes and a tail
    writeFile(a.root / "g.txt", bigTail);   // a new name: its first pieces are the drive's, in a named pack
    fs::remove(a.state / "snapshot");
    a.restart();
    for (int i = 0; i < 3; ++i) a.sync();
    b.sync();
    a.sync();
    CHECK(readFile(a.root / "g.txt") == bigTail);
    CHECK(readFile(b.root / "g.txt") == bigTail);
    CHECK(filesOf(a.root) == filesOf(b.root));
    for (const auto &kv : before) CHECK(w.mem.objects[kv.first] == kv.second);
    size_t packsNow = 0;
    for (const auto &kv : w.mem.objects) packsNow += kv.first.compare(0, 6, "packs/") == 0 ? 1 : 0;
    CHECK(packsNow >= before.size() + 2);   // the tail, and the reused pieces stored again
    for (const Batch &bt : allBatches(w.mem))
        for (const Fingerprint &n : bt.packs) CHECK(w.mem.objects.count(packKeyOfName(n)) == 1);
}

// An ordinary edit of the drive's own file, on a computer in doubt and no journal damaged: put as always.
TEST(put_an_edit_of_the_drives_current_file_on_a_computer_in_doubt_is_put_at_its_name) {
    Pair p("put_s3_edit");
    fs::remove(p.a.state / "snapshot");
    p.a.restart();
    writeFile(p.a.root / "f1.txt", randomBytes(78, 778));
    const size_t puts = putsIn(p.w.mem);
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.keptCopies, uint64_t(0));
    CHECK_EQ(putsIn(p.w.mem), puts + 1);
    CHECK(readFile(p.a.root / "f1.txt") == randomBytes(78, 778));
}

// B1 and O6: a damaged journal alone makes no kept copy; a new name nobody knows is put as a new file.
TEST(put_a_damaged_journal_alone_never_makes_a_kept_copy_and_a_new_name_is_put) {
    Pair p("put_s3_o6");
    writeFile(p.b.root / "bb.txt", randomBytes(5, 500));
    p.b.sync();
    damageNewestBatch(p.w.mem, p.b.dev->id());  // A has not read it: its journal is damaged where A will meet it
    fs::remove(p.a.state / "snapshot");
    p.a.restart();
    writeFile(p.a.root / "brand-new.txt", randomBytes(79, 790));
    const size_t puts = putsIn(p.w.mem);
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(!r.value.damagedJournalKeys.empty());
    CHECK_EQ(r.value.keptCopies, uint64_t(0));
    CHECK_EQ(putsIn(p.w.mem), puts + 1);
    CHECK(fs::exists(p.a.root / "brand-new.txt"));
    // with a damaged journal, an edit of a file the drive shows is kept beside it (the drive's record may be cut)
    writeFile(p.a.root / "f1.txt", randomBytes(80, 801));
    fs::remove(p.a.state / "snapshot");
    p.a.restart();
    r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.keptCopies, uint64_t(1));
}

// B3: a kept copy is never kept again, and a retry after a failed publish reuses the copy already made.
TEST(put_a_kept_copy_is_never_kept_again_and_a_retry_reuses_the_copy_already_made) {
    Pair p("put_s3_nest");
    p.bEdits("f1.txt", 10);
    writeFile(p.a.root / "f1.txt", randomBytes(81, 811));
    fs::remove(p.a.state / "snapshot");
    p.a.restart();
    p.a.dev->hooks.stopAfterPacks = [] { return true; };  // the batch is never written: the publish fails after the rename
    CHECK(!p.a.dev->publish().ok());
    CHECK(fs::exists(p.a.root / "f1 (kept copy 1).txt"));
    for (int round = 0; round < 3; ++round) {
        p.a.restart();
        p.a.dev->hooks.stopAfterPacks = [] { return true; };
        CHECK(!p.a.dev->publish().ok());
        CHECK(!anyNested(p.a.root));
        CHECK_EQ(keptCopiesIn(p.a.root), size_t(1));
    }
    p.a.restart();
    CHECK(p.a.dev->publish().ok());
    CHECK_EQ(keptCopiesIn(p.a.root), size_t(1));
    CHECK(!anyNested(p.a.root));
    CHECK(readFile(p.a.root / "f1 (kept copy 1).txt") == randomBytes(81, 811));
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
}

// B2: a stop at any point between the rename, the batch, and the snapshot journals no Delete nobody made.
TEST(put_a_stop_at_any_point_of_a_kept_copy_journals_no_delete) {
    for (int where = 0; where < 4; ++where) {
        Pair p("put_s3_b2_" + std::to_string(where));
        writeFile(p.b.root / "bb.txt", randomBytes(5, 500));
        p.b.sync();
        damageNewestBatch(p.w.mem, p.b.dev->id());          // the drive's record may be cut: an edit beside the drive's file is kept
        { std::ofstream o(p.a.state / "placing", std::ios::binary); o << "garbage"; }  // every path in doubt, entries verified
        p.a.restart();
        writeFile(p.a.root / "f1.txt", randomBytes(82, 821));  // edit of the drive's own current file
        if (where == 0) p.a.dev->hooks.stopAfterPacks = [] { return true; };
        else if (where == 1) p.a.dev->hooks.stopBeforeCacheWrite = [] { return true; };
        else if (where == 2) p.a.dev->hooks.stopAfterBatch = [](size_t) { return true; };
        else p.a.dev->hooks.stopBeforeSnapshot = [] { return true; };
        CHECK(!p.a.dev->publish().ok());
        CHECK(fs::exists(p.a.root / "f1 (kept copy 1).txt"));
        p.a.restart();
        for (int i = 0; i < 3; ++i) {
            CHECK(p.a.dev->publish().ok());
            CHECK(p.a.dev->pull().ok());
        }
        CHECK_EQ(deletesIn(p.w.mem), size_t(0));
        CHECK_EQ(keptCopiesIn(p.a.root), size_t(1));
        CHECK(!anyNested(p.a.root));
        CHECK(readFile(p.a.root / "f1 (kept copy 1).txt") == randomBytes(82, 821));
        CHECK(readFile(p.a.root / "f1.txt") == randomBytes(1, 900));  // the drive's file has the name
        p.b.sync();
        CHECK(readFile(p.b.root / "f1 (kept copy 1).txt") == randomBytes(82, 821));
    }
}

// enc 38: a retired identity, an edit behind the damaged batch, another computer's newer head: the edit is a kept copy.
TEST(put_enc38_an_edit_lost_behind_a_damaged_batch_is_kept_beside_another_computers_newer_file) {
    Pair p("put_s3_enc38");
    writeFile(p.a.root / "x.txt", randomBytes(30, 800));
    p.a.sync();
    p.b.sync();
    p.bEdits("x.txt", 31);
    writeFile(p.a.root / "x.txt", randomBytes(32, 1500));
    damageNewestBatch(p.w.mem, p.a.dev->id());  // A's put of x.txt is behind a damaged batch
    const DeviceId old = p.a.dev->id();
    p.a.restart();
    CHECK(p.a.dev->verify().ok());  // (reads every journal again, the cache too: the damaged batch is met)
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK(p.a.dev->id() != old);
    CHECK_EQ(r.value.keptCopies, uint64_t(1));
    CHECK(readFile(p.a.root / "x (kept copy 1).txt") == randomBytes(32, 1500));
    CHECK(p.a.dev->pull().ok());
    CHECK(readFile(p.a.root / "x.txt") == randomBytes(31, 1031));
    p.b.sync();
    p.a.sync();
    CHECK(filesOf(p.a.root) == filesOf(p.b.root));
    for (const std::string &f : filesOf(p.a.root)) CHECK(f.find("(changed on") == std::string::npos);
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
}

// plain 11: a pull stopped after a rename, then another computer deletes the file: nothing of A's brings it back.
TEST(put_plain11_a_pull_stopped_after_a_rename_never_puts_its_bytes_over_a_later_delete) {
    Pair p("put_s3_plain11");
    p.bEdits("f1.txt", 10);
    p.a.dev->hooks.afterDiskChange = [](const std::string &) { return true; };
    CHECK(!p.a.dev->pull().ok());
    fs::remove(p.b.root / "f1.txt");
    p.b.sync();
    const size_t puts = putsIn(p.w.mem);
    p.a.restart();
    CHECK(p.a.dev->publish().ok());
    CHECK_EQ(putsIn(p.w.mem), puts);
    p.a.sync();
    p.b.sync();
    CHECK(!fs::exists(p.a.root / "f1.txt") && !fs::exists(p.b.root / "f1.txt"));
    CHECK_EQ(deletesIn(p.w.mem), size_t(1));
}

// B4: a restore the person asks for in a doubt window is the person's act: it is put, not followed away.
TEST(put_a_restore_in_a_doubt_window_is_the_persons_act_and_is_published) {
    Pair p("put_s3_b4");
    writeFile(p.a.root / "f1.txt", randomBytes(90, 1090));
    p.a.sync();
    const VersionId first = versionWithSize(p.w.mem, "f1.txt", 900);
    CHECK(!first.none());
    fs::remove(p.a.state / "snapshot");
    p.a.restart();
    CHECK(p.a.dev->open().ok());
    CHECK(markerAll(p.a.state));
    History h(*p.a.dev);
    auto out = h.restoreVersion("f1.txt", first);
    CHECK(out.result == RestoreResult::Restored);
    CHECK(textOf(p.a.state / "doubt").find("-f1.txt\n") != std::string::npos);
    const size_t puts = putsIn(p.w.mem);
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(putsIn(p.w.mem), puts + 1);  // the restored bytes are the newest version
    CHECK(p.a.dev->pull().ok());
    CHECK(readFile(p.a.root / "f1.txt") == randomBytes(1, 900));
    CHECK_EQ(keptCopiesIn(p.a.root), size_t(0));
}

// F1: the restore settles the path, durably, before the file takes its name: a stop at any point after that leaves a path that
// is not doubtful, so the next publish puts the restored bytes and never follows the drive over them.
TEST(put_a_restore_stopped_at_any_point_after_it_settled_the_path_is_never_undone_by_the_drive) {
    // setup 0: no snapshot file (doubt about everything, no entries); setup 1: entries kept, a placement record that cannot be read
    for (int setup = 0; setup < 2; ++setup)
        for (int where = 0; where < 3; ++where) {  // 0: stopped after the settle, before the rename; 1: after the rename; 2: not stopped
            const std::string name = "put_f1_" + std::to_string(setup) + std::to_string(where);
            std::unique_ptr<Pair> pp;
            Pair *pr = nullptr;
            std::unique_ptr<Lost> lost;
            if (setup == 0) {
                lost.reset(new Lost(name));  // A holds v1 (1010 bytes), no snapshot; the drive's head is v2 (1020)
                pr = &lost->p;
            } else {
                pp.reset(new Pair(name));
                pr = pp.get();
                pr->bEdits("f1.txt", 10);
                pr->a.sync();
                pr->bEdits("f1.txt", 20);
                pr->a.sync();  // A holds v2 and an entry for it
                { std::ofstream o(pr->a.state / "placing", std::ios::binary); o << "garbage"; }
                pr->a.restart();
            }
            Pair &p = *pr;
            const VersionId v1 = versionWithSize(p.w.mem, "f1.txt", 1010);
            CHECK(!v1.none());
            CHECK(p.a.dev->open().ok());
            CHECK(markerAll(p.a.state));
            writeFile(p.a.root / "f1.txt", randomBytes(20, 1020));  // (the file is the drive's head: the restore replaces it)
            {
                History h(*p.a.dev);
                if (where == 0) h.killAt = [](const std::string &point, const std::string &) { return point == "settled"; };
                else if (where == 1) h.killAt = [](const std::string &point, const std::string &) { return point == "placed"; };
                auto out = h.restoreVersion("f1.txt", v1);
                CHECK(out.result == (where == 2 ? RestoreResult::Restored : RestoreResult::Killed));
            }
            CHECK(textOf(p.a.state / "doubt").find("-f1.txt\n") != std::string::npos);  // on the disk before the rename
            p.a.restart();  // the program is started again
            auto putsOfSize = [&](uint64_t size) {
                size_t n = 0;
                for (const Batch &b : allBatches(p.w.mem))
                    for (const Change &c : b.changes) n += c.kind == Change::Put && c.recipe.size == size;
                return n;
            };
            const size_t before = putsOfSize(1010);
            auto r = p.a.dev->publish();
            CHECK(r.ok());
            CHECK_EQ(deletesIn(p.w.mem), size_t(0));
            if (where == 0) {  // the file was never replaced
                CHECK_EQ(putsOfSize(1010), before);
                CHECK(readFile(p.a.root / "f1.txt") == randomBytes(20, 1020));
                continue;
            }
            // The restored bytes are a person's: put (never followed away to the drive's head).
            CHECK_EQ(putsOfSize(1010), before + 1);
            if (setup == 1) {  // with an entry for the drive's head as its base, the put is the newest version: it stays
                p.a.sync();
                p.b.sync();
                p.a.sync();
                CHECK(readFile(p.a.root / "f1.txt") == randomBytes(10, 1010));
                CHECK(readFile(p.b.root / "f1.txt") == randomBytes(10, 1010));
            }
        }
}

// F1: a settle that cannot be written stops the restore before it changes the file.
TEST(put_a_restore_whose_settle_cannot_be_written_changes_nothing) {
    Lost l("put_f1_unwritable");
    const VersionId v1 = versionWithSize(l.p.w.mem, "f1.txt", 1010);
    CHECK(l.p.a.dev->open().ok());
    writeFile(l.p.a.root / "f1.txt", randomBytes(20, 1020));
    fs::create_directory(l.p.a.state / "doubt.tmp");  // the marker cannot be written
    History h(*l.p.a.dev);
    auto out = h.restoreVersion("f1.txt", v1);
    CHECK(out.result == RestoreResult::Failed);
    CHECK(readFile(l.p.a.root / "f1.txt") == randomBytes(20, 1020));
    for (const auto &e : fs::directory_iterator(l.p.a.root)) CHECK(e.path().filename().string().compare(0, 4, ".jd-") != 0);
}

// F2: an entry of a placement record that matches no file is doubt for that path, written before the record goes away.
TEST(put_a_placement_entry_that_matches_nothing_makes_that_path_doubtful) {
    Pair p("put_f2");
    p.bEdits("f1.txt", 31);
    p.a.dev->hooks.afterDiskChange = [](const std::string &) { return true; };
    CHECK(!p.a.dev->pull().ok());
    CHECK(p.a.placingFile());
    setModifiedTime(p.a.root / "f1.txt", 1600000000000LL);  // a tool changed the time: not the file the pull placed
    p.a.restart();
    CHECK(p.a.dev->open().ok());
    CHECK(!p.a.placingFile());
    CHECK(textOf(p.a.state / "doubt").find("+f1.txt\n") != std::string::npos && !markerAll(p.a.state));
    CHECK(textOf(p.a.state / "doubt").find("f2.txt") == std::string::npos);  // only the path that matched nothing
    // the bytes are the drive's newer file: not a person's edit over the older version
    const size_t puts = putsIn(p.w.mem);
    CHECK(p.a.dev->publish().ok());
    CHECK_EQ(putsIn(p.w.mem), puts);
    CHECK_EQ(keptCopiesIn(p.a.root), size_t(0));
    CHECK(!fs::exists(p.a.state / "doubt"));  // the walk decided it
    p.a.sync();
    p.b.sync();
    CHECK(filesOf(p.a.root) == filesOf(p.b.root));
    for (const std::string &f : filesOf(p.a.root)) CHECK(f.find("(changed on") == std::string::npos);
}

// F3: the flag on the entry of a name about to be kept is saved before the rename, also when it was set in memory by an earlier
// walk and never saved. A stop before the rename leaves the file at its name, the flag on the disk, and nothing journaled.
TEST(put_the_unverified_flag_of_a_kept_name_is_saved_before_the_rename_in_every_case) {
    struct Stopped {};
    for (int how = 0; how < 2; ++how) {
        Pair p("put_f3_" + std::to_string(how));
        writeFile(p.b.root / "bb.txt", randomBytes(5, 500));
        p.b.sync();
        damageNewestBatch(p.w.mem, p.b.dev->id());  // the drive's record may be cut: an edit beside the drive's file is kept
        { std::ofstream o(p.a.state / "placing", std::ios::binary); o << "garbage"; }  // every path in doubt, entries verified
        p.a.restart();
        CHECK(p.a.dev->open().ok());
        if (how == 1) {  // flagged in memory by an earlier step, never saved
            auto *e = p.a.entry("f1.txt");
            CHECK(e != nullptr);
            if (e) e->unverified = true;
        }
        writeFile(p.a.root / "f1.txt", randomBytes(83, 831));
        // the program is stopped as the first snapshot save of the publish ends (a throw: nothing after it runs)
        p.a.dev->hooks.snapshotSaved = [] { throw Stopped(); };
        bool stopped = false;
        try {
            (void)p.a.dev->publish();
        } catch (const Stopped &) {
            stopped = true;
        }
        CHECK(stopped);
        CHECK(!fs::exists(p.a.root / "f1 (kept copy 1).txt"));  // the save was made before the rename
        CHECK(fs::exists(p.a.root / "f1.txt"));
        p.a.restart();
        CHECK(p.a.dev->open().ok());
        auto *e = p.a.entry("f1.txt");
        CHECK(e != nullptr && e->unverified);  // the flag is what the disk says
        for (int i = 0; i < 3; ++i) {
            CHECK(p.a.dev->publish().ok());
            CHECK(p.a.dev->pull().ok());
        }
        CHECK_EQ(deletesIn(p.w.mem), size_t(0));
        CHECK_EQ(keptCopiesIn(p.a.root), size_t(1));
        CHECK(readFile(p.a.root / "f1 (kept copy 1).txt") == randomBytes(83, 831));
    }
}

// F4: a keep that fails does not let the stale bytes go out over the drive's file; the file stays and is tried again.
TEST(put_a_keep_that_fails_puts_nothing_and_is_tried_again_on_the_next_walk) {
    Pair p("put_f4");
    p.bEdits("f1.txt", 10);                                 // the drive's f1 is B's
    writeFile(p.a.root / "f1.txt", randomBytes(77, 777));   // A's own edit of the older f1, never published
    fs::remove(p.a.state / "snapshot");
    p.a.restart();
    // every name a kept copy could take is already held by the drive or this computer's records
    for (int n = 1; n < 1000; ++n) writeFile(p.b.root / ("f1 (kept copy " + std::to_string(n) + ").txt"), randomBytes(100 + n, 64));
    p.b.sync();
    const size_t puts = putsIn(p.w.mem);
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(putsIn(p.w.mem), puts);  // nothing went out
    CHECK_EQ(r.value.keptCopies, uint64_t(0));
    CHECK(readFile(p.a.root / "f1.txt") == randomBytes(77, 777));  // the file stays as it is
    CHECK(textOf(p.a.state / "doubt").find("f1.txt") != std::string::npos);  // and stays in doubt
    r = p.a.dev->publish();  // again: still nothing
    CHECK(r.ok());
    CHECK_EQ(putsIn(p.w.mem), puts);
    // the names are free again (the drive's copies are gone): the next walk keeps it, beside the drive's file
    for (int n = 1; n < 1000; ++n) fs::remove(p.b.root / ("f1 (kept copy " + std::to_string(n) + ").txt"));
    p.b.sync();
    r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.keptCopies, uint64_t(1));
    CHECK_EQ(putsIn(p.w.mem), puts + 1);
    CHECK(readFile(p.a.root / "f1 (kept copy 1).txt") == randomBytes(77, 777));
}

// F5: a file whose own name looks like a kept copy is still kept beside a different drive file, under the next free number of
// the base name, never nested; a retry reuses the copy already made.
TEST(put_a_file_named_like_a_kept_copy_is_still_kept_and_the_names_never_nest) {
    Pair p("put_f5");
    writeFile(p.b.root / "g (kept copy 1).txt", randomBytes(60, 600));  // the drive's file at that name
    p.b.sync();
    p.a.sync();
    writeFile(p.a.root / "g (kept copy 1).txt", randomBytes(61, 610));  // A's own different bytes at the same name
    fs::remove(p.a.state / "snapshot");
    p.a.restart();
    p.a.dev->hooks.stopAfterPacks = [] { return true; };
    CHECK(!p.a.dev->publish().ok());
    CHECK(!anyNested(p.a.root));
    CHECK(readFile(p.a.root / "g (kept copy 2).txt") == randomBytes(61, 610));
    for (int round = 0; round < 2; ++round) {
        p.a.restart();
        p.a.dev->hooks.stopAfterPacks = [] { return true; };
        CHECK(!p.a.dev->publish().ok());
        CHECK(!anyNested(p.a.root));
        CHECK_EQ(keptCopiesIn(p.a.root), size_t(1));  // the copy already made is reused: no "3"
    }
    p.a.restart();
    CHECK(p.a.dev->publish().ok());
    CHECK(!anyNested(p.a.root));
    CHECK_EQ(keptCopiesIn(p.a.root), size_t(1));
    CHECK(readFile(p.a.root / "g (kept copy 2).txt") == randomBytes(61, 610));
    CHECK(p.a.dev->pull().ok());
    CHECK(readFile(p.a.root / "g (kept copy 1).txt") == randomBytes(60, 600));  // the drive's file has the name
    CHECK_EQ(keptCopiesIn(p.a.root), size_t(2));
    CHECK(!anyNested(p.a.root));
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
}

// F6: a computer with no snapshot file ends with one, so the next start does not write and remove the marker again.
TEST(put_a_computer_with_no_snapshot_file_ends_its_first_walk_with_one_and_a_second_start_writes_no_marker) {
    World w("put_f6");
    Node a(w.base, "A", w.mem);  // an empty folder and an empty drive
    CHECK(!fs::exists(a.state / "snapshot"));
    CHECK(a.dev->publish().ok());
    CHECK(!fs::exists(a.state / "doubt"));
    CHECK(fs::exists(a.state / "snapshot"));
    a.restart();
    CHECK(a.dev->open().ok());
    CHECK(!fs::exists(a.state / "doubt"));  // nothing written at this start
    CHECK(a.dev->publish().ok());
    CHECK(!fs::exists(a.state / "doubt"));
}

// F7: the same bytes with another executable flag, on a computer in doubt with a cut view: kept beside, not put over the flag.
TEST(put_the_same_bytes_with_another_flag_on_a_computer_in_doubt_beside_a_damaged_journal_are_kept) {
    if (!hasExecutableFlag()) return;
    Pair p("put_f7");
    writeFile(p.b.root / "bb.txt", randomBytes(5, 500));
    p.b.sync();
    damageNewestBatch(p.w.mem, p.b.dev->id());
    fs::remove(p.a.state / "snapshot");
    p.a.restart();
    setExecutable(p.a.root / "f1.txt", true);  // the drive's bytes, the other flag
    const size_t puts = putsIn(p.w.mem);
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.keptCopies, uint64_t(1));
    CHECK_EQ(putsIn(p.w.mem), puts + 1);  // at the kept name
    CHECK(readFile(p.a.root / "f1 (kept copy 1).txt") == randomBytes(1, 900));
    CHECK(readFile(p.a.root / "f1.txt").empty() == false || !fs::exists(p.a.root / "f1.txt"));
    CHECK_EQ(deletesIn(p.w.mem), size_t(0));
}

// The simulator's second no-stale-put exemption (a put whose deletion or newer version is in a record the computer could not read)
// fires only when no readable record mentions the name; a readable record that mentions it makes the put a failure of the check.
TEST(put_the_simulators_hidden_record_exemption_does_not_fire_when_a_readable_record_mentions_the_name) {
    const std::string why = jdsim::selfTestHiddenExemption();
    if (!why.empty()) std::printf("  %s\n", why.c_str());
    CHECK(why.empty());
}

// ---- S4: a path the system will not describe is not a path that is gone

// A parked entry (a name that was left out) whose file the system will not describe keeps its record; the record comes back
// when the file can be seen. (platform.h: Unknown is never Missing.)
TEST(put_a_parked_entry_whose_file_the_system_will_not_describe_stays_parked_and_is_looked_at_again) {
    Pair p("put_s4_unknown");
    p.a.dev->setLeaveOut({"f1.*"});
    CHECK(p.a.dev->publish().ok());
    CHECK(!p.a.entry("f1.txt"));  // parked
    fs::remove(p.b.root / "f1.txt");  // another computer deletes it while it is left out here
    p.b.sync();
    const size_t puts = putsIn(p.w.mem);
    p.a.dev->setLeaveOut({});
    const fs::path f1 = p.a.root / "f1.txt";
    setFactsFault([&](const fs::path &q) { return q == f1; });
    auto r = p.a.dev->publish();
    CHECK(r.ok());
    setFactsFault({});
    CHECK_EQ(putsIn(p.w.mem), puts);
    r = p.a.dev->publish();  // the file can be seen now: its record is back, and it is the very file that was synced
    CHECK(r.ok());
    CHECK_EQ(putsIn(p.w.mem), puts);
    CHECK_EQ(r.value.batchesWritten, uint64_t(0));
    CHECK(p.a.entry("f1.txt") != nullptr);
    CHECK(p.a.dev->pull().ok());
    CHECK(!fs::exists(f1));  // the drive's deletion arrives
    CHECK_EQ(deletesIn(p.w.mem), size_t(1));
}

// ---- A file the drive deleted, held by a computer that lost its records (docs: M1-M4, S1-S5 of the comeback amendments)

namespace {

// The platform says there is no executable flag, for the length of the scope.
struct NoFlag {
    NoFlag() { setNoExecutableFlag(true); }
    ~NoFlag() { setNoExecutableFlag(false); }
};

// B makes f1.txt anew (1010 bytes, with the executable flag when `exec`) and A pulls it; B deletes it; A loses its snapshot and starts
// again. (A's own journal still holds the first f1.txt: the entry that makes of it is for other bytes.)
struct Gone {
    Pair p;
    Gone(const std::string &name, bool exec) : p(name) {
        writeFile(p.b.root / "f1.txt", randomBytes(10, 1010));  // (made with its flag: no older version has the other one)
        if (exec) setExecutable(p.b.root / "f1.txt", true);
        p.b.sync();
        p.a.sync();
        fs::remove(p.b.root / "f1.txt");
        p.b.sync();
        fs::remove(p.a.state / "snapshot");
        p.a.restart();
    }
};

}  // namespace

// M1: a computer whose system keeps no executable flag reports false for every file; the deleted version had the flag. The bytes are the
// deleted version's: the drive is followed, nothing is put, and the pull removes the file.
TEST(comeback_m1_a_computer_with_no_executable_flag_follows_a_deleted_file_on_bytes_alone) {
    if (!hasExecutableFlag()) return;
    Gone g("comeback_m1_noflag", true);
    const size_t puts = putsIn(g.p.w.mem);
    {
        NoFlag noFlag;
        auto r = g.p.a.dev->publish();
        CHECK(r.ok());
        CHECK_EQ(putsIn(g.p.w.mem), puts);
        CHECK_EQ(r.value.batchesWritten, uint64_t(0));
        CHECK(g.p.a.dev->pull().ok());
    }
    CHECK(!fs::exists(g.p.a.root / "f1.txt"));
    g.p.b.sync();
    CHECK(!fs::exists(g.p.b.root / "f1.txt"));
    CHECK_EQ(deletesIn(g.p.w.mem), size_t(1));
}

// M1: where the flag exists but the file has another one than the deleted version (a person changed it, or never had it): still the
// deleted version's bytes, so the drive is followed.
TEST(comeback_m1_a_deleted_file_is_followed_whatever_its_executable_flag_is_here) {
    if (!hasExecutableFlag()) return;
    Gone g("comeback_m1_flag", true);
    setExecutable(g.p.a.root / "f1.txt", false);
    const size_t puts = putsIn(g.p.w.mem);
    auto r = g.p.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(putsIn(g.p.w.mem), puts);
    CHECK_EQ(r.value.keptCopies, uint64_t(0));
    CHECK(g.p.a.dev->pull().ok());
    CHECK(!fs::exists(g.p.a.root / "f1.txt"));
}

namespace {

// A store that forwards to another and can be told to fail every `exists` (the bucket does not answer the question).
class FlakyExists : public ObjectStore {
public:
    explicit FlakyExists(ObjectStore &in) : in_(in) {}
    bool failExists = false;
    Status put(const std::string &k, const Bytes &d) override { return in_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { return in_.putIfAbsent(k, d); }
    Result<Bytes> get(const std::string &k) override { return in_.get(k); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return in_.getRange(k, o, l); }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { return in_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override {
        if (!failExists) return in_.exists(k);
        Result<bool> r;
        r.status = Status::error(Status::Unavailable, "the bucket did not answer (test)");
        return r;
    }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return in_.list(p, a, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return in_.listFolders(p, n); }
    Status remove(const std::string &k) override { return in_.remove(k); }

private:
    ObjectStore &in_;
};

// Like Gone (without the flag), with a store of A's that can fail `exists`.
struct GoneFlaky {
    World w;
    FlakyExists fa;
    Node a, b;
    explicit GoneFlaky(const std::string &name) : w(name), fa(w.mem), a(w.base, "A", fa), b(w.base, "B", w.mem) {
        writeFile(a.root / "f1.txt", randomBytes(1, 900));
        writeFile(a.root / "f2.txt", randomBytes(2, 1100));
        a.sync();
        b.sync();
        writeFile(b.root / "f1.txt", randomBytes(10, 1010));  // B's own version, which A pulls
        b.sync();
        a.sync();
        fs::remove(b.root / "f1.txt");
        b.sync();
        fs::remove(a.state / "snapshot");
        a.restart();
    }
};

}  // namespace

// M2 and M3: the bucket cannot say whether the deleted version's pieces are there (a failed request is not "no"): nothing is put and
// nothing is removed; when it answers, the drive is followed.
TEST(comeback_m2_an_unanswered_question_holds_the_file_and_the_next_walk_follows_the_drive) {
    GoneFlaky g("comeback_m2_unknown");
    const size_t puts = putsIn(g.w.mem);
    g.fa.failExists = true;
    for (int walk = 0; walk < 2; ++walk) {
        auto r = g.a.dev->publish();
        CHECK(r.ok());
        CHECK_EQ(putsIn(g.w.mem), puts);
        CHECK_EQ(r.value.batchesWritten, uint64_t(0));
        CHECK_EQ(r.value.keptCopies, uint64_t(0));
        CHECK(readFile(g.a.root / "f1.txt") == randomBytes(10, 1010));  // as it was: not put, not removed
    }
    g.fa.failExists = false;
    auto r = g.a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(putsIn(g.w.mem), puts);
    CHECK(g.a.dev->pull().ok());
    CHECK(!fs::exists(g.a.root / "f1.txt"));
    g.b.sync();
    CHECK(filesOf(g.a.root) == filesOf(g.b.root));
    CHECK_EQ(deletesIn(g.w.mem), size_t(1));
}

// M3: a hold is not forever silent: after 3 walks and 24 hours, whichever is later, the person is told; the hold itself goes on (nothing is
// put or removed on a guess) until the drive answers. The count survives a restart.
TEST(comeback_m3_files_held_for_three_walks_and_a_day_are_reported_as_not_backed_up_and_stay_held) {
    GoneFlaky g("comeback_m3_report");
    int64_t now = 1900000000000LL;
    std::vector<std::vector<std::string>> told;
    std::vector<std::string> reasons;
    auto wire = [&] {
        g.a.dev->hooks.clock = [&now] { return now; };
        g.a.dev->observer.notBackedUp = [&](const std::vector<std::string> &paths, const std::string &why) {
            told.push_back(paths);
            reasons.push_back(why);
        };
    };
    const int64_t hour = 3600 * 1000;
    const size_t puts = putsIn(g.w.mem);
    wire();
    g.fa.failExists = true;
    CHECK(g.a.dev->publish().ok());           // walk 1
    now += hour;
    CHECK(g.a.dev->publish().ok());           // walk 2, an hour on
    CHECK(told.empty());
    g.a.restart();
    wire();
    now += hour;
    CHECK(g.a.dev->publish().ok());           // walk 3 (after a restart), two hours on: three walks, not a day
    CHECK(told.empty() && g.a.dev->notBackedUpNow().paths.empty());
    now += 25 * hour;
    auto r = g.a.dev->publish();              // walk 4, a day on
    CHECK(r.ok());
    CHECK_EQ(r.value.heldUnsure, uint64_t(1));
    CHECK_EQ(told.size(), size_t(1));
    CHECK(told.size() == 1 && told[0] == std::vector<std::string>{"f1.txt"} && !reasons[0].empty());
    CHECK(g.a.dev->notBackedUpNow().paths == std::vector<std::string>{"f1.txt"} && !g.a.dev->notBackedUpNow().reason.empty());
    CHECK_EQ(putsIn(g.w.mem), puts);          // still held: nothing put, nothing removed
    CHECK(readFile(g.a.root / "f1.txt") == randomBytes(10, 1010));
    CHECK(g.a.dev->publish().ok());
    CHECK_EQ(told.size(), size_t(1));         // said once, not at every walk
    g.fa.failExists = false;                  // the drive answers: followed, and the notice is over
    CHECK(g.a.dev->publish().ok());
    CHECK_EQ(told.size(), size_t(2));
    CHECK(told.size() == 2 && told[1].empty());
    CHECK(g.a.dev->notBackedUpNow().paths.empty());
    CHECK(g.a.dev->pull().ok());
    CHECK(!fs::exists(g.a.root / "f1.txt"));
    CHECK_EQ(putsIn(g.w.mem), puts);
}

namespace {

// The packs of the version of `path` with this many bytes are gone from the bucket (retention, a lost pack).
void erasePacksOf(MemStore &mem, const std::string &path, uint64_t size) {
    for (const Batch &b : allBatches(mem))
        for (const Change &c : b.changes)
            if (c.kind == Change::Put && c.path == path && c.recipe.size == size)
                for (const Fingerprint &n : b.packs) mem.objects.erase(packKeyOfName(n));
}

// What the app would supply: moves a file into a folder beside the computers (the system's Trash, here), never deletes it.
std::function<bool(const fs::path &)> trashInto(const fs::path &dir) {
    return [dir](const fs::path &file) {
        std::error_code ec;
        fs::create_directories(dir, ec);
        fs::rename(file, dir / (std::to_string(std::rand()) + "-" + file.filename().string()), ec);
        return !ec;
    };
}

// f1.txt is a file the drive deleted, A still holds it (1010 bytes), A lost its snapshot, and the bytes are gone from the bucket.
struct GoneForGood {
    Gone g;
    explicit GoneForGood(const std::string &name) : g(name, false) { erasePacksOf(g.p.w.mem, "f1.txt", 1010); }
};

}  // namespace

// C1: the bytes of a file the drive deleted are not in the bucket and this computer holds them: nothing is put and nothing is removed;
// the person is asked, and the file waits where it is.
TEST(comeback_c1_a_deleted_file_whose_bytes_are_gone_waits_for_the_persons_choice) {
    GoneForGood l("comeback_c1_wait");
    std::vector<std::vector<std::string>> told;
    l.g.p.a.dev->observer.awaitingChoice = [&](const std::vector<std::string> &paths) { told.push_back(paths); };
    const size_t puts = putsIn(l.g.p.w.mem);
    for (int walk = 0; walk < 2; ++walk) {
        auto r = l.g.p.a.dev->publish();
        CHECK(r.ok());
        CHECK_EQ(putsIn(l.g.p.w.mem), puts);
        CHECK_EQ(r.value.batchesWritten, uint64_t(0));
        CHECK_EQ(r.value.keptCopies, uint64_t(0));
        CHECK_EQ(r.value.awaitingChoice, uint64_t(1));
        CHECK(l.g.p.a.dev->awaitingChoicePaths() == std::vector<std::string>{"f1.txt"});
        CHECK(readFile(l.g.p.a.root / "f1.txt") == randomBytes(10, 1010));
    }
    CHECK(l.g.p.a.dev->pull().ok());
    CHECK(readFile(l.g.p.a.root / "f1.txt") == randomBytes(10, 1010));  // a pull leaves it too
    CHECK_EQ(told.size(), size_t(1));                                  // told once
    CHECK(told.size() == 1 && told[0] == std::vector<std::string>{"f1.txt"});
    CHECK_EQ(putsIn(l.g.p.w.mem), puts);
    CHECK_EQ(deletesIn(l.g.p.w.mem), size_t(1));
}

// "Delete Here": the file goes to the Trash; nothing is journaled; the drive and this computer agree.
TEST(comeback_c1_delete_here_moves_the_file_to_the_trash_and_journals_nothing) {
    GoneForGood l("comeback_c1_delete");
    auto &a = l.g.p.a;
    std::vector<std::vector<std::string>> told;
    a.dev->observer.awaitingChoice = [&](const std::vector<std::string> &paths) { told.push_back(paths); };
    a.dev->trashFunction = trashInto(l.g.p.w.base / "trash");
    const size_t puts = putsIn(l.g.p.w.mem);
    CHECK(a.dev->publish().ok());
    auto res = a.dev->deleteHere({"f1.txt", "not-waiting.txt"});
    CHECK(res.done == std::vector<std::string>{"f1.txt"});
    CHECK(res.failed.size() == 1 && res.failed[0].first == "not-waiting.txt" && !res.failed[0].second.empty());  // (said, not skipped)
    CHECK(!fs::exists(a.root / "f1.txt"));
    CHECK_EQ(filesOf(l.g.p.w.base / "trash").size(), size_t(1));  // moved, not deleted
    CHECK(told.size() == 2 && told[1].empty());
    CHECK(a.dev->awaitingChoicePaths().empty());
    CHECK(a.dev->publish().ok());
    CHECK(a.dev->pull().ok());
    CHECK(a.dev->awaitingChoicePaths().empty() && told.size() == 2);
    CHECK_EQ(putsIn(l.g.p.w.mem), puts);
    CHECK_EQ(deletesIn(l.g.p.w.mem), size_t(1));
    l.g.p.b.sync();
    CHECK(filesOf(a.root) == filesOf(l.g.p.b.root));
    CHECK(!fs::exists(a.root / "f1.txt"));
}

// Where the file cannot be moved (no function, or the system refuses), it stays and still waits.
TEST(comeback_c1_delete_here_leaves_the_file_when_it_cannot_be_moved_to_the_trash) {
    GoneForGood l("comeback_c1_notrash");
    auto &a = l.g.p.a;
    CHECK(a.dev->publish().ok());
    auto res = a.dev->deleteHere({"f1.txt"});  // the engine's default function: leave the file, say so
    CHECK(res.done.empty() && res.failed.size() == 1 && res.failed[0].first == "f1.txt" && !res.failed[0].second.empty());
    CHECK(readFile(a.root / "f1.txt") == randomBytes(10, 1010));
    CHECK(a.dev->awaitingChoicePaths() == std::vector<std::string>{"f1.txt"});
    a.dev->trashFunction = [](const fs::path &) { return false; };
    res = a.dev->deleteHere({"f1.txt"});
    CHECK(res.done.empty() && res.failed.size() == 1);
    CHECK(readFile(a.root / "f1.txt") == randomBytes(10, 1010));
    CHECK(a.dev->awaitingChoicePaths() == std::vector<std::string>{"f1.txt"});
    CHECK_EQ(putsIn(l.g.p.w.mem), putsIn(l.g.p.w.mem));
}

// A stop asked for while many files are being moved ends the batch between files: the one being handled is finished (trashed whole), the
// rest are not touched, are not reported as failed, and still wait.
TEST(comeback_c1_delete_here_stops_between_files_when_a_stop_is_asked_for) {
    World w("comeback_c1_stop");
    Node b(w.base, "B", w.mem);
    Node a(w.base, "A", w.mem);
    const int n = 8;
    writeFile(b.root / "other.txt", randomBytes(6, 500));  // (a folder left empty would be held, not deleted)
    std::vector<std::string> names;
    for (int i = 0; i < n; ++i) {
        names.push_back("f" + std::to_string(i) + ".txt");
        writeFile(b.root / names.back(), randomBytes(10 + i, 1000 + i));
    }
    b.sync();
    a.sync();
    for (const std::string &name : names) fs::remove(b.root / name);
    b.sync();
    for (int i = 0; i < n; ++i) erasePacksOf(w.mem, names[size_t(i)], uint64_t(1000 + i));
    fs::remove(a.state / "snapshot");
    a.restart();
    std::vector<std::vector<std::string>> told;
    a.dev->observer.awaitingChoice = [&](const std::vector<std::string> &paths) { told.push_back(paths); };
    CHECK(a.dev->publish().ok());
    CHECK_EQ(a.dev->awaitingChoicePaths().size(), size_t(n));
    int trashed = 0, checked = 0;
    const fs::path trash = w.base / "trash";
    auto move = trashInto(trash);
    a.dev->trashFunction = [&](const fs::path &f) { ++trashed; return move(f); };
    a.dev->hooks.afterDeleteHereCheck = [&](const std::string &) {
        if (++checked == 3) a.dev->requestPause();  // the person quits while the third file is being handled
    };
    auto res = a.dev->deleteHere(names);
    CHECK_EQ(trashed, 3);  // the third is finished, the fourth is never looked at
    CHECK(res.done == std::vector<std::string>(names.begin(), names.begin() + 3));
    CHECK(res.failed.empty());
    for (int i = 0; i < n; ++i) CHECK_EQ(fs::exists(a.root / names[size_t(i)]), i >= 3);
    CHECK_EQ(filesOf(trash).size(), size_t(3));
    CHECK(a.dev->awaitingChoicePaths() == std::vector<std::string>(names.begin() + 3, names.end()));
    CHECK(!told.empty() && told.back() == std::vector<std::string>(names.begin() + 3, names.end()));
    // The runner clears the request after the task; the rest then go on as before.
    a.dev->clearPause();
    res = a.dev->deleteHere(std::vector<std::string>(names.begin() + 3, names.end()));
    CHECK_EQ(res.done.size(), size_t(n - 3));
    CHECK(res.failed.empty());
    CHECK(a.dev->awaitingChoicePaths().empty());
}

// A file the person changed since it was found is theirs: never trashed; the next walk puts it like any new file.
TEST(comeback_c1_delete_here_never_trashes_a_file_changed_since_it_was_found) {
    GoneForGood l("comeback_c1_changed");
    auto &a = l.g.p.a;
    a.dev->trashFunction = trashInto(l.g.p.w.base / "trash");
    CHECK(a.dev->publish().ok());
    writeFile(a.root / "f1.txt", randomBytes(77, 777));
    auto res = a.dev->deleteHere({"f1.txt"});
    CHECK(res.done.empty() && res.failed.size() == 1);
    CHECK(readFile(a.root / "f1.txt") == randomBytes(77, 777));
    CHECK(!fs::exists(l.g.p.w.base / "trash"));
    const size_t puts = putsIn(l.g.p.w.mem);
    CHECK(a.dev->publish().ok());
    CHECK_EQ(putsIn(l.g.p.w.mem), puts + 1);  // the person's new bytes, at the name
    CHECK(readFile(a.root / "f1.txt") == randomBytes(77, 777));
}

// "Keep as Copies": the existing kept-copy rule; the deleted name stays deleted.
TEST(comeback_c1_keep_as_copies_publishes_a_kept_copy_and_the_name_stays_deleted) {
    GoneForGood l("comeback_c1_keep");
    auto &a = l.g.p.a;
    std::vector<std::pair<std::string, std::string>> kept;
    a.dev->observer.kept = [&](const std::string &path, const std::string &as, bool) { kept.push_back({path, as}); };
    CHECK(a.dev->publish().ok());
    const size_t puts = putsIn(l.g.p.w.mem);
    CHECK_EQ(a.dev->keepAsCopies({"f1.txt", "not-waiting.txt"}), size_t(1));
    CHECK(a.dev->awaitingChoicePaths().empty());
    auto r = a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.keptCopies, uint64_t(1));
    CHECK_EQ(putsIn(l.g.p.w.mem), puts + 1);
    CHECK(kept.size() == 1 && kept[0].first == "f1.txt" && kept[0].second == "f1 (kept copy 1).txt");
    CHECK(readFile(a.root / "f1 (kept copy 1).txt") == randomBytes(10, 1010));
    CHECK(!fs::exists(a.root / "f1.txt"));
    CHECK(a.dev->pull().ok());
    CHECK(a.dev->publish().ok());
    CHECK(a.dev->awaitingChoicePaths().empty());
    l.g.p.b.sync();
    CHECK(readFile(l.g.p.b.root / "f1 (kept copy 1).txt") == randomBytes(10, 1010));
    CHECK(!fs::exists(l.g.p.b.root / "f1.txt"));
    CHECK(filesOf(a.root) == filesOf(l.g.p.b.root));
    CHECK_EQ(deletesIn(l.g.p.w.mem), size_t(1));  // the drive's own delete, and no other
}
// M4: "the bytes are safe in the bucket" must rest on a pack that exists and that a batch names, never on a pack this computer wrote itself
// and nothing refers to yet. A held file is read and stored at every walk; the first walk's pack stays in the bucket, unannounced, and the
// second walk would find the bytes "available" in it and follow the drive: the only copy would go.
TEST(comeback_m4_a_pack_this_computer_wrote_is_not_a_safe_copy_of_a_deleted_file) {
    World w("comeback_m4_own_pack");
    Node b(w.base, "B", w.mem);
    Node a(w.base, "A", w.mem);
    writeFile(b.root / "other.txt", randomBytes(6, 500));  // (a folder left empty would be held, not deleted)
    writeFile(b.root / "big.bin", randomBytes(5, 20 * 1024));
    b.sync();
    a.sync();
    fs::remove(b.root / "big.bin");
    b.sync();
    // Every pack of the version is gone from the bucket, A lost its snapshot and its pack index: A knows nothing of where pieces were.
    erasePacksOf(w.mem, "big.bin", 20 * 1024);
    fs::remove(a.state / "snapshot");
    std::error_code ec;
    fs::remove_all(a.state / "cache" / "packs", ec);
    a.restart();
    const size_t puts = putsIn(w.mem);
    for (int walk = 0; walk < 3; ++walk) {
        auto r = a.dev->publish();
        CHECK(r.ok());
        CHECK_EQ(putsIn(w.mem), puts);
        CHECK_EQ(r.value.awaitingChoice, uint64_t(1));  // not followed at any walk: the person is asked
        CHECK(a.dev->pull().ok());
        CHECK(readFile(a.root / "big.bin") == randomBytes(5, 20 * 1024));
        if (walk == 1) a.restart();  // (the index and the list of unannounced packs are read again)
    }
}

// S2: another computer that lost its records already kept the same bytes under a kept-copy name of the path (the drive shows that copy):
// this one follows the drive, makes no second copy, and asks nobody.
TEST(comeback_s2_a_kept_copy_the_drive_already_shows_is_followed_not_copied_again) {
    World w("comeback_s2");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem), c(w.base, "C", w.mem);
    writeFile(a.root / "f1.txt", randomBytes(1, 900));
    writeFile(a.root / "f2.txt", randomBytes(2, 1100));
    a.sync();
    b.sync();
    c.sync();
    writeFile(b.root / "f1.txt", randomBytes(10, 1010));
    b.sync();
    a.sync();
    c.sync();
    fs::remove(b.root / "f1.txt");
    b.sync();
    erasePacksOf(w.mem, "f1.txt", 1010);
    for (Node *n : {&a, &c}) {
        fs::remove(n->state / "snapshot");
        n->restart();
    }
    std::vector<std::vector<std::string>> toldC;
    c.dev->observer.awaitingChoice = [&](const std::vector<std::string> &paths) { toldC.push_back(paths); };
    CHECK(a.dev->publish().ok());
    CHECK_EQ(a.dev->keepAsCopies({"f1.txt"}), size_t(1));
    CHECK(a.dev->publish().ok());
    CHECK(readFile(a.root / "f1 (kept copy 1).txt") == randomBytes(10, 1010));
    const size_t puts = putsIn(w.mem);
    auto r = c.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(putsIn(w.mem), puts);  // nothing put: not at the name, not as another copy
    CHECK_EQ(r.value.keptCopies, uint64_t(0));
    CHECK_EQ(r.value.awaitingChoice, uint64_t(0));
    CHECK(toldC.empty());
    CHECK(c.dev->pull().ok());
    CHECK(!fs::exists(c.root / "f1.txt"));
    CHECK(readFile(c.root / "f1 (kept copy 1).txt") == randomBytes(10, 1010));
    CHECK_EQ(keptCopiesIn(c.root), size_t(1));
    a.sync();
    b.sync();
    CHECK(filesOf(a.root) == filesOf(b.root) && filesOf(b.root) == filesOf(c.root));
}

static bool someFileHolds(const fs::path &root, const Bytes &bytes) {
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_regular_file() && readFile(it->path()) == bytes) return true;
    return false;
}

TEST(comeback_s2_a_kept_copy_of_a_250_byte_name_is_cut_and_still_followed_not_copied_again) {
    const std::string L = std::string(246, 'x') + ".txt";
    World w("comeback_s2_long");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem), c(w.base, "C", w.mem);
    writeFile(a.root / L, randomBytes(1, 900));
    writeFile(a.root / "f2.txt", randomBytes(2, 1100));
    a.sync();
    b.sync();
    c.sync();
    writeFile(b.root / L, randomBytes(10, 1010));
    b.sync();
    a.sync();
    c.sync();
    fs::remove(b.root / L);
    b.sync();
    erasePacksOf(w.mem, L, 1010);
    for (Node *n : {&a, &c}) {
        fs::remove(n->state / "snapshot");
        n->restart();
    }
    std::vector<std::vector<std::string>> toldC;
    c.dev->observer.awaitingChoice = [&](const std::vector<std::string> &paths) { toldC.push_back(paths); };
    CHECK(a.dev->publish().ok());
    CHECK_EQ(a.dev->keepAsCopies({L}), size_t(1));
    CHECK(a.dev->publish().ok());
    CHECK_EQ(keptCopiesIn(a.root), size_t(1));
    CHECK(someFileHolds(a.root, randomBytes(10, 1010)));
    const size_t puts = putsIn(w.mem);
    auto r = c.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(putsIn(w.mem), puts);  // nothing put: not at the name, not as another copy
    CHECK_EQ(r.value.keptCopies, uint64_t(0));
    CHECK_EQ(r.value.awaitingChoice, uint64_t(0));
    CHECK(toldC.empty());
    CHECK(c.dev->pull().ok());
    CHECK(!fs::exists(c.root / L));
    CHECK(someFileHolds(c.root, randomBytes(10, 1010)));
    CHECK_EQ(keptCopiesIn(c.root), size_t(1));
    a.sync();
    b.sync();
    CHECK(filesOf(a.root) == filesOf(b.root) && filesOf(b.root) == filesOf(c.root));
}

// S4: a restore of more files than the doubt file can hold: the files that cannot be written down as settled are not restored (the restore
// says so), so none is left in doubt to be followed away or asked about later. The ones that were restored are published.
TEST(comeback_s4_a_restore_past_the_doubt_limit_fails_for_the_rest_and_leaves_nothing_in_doubt) {
    World w("comeback_s4");
    Node a(w.base, "A", w.mem);
    writeFile(a.root / "keeper.txt", randomBytes(9, 300));  // (a folder left empty refuses a restore)
    for (int i = 1; i <= 3; ++i) writeFile(a.root / ("g" + std::to_string(i) + ".txt"), randomBytes(i, 500 + i));
    a.sync();
    VersionId v[4];
    for (int i = 1; i <= 3; ++i) v[i] = versionWithSize(w.mem, "g" + std::to_string(i) + ".txt", 500 + i);
    for (int i = 1; i <= 3; ++i) fs::remove(a.root / ("g" + std::to_string(i) + ".txt"));
    a.sync();
    fs::remove(a.state / "snapshot");
    a.doubtMax = 2;
    a.restart();
    CHECK(a.dev->open().ok());
    int restored = 0, failed = 0;
    {
        History h(*a.dev);
        for (int i = 1; i <= 3; ++i) {
            auto out = h.restoreVersion("g" + std::to_string(i) + ".txt", v[i]);
            if (out.result == RestoreResult::Restored) ++restored;
            else if (out.result == RestoreResult::Failed) ++failed;
        }
    }
    CHECK_EQ(restored, 2);
    CHECK_EQ(failed, 1);
    CHECK(!fs::exists(a.root / "g3.txt"));
    int onDisk = 0;
    for (int i = 1; i <= 3; ++i) onDisk += fs::exists(a.root / ("g" + std::to_string(i) + ".txt"));
    CHECK_EQ(onDisk, 2);
    std::vector<std::vector<std::string>> told;
    a.dev->observer.awaitingChoice = [&](const std::vector<std::string> &paths) { told.push_back(paths); };
    auto r = a.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.awaitingChoice, uint64_t(0));
    CHECK(told.empty());
    CHECK(a.dev->awaitingChoicePaths().empty());
    CHECK_EQ(keptCopiesIn(a.root), size_t(0));
}

// F1 (seed 56): a computer lost its records; another one set the executable flag of a file meanwhile; the bytes are the same, and no safe
// copy of an older version is left in the bucket. The stale flag of this computer must not be put over the drive's: the drive's flag is
// adopted, nothing is put, and the file here follows it.
TEST(comeback_f1_a_lost_record_with_the_same_bytes_and_another_flag_follows_the_drives_flag) {
    if (!hasExecutableFlag()) return;
    World w("comeback_f1_flag");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "f1.txt", randomBytes(1, 900));
    writeFile(a.root / "f2.txt", randomBytes(2, 1100));
    a.sync();
    b.sync();
    erasePacksOf(w.mem, "f1.txt", 900);  // the pieces of every version are gone from the bucket: nothing older is a safe copy
    setExecutable(a.root / "f1.txt", true);
    a.sync();
    fs::remove(b.state / "snapshot");
    b.restart();
    const size_t puts = putsIn(w.mem), batches = allBatches(w.mem).size();
    CHECK(b.dev->publish().ok());
    CHECK_EQ(putsIn(w.mem), puts);                       // the stale flag is not put
    CHECK_EQ(allBatches(w.mem).size(), batches);
    CHECK(b.dev->publish().ok());
    CHECK_EQ(putsIn(w.mem), puts);
    CHECK(readFile(b.root / "f1.txt") == randomBytes(1, 900));
    a.sync();
    CHECK(fileFacts(a.root / "f1.txt").executable);      // A's flag stands
    CHECK(fileFacts(b.root / "f1.txt").executable);      // and B follows it
    const VersionId drive = driveVersion(w.mem, "f1.txt");
    CHECK(!drive.none());
    CHECK(a.entry("f1.txt") && a.entry("f1.txt")->version == drive);  // both name the version the drive shows
    CHECK(b.entry("f1.txt") && b.entry("f1.txt")->version == drive);
}

// F5: the person saves the file after it was read and compared, and before it is moved: the new bytes are theirs and are never moved.
TEST(comeback_f5_delete_here_never_trashes_bytes_that_changed_after_the_check) {
    for (int variant = 0; variant < 2; ++variant) {
        GoneForGood l("comeback_f5_late_" + std::to_string(variant));
        auto &a = l.g.p.a;
        a.dev->trashFunction = trashInto(l.g.p.w.base / "trash");
        CHECK(a.dev->publish().ok());
        // variant 0: other bytes, another size; variant 1: other bytes of the same size, the same modification time
        const Bytes theirs = variant == 0 ? randomBytes(77, 777) : randomBytes(78, 1010);
        const int64_t mtime = fileFacts(a.root / "f1.txt").mtimeMs;
        a.dev->hooks.afterDeleteHereCheck = [&](const std::string &path) {
            writeFile(a.root / path, theirs);
            if (variant == 1) setModifiedTime(a.root / path, mtime);
        };
        auto res = a.dev->deleteHere({"f1.txt"});
        CHECK(res.done.empty());
        CHECK(res.failed.size() == 1 && res.failed[0].first == "f1.txt" && !res.failed[0].second.empty());
        CHECK(readFile(a.root / "f1.txt") == theirs);
        CHECK(!fs::exists(l.g.p.w.base / "trash"));
        a.dev->hooks.afterDeleteHereCheck = nullptr;
        CHECK(a.dev->publish().ok());  // the next walk decides: the person's bytes are put
        CHECK(readFile(a.root / "f1.txt") == theirs);
    }
}

// F5: a second answer for a file that is not waiting any more is reported, not ignored.
TEST(comeback_f5_a_repeated_answer_is_reported) {
    GoneForGood l("comeback_f5_again");
    auto &a = l.g.p.a;
    a.dev->trashFunction = trashInto(l.g.p.w.base / "trash");
    CHECK(a.dev->publish().ok());
    auto first = a.dev->deleteHere({"f1.txt"});
    CHECK(first.done == std::vector<std::string>{"f1.txt"} && first.failed.empty());
    auto again = a.dev->deleteHere({"f1.txt"});
    CHECK(again.done.empty());
    CHECK(again.failed.size() == 1 && again.failed[0].first == "f1.txt" && !again.failed[0].second.empty());
    CHECK_EQ(filesOf(l.g.p.w.base / "trash").size(), size_t(1));
}

// F7: a kept copy the drive shows whose own pieces are gone from the bucket is no copy: this computer does not follow it (its file would be
// removed and no usable copy would remain); it is asked, as for any deleted file whose bytes are gone.
TEST(comeback_f7_a_kept_copy_whose_pieces_are_lost_is_not_a_safe_copy) {
    World w("comeback_f7");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem), c(w.base, "C", w.mem);
    writeFile(a.root / "f1.txt", randomBytes(1, 900));
    writeFile(a.root / "f2.txt", randomBytes(2, 1100));
    a.sync();
    b.sync();
    c.sync();
    writeFile(b.root / "f1.txt", randomBytes(10, 1010));
    b.sync();
    a.sync();
    c.sync();
    fs::remove(b.root / "f1.txt");
    b.sync();
    erasePacksOf(w.mem, "f1.txt", 1010);
    for (Node *n : {&a, &c}) {
        fs::remove(n->state / "snapshot");
        n->restart();
    }
    CHECK(a.dev->publish().ok());
    CHECK_EQ(a.dev->keepAsCopies({"f1.txt"}), size_t(1));
    CHECK(a.dev->publish().ok());
    CHECK(readFile(a.root / "f1 (kept copy 1).txt") == randomBytes(10, 1010));
    erasePacksOf(w.mem, "f1 (kept copy 1).txt", 1010);  // the copy's pieces are lost too
    const size_t puts = putsIn(w.mem);
    auto r = c.dev->publish();
    CHECK(r.ok());
    CHECK_EQ(putsIn(w.mem), puts);
    CHECK_EQ(r.value.awaitingChoice, uint64_t(1));
    CHECK(c.dev->awaitingChoicePaths() == std::vector<std::string>{"f1.txt"});
    CHECK(c.dev->pull().ok());
    CHECK(readFile(c.root / "f1.txt") == randomBytes(10, 1010));  // the only copy stays
}

// F3: the doubt file's list of paths this program settled belongs to the snapshot that stood while it was written. When the snapshot is lost
// a second time in the same open window, that list is dropped: a path another computer deleted meanwhile does not come back.
TEST(comeback_f3_a_second_snapshot_loss_in_one_doubt_window_drops_the_settled_list) {
    World w("comeback_f3");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(b.root / "other.txt", randomBytes(6, 500));
    writeFile(b.root / "held.txt", randomBytes(7, 1234));
    writeFile(b.root / "p.txt", randomBytes(8, 640));
    b.sync();
    a.sync();
    fs::remove(b.root / "held.txt");
    b.sync();
    erasePacksOf(w.mem, "held.txt", 1234);  // the window stays open: this file waits for the person's choice
    fs::remove(a.state / "snapshot");
    a.restart();
    CHECK(a.dev->publish().ok());
    CHECK(a.dev->awaitingChoicePaths() == std::vector<std::string>{"held.txt"});
    CHECK(fs::exists(a.state / "doubt"));
    writeFile(b.root / "p.txt", randomBytes(9, 777));  // another computer changes p.txt; this one pulls it (settled in the open window)
    b.sync();
    CHECK(a.dev->pull().ok());
    CHECK(readFile(a.root / "p.txt") == randomBytes(9, 777));
    fs::remove(b.root / "p.txt");  // and deletes it
    b.sync();
    a.dev.reset();
    fs::remove(a.state / "snapshot");  // a second loss; the doubt file stays
    a.restart();
    const size_t puts = putsIn(w.mem);
    CHECK(a.dev->publish().ok());
    CHECK_EQ(putsIn(w.mem), puts);  // p.txt is not put back
    CHECK(a.dev->pull().ok());
    CHECK(!fs::exists(a.root / "p.txt"));
    b.sync();
    CHECK(!fs::exists(b.root / "p.txt"));
    CHECK(readFile(a.root / "held.txt") == randomBytes(7, 1234));
}

// keptCopyStands: one kept copy of two cut names with the same bytes stands for neither of them; one copy each stands for each.
// (The walk reaches this only when an older version of the bytes is not found safe by itself, so it is asked directly.)
TEST(comeback_s2_a_kept_copy_of_one_cut_name_is_not_taken_for_the_copy_of_another_with_the_same_bytes) {
    const std::string L1 = std::string(240, 'x') + "1.txt", L2 = std::string(240, 'x') + "2.txt";
    const std::string cutStem(235, 'x');
    const std::string K1 = cutStem + " (kept copy 1).txt", K2 = cutStem + " (kept copy 2).txt";
    Recipe same, other;
    same.size = 1010;
    RecipePiece rp;
    rp.fp[0] = 7;
    rp.length = 1010;
    same.pieces.push_back(rp);
    other = same;
    other.pieces[0].fp[0] = 8;
    DeviceId d{};
    d[0] = 1;
    uint64_t seq = 0;
    std::vector<Batch> bs;
    auto put = [&](const std::string &path, const Recipe &r) {
        Batch b;
        b.device = d;
        b.deviceName = "A";
        b.sequence = ++seq;
        b.lamport = seq;
        b.timeMs = 1700000000000LL + int64_t(seq);
        Change c;
        c.kind = Change::Put;
        c.path = path;
        c.recipe = r;
        b.changes.push_back(c);
        bs.push_back(b);
        return VersionId{d, seq, 0};
    };
    auto del = [&](const std::string &path, const VersionId &base) {
        Batch b;
        b.device = d;
        b.deviceName = "A";
        b.sequence = ++seq;
        b.lamport = seq;
        b.timeMs = 1700000000000LL + int64_t(seq);
        Change c;
        c.kind = Change::Delete;
        c.path = path;
        c.base = base;
        b.changes.push_back(c);
        bs.push_back(b);
    };
    del(L1, put(L1, same));
    del(L2, put(L2, same));
    put(K1, same);
    auto stands = [&](const std::string &path, const Recipe &r) {
        DriveState ds;
        for (const Batch &b : bs) ds.addBatch(b);
        const State st = ds.state();
        return keptCopyStandsForTest(st, ds, path, r, [](const std::string &, const VersionId &) { return 1; });
    };
    CHECK_EQ(stands(L1, same), 0);  // one copy, two files of these bytes cut to its name: it is not known whose it is
    CHECK_EQ(stands(L2, same), 0);
    put(K2, same);
    CHECK_EQ(stands(L1, same), 1);  // a copy each
    CHECK_EQ(stands(L2, same), 1);
    put(K1.substr(0, K1.size() - 4) + "x.txt", other);
    CHECK_EQ(stands(L1, other), 0);  // other bytes: not that copy
}
