#include <chrono>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <thread>
#ifndef _WIN32
#include <unistd.h>
#endif
#include "check.h"
#include "device.h"
#include "drivestate.h"
#include "memstore.h"

using namespace jd;
using jdtest::CountingStore;
using jdtest::FailingStore;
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

// Bytes from a fixed seed, from the engine's raw output only (the same on every compiler).
Bytes randomBytes(uint64_t seed, size_t n) {
    std::mt19937_64 g(seed);
    Bytes b(n);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v = g();
        for (int k = 0; k < 8; ++k) b[i + size_t(k)] = uint8_t(v >> (8 * k));
    }
    for (; i < n; ++i) b[i] = uint8_t(g());
    return b;
}

// Every call gives the file a time no other call gave, so an edit never hides
// behind an unchanged size and time.
void setMtime(const fs::path &p, std::error_code &ec) {
    static const fs::file_time_type base = fs::file_time_type::clock::now() - std::chrono::hours(24);
    static int counter = 0;
    fs::last_write_time(p, base + std::chrono::seconds(++counter), ec);
}
void setMtime(const fs::path &p) {
    std::error_code ec;
    setMtime(p, ec);
    if (ec) throw fs::filesystem_error("cannot set file time", p, ec);
}

void writeFile(const fs::path &p, const Bytes &b) {
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        if (!b.empty()) o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    setMtime(p);
}

Bytes readFile(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

struct Disk {
    std::map<std::string, Bytes> files;
    std::set<std::string> dirs;
};
Disk readDisk(const fs::path &root) {
    Disk d;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it) {
        std::string rel = fs::relative(it->path(), root).generic_string();
        if (it->is_directory()) d.dirs.insert(rel);
        else if (it->is_regular_file()) d.files[rel] = readFile(it->path());
    }
    return d;
}

State stateOf(ObjectStore &store, std::vector<Batch> *all = nullptr) {
    DriveState ds;
    JournalReader reader(store);
    auto devs = reader.devices();
    CHECK(devs.ok());
    for (const DeviceId &d : devs.value) {
        auto got = reader.readAfter(d, 0);
        CHECK(got.ok());
        for (Batch &b : got.value) {
            if (all) all->push_back(b);
            ds.addBatch(std::move(b));
        }
    }
    return ds.state();
}

// The drive's state is exactly the folder, and every file restores to the same bytes.
void checkDrive(ObjectStore &store, const fs::path &root, const fs::path &scratch) {
    Disk disk = readDisk(root);
    State s = stateOf(store);
    CHECK_EQ(s.files.size(), disk.files.size());
    CHECK(s.folders == disk.dirs);
    PieceIndex index;
    CHECK(index.rebuild(store).ok());
    FileStore fstore(store, index);
    int n = 0;
    for (const auto &kv : disk.files) {
        auto it = s.files.find(kv.first);
        CHECK(it != s.files.end());
        if (it == s.files.end()) continue;
        CHECK(!it->second.conflictCopy);
        CHECK_EQ(it->second.size, uint64_t(kv.second.size()));
        fs::path out = scratch / ("restored" + std::to_string(n++));
        Status st = fstore.restoreFile(it->second.recipe(), out);
        CHECK(st.ok());
        if (st.ok()) CHECK(readFile(out) == kv.second);
        std::error_code ec;
        fs::remove(out, ec);
    }
}

// Reads the journal as one device wrote it, and checks that nothing was written
// twice: every put and delete names the version the path had before it, a put
// changes something, a delete removes something, and folders are added once.
// Also that every piece any batch names is stored and reads back.
void checkJournal(ObjectStore &store, const DeviceId &dev) {
    JournalReader reader(store);
    auto got = reader.readAfter(dev, 0);
    CHECK(got.ok());
    PieceIndex index;
    CHECK(index.rebuild(store).ok());
    std::map<std::string, std::pair<VersionId, Change>> current;
    std::set<std::string> folders;
    uint64_t seq = 0;
    for (const Batch &b : got.value) {
        CHECK_EQ(b.sequence, ++seq);
        for (uint32_t i = 0; i < b.changes.size(); ++i) {
            const Change &c = b.changes[i];
            VersionId v;
            v.device = b.device;
            v.sequence = b.sequence;
            v.index = i;
            auto it = current.find(c.path);
            if (c.kind == Change::Folder) {
                CHECK(folders.insert(c.path).second);
            } else if (c.kind == Change::Delete && c.base.none()) {
                CHECK(folders.erase(c.path) == 1);
            } else if (c.kind == Change::Delete) {
                CHECK(it != current.end());
                if (it != current.end()) {
                    CHECK(c.base == it->second.first);
                    current.erase(it);
                }
            } else {
                if (it == current.end()) {
                    CHECK(c.base.none());
                } else {
                    CHECK(c.base == it->second.first);
                    const Change &old = it->second.second;
                    bool same = old.recipe.size == c.recipe.size && old.executable == c.executable &&
                                old.recipe.pieces.size() == c.recipe.pieces.size();
                    for (size_t k = 0; same && k < c.recipe.pieces.size(); ++k)
                        same = old.recipe.pieces[k].fp == c.recipe.pieces[k].fp;
                    CHECK(!same);  // the same change twice
                }
                current[c.path] = {v, c};
                for (const RecipePiece &p : c.recipe.pieces) {
                    PieceLocation where;
                    CHECK(index.find(p.fp, where));
                    if (index.find(p.fp, where)) CHECK(readPiece(store, where, p.fp).ok());
                }
            }
        }
    }
}

// A tree from a fixed seed: nested folders, empty files, and mostly small ones.
void buildTree(const fs::path &root, uint64_t seed, int files, size_t bigFile) {
    std::mt19937_64 g(seed);
    for (int i = 0; i < files; ++i) {
        std::string dir;
        for (uint64_t d = g() % 4; d > 0; --d) dir += "d" + std::to_string(g() % 5) + "/";
        size_t size = i % 17 == 0 ? 0 : size_t(1 + g() % 6000);
        if (i % 50 == 7) size = 200000 + size_t(g() % 300000);
        writeFile(root / (dir + "f" + std::to_string(i) + (i % 3 ? ".txt" : "")), randomBytes(seed * 1000 + uint64_t(i), size));
    }
    if (bigFile) writeFile(root / "big/data.bin", randomBytes(seed + 7, bigFile));
    fs::create_directories(root / "empty/inner");
}

// Pull tests do not depend on how much room this machine's disk has: the reserve is small
// except in the tests that are about it.
Device::Options smallReserve() {
    Device::Options o;
    o.reserveBytes = 1 << 20;
    return o;
}

struct Rig {
    fs::path base, root, state, scratch;
    explicit Rig(const std::string &name) {
        base = freshDir(name);
        root = base / "folder";
        state = base / "state";
        scratch = base / "scratch";
        fs::create_directories(root);
        fs::create_directories(scratch);
    }
    ~Rig() {
        std::error_code ec;
        fs::remove_all(base, ec);
    }
};

}  // namespace

TEST(device_first_publish_lists_the_tree_and_restores_every_file) {
    Rig rig("dev_first");
    buildTree(rig.root, 11, 300, 20u << 20);
    MemStore mem;
    Device dev(mem, rig.root, rig.state, smallReserve());
    auto r = dev.publish();
    CHECK(r.ok());
    if (!r.ok()) std::printf("  publish: %s\n", r.status.message.c_str());
    Disk disk = readDisk(rig.root);
    CHECK_EQ(r.value.filesScanned, uint64_t(disk.files.size()));
    CHECK_EQ(r.value.putsJournaled, uint64_t(disk.files.size()));
    CHECK_EQ(r.value.filesStored, uint64_t(disk.files.size()));
    CHECK_EQ(r.value.skipped, uint64_t(0));
    CHECK(r.value.bytesUploaded > (20u << 20));
    CHECK(r.value.storeRequests > 0);
    CHECK(r.value.batchesWritten == 1);
    checkDrive(mem, rig.root, rig.scratch);
    checkJournal(mem, dev.id());
    CHECK(fs::exists(rig.state / "snapshot"));
    CHECK(!fs::exists(rig.root / "snapshot"));
}

TEST(device_writes_version_5_batches_with_empty_lists) {
    Rig rig("dev_v3");
    writeFile(rig.root / "a.txt", randomBytes(31, 900));
    writeFile(rig.root / "d/b.txt", randomBytes(32, 700));
    MemStore mem;
    Device dev(mem, rig.root, rig.state, smallReserve());
    CHECK(dev.publish().ok());
    writeFile(rig.root / "a.txt", randomBytes(33, 910));
    fs::remove(rig.root / "d/b.txt");
    CHECK(dev.publish().ok());
    // every batch, from the first one, is version 5 (the stamp) on the wire, and no change names anything
    size_t seen = 0;
    for (uint64_t seq = 1; seq <= 2; ++seq) {
        const std::string key = journalKey(dev.id(), seq);
        CHECK(mem.objects.count(key) == 1);
        if (!mem.objects.count(key)) continue;
        CHECK_EQ(int(mem.objects[key][8]), 5);
        auto b = decodeBatch(mem.objects[key], key);
        CHECK(b.ok());
        CHECK_EQ(b.value.version, uint32_t(5));
        for (const Change &c : b.value.changes) {
            CHECK(c.replaces.empty());
            CHECK_EQ(int(c.marks), 0);
            ++seen;
        }
    }
    CHECK(seen >= 4);
}

TEST(device_fold_of_a_delete_with_a_list_creates_no_folder) {
    Rig a("dev_fold_list_a"), b("dev_fold_list_b");
    MemStore mem;
    writeFile(a.root / "one.txt", randomBytes(41, 500));
    Device da(mem, a.root, a.state, smallReserve()), db(mem, b.root, b.state, smallReserve());
    CHECK(da.publish().ok());
    // another computer's journal: a delete with a list of replaced versions, at a path nothing ever held
    DeviceId other{};
    other[0] = 0x77;
    JournalWriter w(mem, other, "Other");
    w.observe(10);
    Change d;
    d.kind = Change::Delete;
    d.path = "gone/deeper/f.txt";
    d.replaces = {VersionId{other, 1, 5}, VersionId{da.id(), 1, 0}};
    d.marks = 0x81;
    CHECK(w.append({d}, 1700000000000LL).ok());
    auto g = db.pull();
    CHECK(g.ok());
    CHECK(g.value.damagedJournalKeys.empty());
    CHECK(fs::exists(b.root / "one.txt"));
    CHECK(!fs::exists(b.root / "gone"));
    State s = stateOf(mem);
    CHECK(s.folders.count("gone") == 0 && s.folders.count("gone/deeper") == 0);
    CHECK_EQ(s.files.size(), size_t(1));
    // and the next publish of the first computer reads the batch without trouble
    writeFile(a.root / "two.txt", randomBytes(42, 300));
    CHECK(da.sync().ok());
    CHECK(!fs::exists(a.root / "gone"));
}

TEST(device_second_publish_with_nothing_changed_makes_no_request) {
    Rig rig("dev_second");
    buildTree(rig.root, 12, 200, 0);
    MemStore mem;
    CountingStore counting(mem);
    Device dev(counting, rig.root, rig.state, smallReserve());
    CHECK(dev.publish().ok());
    const int before = counting.total();
    const size_t objects = mem.objects.size();
    auto r = dev.publish();
    CHECK(r.ok());
    CHECK_EQ(counting.total(), before);
    CHECK_EQ(mem.objects.size(), objects);
    CHECK_EQ(r.value.storeRequests, uint64_t(0));
    CHECK_EQ(r.value.putsJournaled + r.value.deletesJournaled + r.value.batchesWritten + r.value.filesStored,
             uint64_t(0));
    // a restarted program does need to look at the bucket once (its pieces, its journal), but writes nothing
    Device again(counting, rig.root, rig.state, smallReserve());
    auto r2 = again.publish();
    CHECK(r2.ok());
    CHECK(again.id() == dev.id());
    CHECK_EQ(mem.objects.size(), objects);
    CHECK_EQ(r2.value.filesStored, uint64_t(0));
}

TEST(device_a_lost_snapshot_is_rebuilt_from_the_journal) {
    Rig rig("dev_lostsnap");
    buildTree(rig.root, 13, 60, 0);
    MemStore mem;
    {
        Device dev(mem, rig.root, rig.state, smallReserve());
        CHECK(dev.publish().ok());
    }
    fs::remove(rig.state / "snapshot");
    Device dev(mem, rig.root, rig.state, smallReserve());
    auto r = dev.publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.filesStored, uint64_t(0));
    CHECK_EQ(r.value.batchesWritten, uint64_t(0));
    // a damaged one too
    { std::ofstream o(rig.state / "snapshot", std::ios::binary | std::ios::trunc); o << "JDSNAP junk"; }
    Device dev2(mem, rig.root, rig.state, smallReserve());
    r = dev2.publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.batchesWritten, uint64_t(0));
    checkJournal(mem, dev.id());
}

TEST(device_state_folder_inside_the_folder_is_refused) {
    Rig rig("dev_stateinside");
    MemStore mem;
    Device dev(mem, rig.root, rig.root / "state", smallReserve());
    CHECK(!dev.publish().ok());
}

TEST(device_follows_edit_delete_rename_new_folder_and_touch) {
    Rig rig("dev_changes");
    buildTree(rig.root, 14, 80, 0);
    MemStore mem;
    Device dev(mem, rig.root, rig.state, smallReserve());
    CHECK(dev.publish().ok());
    // touched but unchanged: the time moves, nothing is journaled, nothing is uploaded
    fs::path some = rig.root / "f1.txt";
    if (!fs::exists(some)) some = readDisk(rig.root).files.begin()->first, some = rig.root / some;
    setMtime(some);
    size_t objects = mem.objects.size();
    auto r = dev.publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.filesStored, uint64_t(1));
    CHECK_EQ(r.value.putsJournaled, uint64_t(0));
    CHECK_EQ(r.value.batchesWritten, uint64_t(0));
    CHECK_EQ(r.value.bytesUploaded, uint64_t(0));
    CHECK_EQ(mem.objects.size(), objects);
    // and the new time is remembered: the next round does not read it again
    r = dev.publish();
    CHECK_EQ(r.value.filesStored, uint64_t(0));
    Device restarted(mem, rig.root, rig.state, smallReserve());
    r = restarted.publish();
    CHECK_EQ(r.value.filesStored, uint64_t(0));
    // edit, delete, rename, new empty folder
    Disk before = readDisk(rig.root);
    auto nth = [&](size_t k) { auto it = before.files.begin(); std::advance(it, std::ptrdiff_t(k)); return it->first; };
    writeFile(rig.root / nth(3), randomBytes(901, 777));
    fs::remove(rig.root / nth(5));
    fs::create_directories(rig.root / "moved");
    fs::rename(rig.root / nth(9), rig.root / "moved/renamed.bin");
    fs::create_directories(rig.root / "brand/new/folder");
    r = restarted.publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.putsJournaled, uint64_t(2));    // the edit and the new name
    CHECK_EQ(r.value.deletesJournaled, uint64_t(2));  // the delete and the old name
    CHECK_EQ(r.value.foldersJournaled, uint64_t(1));  // brand/new/folder, the one empty leaf
    checkDrive(mem, rig.root, rig.scratch);
    checkJournal(mem, dev.id());
    // removing a folder, and a folder that gets a file in it
    fs::remove_all(rig.root / "empty");
    writeFile(rig.root / "brand/new/folder/x.txt", randomBytes(5, 50));
    r = restarted.publish();
    CHECK(r.ok());
    checkDrive(mem, rig.root, rig.scratch);
    checkJournal(mem, dev.id());
}

namespace {
void aloneOverRandomRounds(int files, int rounds) {
    Rig rig("dev_rounds");
    buildTree(rig.root, 15, files, 0);
    MemStore mem;
    Device dev(mem, rig.root, rig.state, smallReserve());
    CHECK(dev.publish().ok());
    std::mt19937_64 g(424242);
    int renames = 0;
    for (int round = 0; round < rounds; ++round) {
        for (int step = 1 + int(g() % 6); step > 0; --step) {
            Disk d = readDisk(rig.root);
            if (d.files.empty()) break;
            auto it = d.files.begin();
            std::advance(it, std::ptrdiff_t(g() % d.files.size()));
            const fs::path p = rig.root / it->first;
            switch (g() % 8) {
            case 0: case 1: writeFile(p, randomBytes(g(), size_t(g() % 4000))); break;  // edit (maybe to empty)
            case 2: fs::remove(p); break;
            case 3: fs::create_directories(rig.root / "r" / std::to_string(round)); fs::rename(p, rig.root / "r" / std::to_string(round) / ("n" + std::to_string(renames++))); break;
            case 4: fs::create_directories(rig.root / ("newdir" + std::to_string(round) + "_" + std::to_string(step))); break;
            case 5: setMtime(p); break;  // touched, same bytes
            case 6: writeFile(rig.root / ("new" + std::to_string(round) + "_" + std::to_string(step)), randomBytes(g(), size_t(g() % 3000))); break;
            default:  // edit back to what some other file has: same pieces under a new path
                writeFile(p, randomBytes(77, 1500));
            }
        }
        // drop empty leftovers the way a user would, now and then
        if (round % 7 == 6) {
            for (auto &e : fs::directory_iterator(rig.root)) {
                std::error_code ec;
                if (e.is_directory() && fs::is_empty(e.path(), ec)) { fs::remove(e.path(), ec); break; }
            }
        }
        auto r = dev.publish();
        CHECK(r.ok());
        if (!r.ok()) { std::printf("  round %d: %s\n", round, r.status.message.c_str()); break; }
        checkDrive(mem, rig.root, rig.scratch);
        checkJournal(mem, dev.id());
        if (round % 10 == 9) { Device again(mem, rig.root, rig.state, smallReserve()); CHECK(again.publish().ok()); }
    }
    State s = stateOf(mem);
    for (auto &kv : s.files) CHECK(!kv.second.conflictCopy);
}
}  // namespace

TEST(device_alone_over_10_rounds_of_random_changes_makes_no_conflict) { aloneOverRandomRounds(40, 10); }
SLOW_TEST(device_slow_alone_over_30_rounds_of_random_changes_makes_no_conflict) { aloneOverRandomRounds(120, 30); }

namespace {

// One tree change, the same every time it is made: new files, edits, a delete,
// a rename, an empty folder and a removed one.
void changeTree(const fs::path &root) {
    writeFile(root / "new/a.txt", randomBytes(1, 3000));
    writeFile(root / "new/b.txt", randomBytes(2, 5000));
    writeFile(root / "new/e.txt", Bytes());
    Disk d = readDisk(root);
    auto nth = [&](size_t k) { auto it = d.files.begin(); std::advance(it, std::ptrdiff_t(k)); return it->first; };
    writeFile(root / nth(1), randomBytes(3, 4000));
    writeFile(root / nth(2), randomBytes(4, 100));
    fs::remove(root / nth(4));
    fs::create_directories(root / "moved");
    fs::rename(root / nth(6), root / "moved/r.bin");
    fs::create_directories(root / "fresh/empty");
    fs::remove_all(root / "empty");
}

struct StopRig {
    Rig rig;
    MemStore mem;
    FailingStore failing{mem};
    Device::Options options = smallReserve();
    explicit StopRig(const std::string &name, int files = 14) : rig(name) {
        options.changesPerBatch = 4;     // several batches in a round
        options.packTarget = 40 * 1024;  // and several packs
        buildTree(rig.root, 21, files, 0);
        Device dev(failing, rig.root, rig.state, options);
        CHECK(dev.publish().ok());
        changeTree(rig.root);
    }
};

void checkAfterRecovery(StopRig &s, uint64_t changesInTotal) {
    Device fresh(s.failing, s.rig.root, s.rig.state, s.options);
    s.failing.arm(0);
    auto r = fresh.publish();
    CHECK(r.ok());
    if (!r.ok()) std::printf("  recovery: %s\n", r.status.message.c_str());
    checkDrive(s.mem, s.rig.root, s.rig.scratch);
    checkJournal(s.mem, fresh.id());
    // the second publish after the stop has nothing left to do
    auto again = fresh.publish();
    CHECK(again.ok());
    CHECK_EQ(again.value.putsJournaled + again.value.deletesJournaled + again.value.foldersJournaled, uint64_t(0));
    (void)changesInTotal;
}

}  // namespace

namespace {
void stoppedAtAnyRequest(int files) {
    int covered = 0;
    for (int n = 1; n < 400; ++n) {
        StopRig s("dev_stop_request", files);
        {
            Device dev(s.failing, s.rig.root, s.rig.state, s.options);
            s.failing.arm(n);
            auto r = dev.publish();
            if (!s.failing.failed) {  // the round needed fewer than n requests: every point was tried
                CHECK(r.ok());
                CHECK(n > 5);
                break;
            }
            CHECK(!r.ok() || s.failing.failedOnRoster);  // a failed roster request is no failure of the round
            ++covered;
        }
        checkAfterRecovery(s, 0);
    }
    std::printf("  stopped at each of %d requests of one round\n", covered);
    CHECK(covered >= 6);  // the round no longer lists and reads every pack first, so it makes fewer requests
}
}  // namespace

TEST(device_stopped_at_any_request_loses_and_repeats_nothing) { stoppedAtAnyRequest(14); }
SLOW_TEST(device_slow_stopped_at_any_request_with_a_bigger_tree) { stoppedAtAnyRequest(40); }

TEST(device_stopped_between_batches_and_before_the_snapshot_repeats_nothing) {
    // after batch k, for every k; then after the last batch, just before the snapshot is saved
    int covered = 0;
    for (size_t stopAt = 1; stopAt < 100; ++stopAt) {
        StopRig s("dev_stop_batch");
        bool stopped = false;
        {
            Device dev(s.failing, s.rig.root, s.rig.state, s.options);
            dev.hooks.stopAfterBatch = [&](size_t n) { return stopped = (n == stopAt); };
            s.failing.arm(0);
            auto r = dev.publish();
            if (!stopped) { CHECK(r.ok()); break; }
            CHECK(!r.ok() || s.failing.failedOnRoster);  // a failed roster request is no failure of the round
            ++covered;
        }
        checkAfterRecovery(s, 0);
    }
    CHECK(covered >= 3);
    StopRig s("dev_stop_snapshot");
    {
        Device dev(s.failing, s.rig.root, s.rig.state, s.options);
        dev.hooks.stopBeforeSnapshot = [] { return true; };
        auto r = dev.publish();
        CHECK(!r.ok());
        // the snapshot on disk is the old one, though the journal is ahead of it
        CHECK(r.value.batchesWritten >= 3);
    }
    checkAfterRecovery(s, 0);
    std::printf("  stopped after each of %d batches, and before the snapshot\n", covered);
}

TEST(device_a_file_that_changes_while_it_is_read_waits_for_the_next_round) {
    Rig rig("dev_changing");
    writeFile(rig.root / "steady.txt", randomBytes(1, 500));
    writeFile(rig.root / "moving.txt", randomBytes(2, 500));
    MemStore mem;
    Device dev(mem, rig.root, rig.state, smallReserve());
    int hits = 0;
    dev.hooks.afterStore = [&](const std::string &path) {
        if (path != "moving.txt") return;
        ++hits;
        writeFile(rig.root / path, randomBytes(3, 900));  // another program writes it
    };
    auto r = dev.publish();
    CHECK(r.ok());
    CHECK_EQ(hits, 1);
    CHECK_EQ(r.value.skippedChangedWhileReading, uint64_t(1));
    CHECK_EQ(r.value.putsJournaled, uint64_t(1));
    State s = stateOf(mem);
    CHECK(s.files.count("steady.txt") == 1);
    CHECK(s.files.count("moving.txt") == 0);
    dev.hooks.afterStore = nullptr;
    r = dev.publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.putsJournaled, uint64_t(1));
    checkDrive(mem, rig.root, rig.scratch);
    // an existing file that changes again during the read keeps its old version in the journal
    writeFile(rig.root / "moving.txt", randomBytes(4, 1200));
    dev.hooks.afterStore = [&](const std::string &path) {
        if (path == "moving.txt") writeFile(rig.root / path, randomBytes(5, 1300));
    };
    r = dev.publish();
    CHECK_EQ(r.value.skippedChangedWhileReading, uint64_t(1));
    CHECK_EQ(r.value.putsJournaled, uint64_t(0));
    CHECK_EQ(stateOf(mem).files["moving.txt"].size, uint64_t(900));
    dev.hooks.afterStore = nullptr;
    CHECK(dev.publish().ok());
    checkDrive(mem, rig.root, rig.scratch);
    checkJournal(mem, dev.id());
}

TEST(device_skips_invalid_names_and_counts_them) {
    Rig rig("dev_names");
    // Setup never throws: a name this disk refuses is left out and the counts below follow what it really holds (Windows
    // refuses control characters in a name, APFS a name that is not UTF-8).
    const auto make = [&](const std::string &name, uint32_t seed) {
        std::error_code ec;
        const fs::path p = rig.root / name;
        fs::create_directories(p.parent_path(), ec);
        if (ec) return false;
        {
            std::ofstream o(p, std::ios::binary | std::ios::trunc);
            if (!o.is_open()) return false;
            const Bytes b = randomBytes(seed, 100);
            o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
        }
        setMtime(p, ec);
        return !ec;
    };
    CHECK(make("good.txt", 1));
    CHECK(make("dir/also good.txt", 2));
    const bool lineMade = jdtest::canMakeName(rig.root, "line\nbreak.txt") && make("line\nbreak.txt", 3);      // a control character
    const bool folderMade = jdtest::canMakeName(rig.root, "badfolder\x01") && make("badfolder\x01/inside.txt", 4);  // the folder name has one
    CHECK(make(".jd-private", 5));                                                                         // a name kept for the program
    bool rawNameMade = false;
#ifndef _WIN32
    {
        std::string raw = (rig.root / "bad\xff" "utf8.txt").string();  // not UTF-8
        std::ofstream o(raw, std::ios::binary);
        rawNameMade = o.is_open();
        o << "x";
        std::error_code ec;
        fs::create_symlink("good.txt", rig.root / "link", ec);
        CHECK(!ec);
    }
#endif
    const uint64_t invalid = uint64_t(lineMade) + uint64_t(folderMade) + uint64_t(rawNameMade);
    MemStore mem;
    Device dev(mem, rig.root, rig.state, smallReserve());
    auto r = dev.publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.skippedInvalidName, invalid);
#ifndef _WIN32
    CHECK_EQ(r.value.skipped, invalid + 2);  // and the program's own name and the link
#endif
    CHECK_EQ(r.value.putsJournaled, uint64_t(2));
    State s = stateOf(mem);
    CHECK_EQ(s.files.size(), size_t(2));
    CHECK(s.files.count("good.txt") == 1 && s.files.count("dir/also good.txt") == 1);
    // the same names stay skipped, and nothing else happens
    r = dev.publish();
    CHECK_EQ(r.value.batchesWritten, uint64_t(0));
    CHECK(r.value.skippedInvalidName >= invalid);
}

#ifndef _WIN32
TEST(device_counts_skipped_names_by_reason) {
    Rig rig("dev_names_reason");
    writeFile(rig.root / "good.txt", randomBytes(1, 100));
    writeFile(rig.root / "trailing.", randomBytes(2, 100));
    writeFile(rig.root / "aux.txt", randomBytes(3, 100));
    writeFile(rig.root / "a*b", randomBytes(4, 100));
    writeFile(rig.root / "line\nbreak", randomBytes(5, 100));
    std::string deep;
    for (int i = 0; i < 65; ++i) deep += "d/";
    writeFile(rig.root / (deep + "f"), randomBytes(7, 100));
    MemStore mem;
    Device dev(mem, rig.root, rig.state, smallReserve());
    auto r = dev.publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.putsJournaled, uint64_t(1));
    CHECK_EQ(r.value.skippedSystemName, uint64_t(3));  // a trailing dot, a device name, a reserved character
    CHECK_EQ(r.value.skippedTooLong, uint64_t(1));     // the folder at 65 parts (a longer name cannot exist on disk)
    CHECK_EQ(r.value.skippedInvalidName, uint64_t(5));  // every one of them, with the control character
}
#endif

TEST(device_one_damaged_journal_object_does_not_stop_the_others) {
    Rig a("dev_damaged_a"), b("dev_damaged_b");
    MemStore mem;
    // a junk object under a device that sorts before every real one
    const std::string junkKey = "journal/00000000000000000000000000000001/000000000001";
    mem.put(junkKey, Bytes{'j', 'u', 'n', 'k'});
    writeFile(a.root / "one.txt", randomBytes(1, 500));
    Device da(mem, a.root, a.state, smallReserve()), db(mem, b.root, b.state, smallReserve());
    auto p = da.publish();
    CHECK(p.ok());
    if (!p.ok()) std::printf("  publish: %s\n", p.status.message.c_str());
    CHECK_EQ(p.value.damagedJournalKeys.size(), size_t(1));
    if (!p.value.damagedJournalKeys.empty()) CHECK_EQ(p.value.damagedJournalKeys[0], junkKey);
    CHECK_EQ(p.value.putsJournaled, uint64_t(1));
    auto g = db.pull();
    CHECK(g.ok());
    CHECK_EQ(g.value.fetched, uint64_t(1));
    CHECK_EQ(g.value.damagedJournalKeys.size(), size_t(1));
    CHECK(fs::exists(b.root / "one.txt"));
    // a later round still works, and still says so
    writeFile(a.root / "two.txt", randomBytes(2, 500));
    auto s = da.sync();
    CHECK(s.ok());
    CHECK_EQ(s.value.pulled.damagedJournalKeys.size(), size_t(1));
    CHECK(db.pull().ok());
    CHECK(fs::exists(b.root / "two.txt"));
}

TEST(device_a_damaged_batch_in_the_middle_makes_the_later_ones_wait) {
    Rig a("dev_damaged_mid_a"), b("dev_damaged_mid_b");
    MemStore mem;
    Device da(mem, a.root, a.state, smallReserve());
    for (int i = 1; i <= 3; ++i) {
        writeFile(a.root / ("f" + std::to_string(i)), randomBytes(uint64_t(i), 300));
        CHECK(da.publish().ok());
    }
    const std::string key2 = journalKey(da.id(), 2);
    mem.objects[key2] = Bytes{1, 2, 3, 4};
    Device db(mem, b.root, b.state, smallReserve());
    auto g = db.pull();
    CHECK(g.ok());
    CHECK_EQ(g.value.fetched, uint64_t(1));  // batch 1 only: 3 waits behind the damaged 2
    CHECK(fs::exists(b.root / "f1") && !fs::exists(b.root / "f2") && !fs::exists(b.root / "f3"));
    CHECK_EQ(g.value.damagedJournalKeys.size(), size_t(1));
    if (!g.value.damagedJournalKeys.empty()) CHECK_EQ(g.value.damagedJournalKeys[0], key2);
}

TEST(device_its_own_damaged_batch_is_not_written_over) {
    Rig a("dev_damaged_own");
    MemStore mem;
    DeviceId id;
    {
        Device da(mem, a.root, a.state, smallReserve());
        writeFile(a.root / "f1", randomBytes(1, 300));
        CHECK(da.publish().ok());
        id = da.id();
    }
    mem.objects[journalKey(id, 2)] = Bytes{9, 9};
    Device again(mem, a.root, a.state, smallReserve());
    writeFile(a.root / "f2", randomBytes(2, 300));
    auto p = again.publish();
    CHECK(p.ok());
    if (!p.ok()) std::printf("  publish: %s\n", p.status.message.c_str());
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));
    // The device took a new id (nobody reads past the damage), so the old journal is untouched.
    CHECK(again.id() != id);
    CHECK(mem.objects.count(journalKey(id, 3)) == 0);
    CHECK(mem.objects.count(journalKey(again.id(), 1)) == 1);
    CHECK(mem.objects[journalKey(id, 2)] == (Bytes{9, 9}));
}

// The History pages list what the device's in-memory drive holds, so its generation must move with every change to it,
// even when no file here is written (the pull skips it, never had it, or only a folder record came), and not otherwise.
TEST(device_generation_moves_when_a_pull_skips_a_file_with_an_unpublished_edit) {
    Rig a("dev_gen_wait_a"), b("dev_gen_wait_b");
    MemStore mem;
    writeFile(a.root / "f.txt", randomBytes(1, 400));
    Device da(mem, a.root, a.state, smallReserve()), db(mem, b.root, b.state, smallReserve());
    CHECK(da.publish().ok());
    CHECK(db.pull().ok());
    const Bytes mine = randomBytes(9, 300);
    writeFile(b.root / "f.txt", mine);  // changed here, not published
    writeFile(a.root / "f.txt", randomBytes(2, 500));
    CHECK(da.publish().ok());
    const uint64_t g0 = db.driveGeneration();
    auto g = db.pull();
    CHECK(g.ok());
    CHECK_EQ(g.value.waiting, uint64_t(1));
    CHECK_EQ(g.value.fetched, uint64_t(0));
    CHECK(readFile(b.root / "f.txt") == mine);
    CHECK(db.driveGeneration() > g0);
    // Nothing new: nothing moves, for a pull or a poll.
    const uint64_t g1 = db.driveGeneration();
    CHECK(db.pull().ok());
    CHECK(db.poll().ok());
    CHECK_EQ(db.driveGeneration(), g1);
}

TEST(device_generation_moves_when_another_computer_deletes_a_file_this_one_never_had) {
    Rig a("dev_gen_gone_a"), b("dev_gen_gone_b");
    MemStore mem;
    writeFile(a.root / "keep.txt", randomBytes(1, 300));
    Device da(mem, a.root, a.state, smallReserve()), db(mem, b.root, b.state, smallReserve());
    CHECK(da.publish().ok());
    CHECK(db.pull().ok());
    writeFile(a.root / "short.txt", randomBytes(2, 300));
    CHECK(da.publish().ok());
    fs::remove(a.root / "short.txt");
    CHECK(da.publish().ok());
    const uint64_t g0 = db.driveGeneration();
    CHECK(db.pull().ok());
    CHECK(!fs::exists(b.root / "short.txt"));
    CHECK(db.driveGeneration() > g0);
    const uint64_t g1 = db.driveGeneration();
    CHECK(db.poll().ok());
    CHECK_EQ(db.driveGeneration(), g1);
}

TEST(device_generation_moves_for_a_batch_with_only_a_folder_record) {
    Rig a("dev_gen_folder_a"), b("dev_gen_folder_b");
    MemStore mem;
    writeFile(a.root / "keep.txt", randomBytes(1, 300));
    Device da(mem, a.root, a.state, smallReserve()), db(mem, b.root, b.state, smallReserve());
    CHECK(da.publish().ok());
    CHECK(db.pull().ok());
    fs::create_directories(a.root / "only/a/folder");
    auto p = da.publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));
    const uint64_t g0 = db.driveGeneration();
    CHECK(db.pull().ok());
    CHECK(fs::is_directory(b.root / "only/a/folder"));
    CHECK(db.driveGeneration() > g0);
    // The publisher's own batch moves its own, too.
    CHECK(da.driveGeneration() > 0);
    const uint64_t a0 = da.driveGeneration();
    fs::create_directories(a.root / "another");
    CHECK(da.publish().ok());
    CHECK(da.driveGeneration() > a0);
}

TEST(device_generation_moves_when_damage_is_repaired_and_when_the_drive_is_read_again) {
    Rig a("dev_gen_repair_a"), b("dev_gen_repair_b");
    MemStore mem;
    Device da(mem, a.root, a.state, smallReserve());
    for (int i = 1; i <= 3; ++i) {
        writeFile(a.root / ("f" + std::to_string(i)), randomBytes(uint64_t(i), 300));
        CHECK(da.publish().ok());
    }
    const std::string key2 = journalKey(da.id(), 2);
    const Bytes good = mem.objects[key2];
    mem.objects[key2] = Bytes{1, 2, 3, 4};
    Device db(mem, b.root, b.state, smallReserve());
    CHECK(db.pull().ok());
    CHECK(!fs::exists(b.root / "f2"));
    const uint64_t g0 = db.driveGeneration();
    CHECK(db.pull().ok());  // still damaged: nothing new
    CHECK_EQ(db.driveGeneration(), g0);
    mem.objects[key2] = good;
    auto g = db.pull();
    CHECK(g.ok());
    CHECK(fs::exists(b.root / "f2") && fs::exists(b.root / "f3"));
    const uint64_t g1 = db.driveGeneration();
    CHECK(g1 > g0);
    // A check of the drive reads every journal again, into a new drive state.
    CHECK(db.verify().ok());
    CHECK(db.driveGeneration() > g1);
}

namespace {
FreeSpace fakeSpace(uint64_t available, uint64_t total) {
    FreeSpace f;
    f.known = true;
    f.available = available;
    f.total = total;
    return f;
}
}  // namespace

TEST(device_pull_checks_the_disk_has_room) {
    Rig a("dev_room_a"), b("dev_room_b");
    MemStore mem;
    Device da(mem, a.root, a.state, smallReserve());
    writeFile(a.root / "a.bin", randomBytes(1, 100000));
    writeFile(a.root / "b.bin", randomBytes(2, 100000));
    writeFile(a.root / "c.bin", randomBytes(3, 100000));
    CHECK(da.publish().ok());
    Device::Options o;
    o.reserveBytes = 10000;
    Device db(mem, b.root, b.state, o);
    uint64_t available = 250000;
    db.hooks.freeSpace = [&](const fs::path &) { return fakeSpace(available, uint64_t(1) << 30); };
    auto g = db.pull();
    CHECK(g.ok());
    // 250,000 - 10,000 reserve leaves room for two of the three
    CHECK_EQ(g.value.fetched, uint64_t(2));
    CHECK_EQ(g.value.noRoom, uint64_t(1));
    CHECK(fs::exists(b.root / "a.bin") && fs::exists(b.root / "b.bin") && !fs::exists(b.root / "c.bin"));
    // with room again, the next pull brings the rest
    available = uint64_t(1) << 30;
    g = db.pull();
    CHECK(g.ok());
    CHECK_EQ(g.value.fetched, uint64_t(1));
    CHECK_EQ(g.value.noRoom, uint64_t(0));
    CHECK(fs::exists(b.root / "c.bin"));
}

TEST(device_pull_default_reserve_is_the_larger_of_1_gb_or_5_percent) {
    const uint64_t gb = uint64_t(1) << 30;
    Rig a("dev_room2_a");
    MemStore mem;
    Device da(mem, a.root, a.state);
    writeFile(a.root / "f.bin", randomBytes(1, 200000));
    CHECK(da.publish().ok());
    struct Case { uint64_t total, available; bool fetched; };
    // 100 GB: 5 GB kept free; 10 GB: 1 GB kept free
    const Case cases[] = {{100 * gb, 5 * gb + 100000, false}, {100 * gb, 5 * gb + 300000, true},
                          {10 * gb, gb + 100000, false},       {10 * gb, gb + 300000, true}};
    int n = 0;
    for (const Case &c : cases) {
        Rig b("dev_room2_b" + std::to_string(n++));
        Device db(mem, b.root, b.state);
        db.hooks.freeSpace = [&](const fs::path &) { return fakeSpace(c.available, c.total); };
        auto g = db.pull();
        CHECK(g.ok());
        CHECK_EQ(g.value.fetched, uint64_t(c.fetched ? 1 : 0));
        CHECK_EQ(g.value.noRoom, uint64_t(c.fetched ? 0 : 1));
        CHECK_EQ(fs::exists(b.root / "f.bin"), c.fetched);
    }
    // a disk that cannot say how much room it has does not stop the pull
    Rig b("dev_room2_unknown");
    Device db(mem, b.root, b.state);
    db.hooks.freeSpace = [&](const fs::path &) { return FreeSpace{}; };
    CHECK_EQ(db.pull().value.fetched, uint64_t(1));
}

TEST(device_pull_refuses_a_file_that_repeats_one_piece_past_the_room) {
    // 1,000 copies of one 200,000-byte piece: a journal object of 36 KB that
    // claims a file of 200 MB
    Rig a("dev_bomb_a"), v("dev_bomb_v");
    MemStore mem;
    Device da(mem, a.root, a.state, smallReserve());
    writeFile(a.root / "small.bin", Bytes(200000, 'z'));
    CHECK(da.publish().ok());
    JournalReader jr(mem);
    auto devs = jr.devices();
    CHECK_EQ(devs.value.size(), size_t(1));
    auto bs = jr.readAfter(devs.value[0], 0);
    CHECK(!bs.value.empty() && !bs.value[0].changes.empty());
    if (bs.value.empty() || bs.value[0].changes.empty()) return;
    RecipePiece piece = bs.value[0].changes[0].recipe.pieces[0];
    Batch b;
    b.device.fill(9);
    b.deviceName = "evil";
    b.sequence = 1;
    b.lamport = 50;
    b.timeMs = 1;
    Change c;
    c.kind = Change::Put;
    c.path = "bomb.bin";
    for (int i = 0; i < 1000; ++i) c.recipe.pieces.push_back(piece);
    c.recipe.size = uint64_t(piece.length) * 1000;
    b.changes.push_back(c);
    Bytes enc = encodeBatch(b).value;
    CHECK(enc.size() < 40000);
    mem.put(journalKey(b.device, 1), enc);
    Device::Options o;
    o.reserveBytes = 1 << 20;
    Device dv(mem, v.root, v.state, o);
    dv.hooks.freeSpace = [&](const fs::path &) { return fakeSpace(100u << 20, uint64_t(1) << 40); };
    auto g = dv.pull();
    CHECK(g.ok());
    CHECK_EQ(g.value.noRoom, uint64_t(1));
    CHECK_EQ(g.value.fetched, uint64_t(1));  // the small file is fine
    CHECK(!fs::exists(v.root / "bomb.bin"));
    CHECK(fs::exists(v.root / "small.bin"));
}

SLOW_TEST(device_speed_unchanged_tree_of_20000_files) {
    Rig rig("dev_speed");
    for (int i = 0; i < 20000; ++i) {
        fs::path p = rig.root / ("d" + std::to_string(i % 100)) / ("f" + std::to_string(i));
        if (i % 100 == i / 100 % 100 && !fs::exists(p.parent_path())) fs::create_directories(p.parent_path());
        fs::create_directories(p.parent_path());
        std::ofstream o(p, std::ios::binary);
        o << "file number " << i;
    }
    MemStore mem;
    Device dev(mem, rig.root, rig.state, smallReserve());
    auto t0 = std::chrono::steady_clock::now();
    auto r = dev.publish();
    auto t1 = std::chrono::steady_clock::now();
    CHECK(r.ok());
    CHECK_EQ(r.value.putsJournaled, uint64_t(20000));
    CHECK_EQ(r.value.batchesWritten, uint64_t(2));  // 10,000 changes at most in a batch
    // Right after the first: every file was written moments before it was recorded, so each is read again.
    r = dev.publish();
    auto t2 = std::chrono::steady_clock::now();
    CHECK(r.ok());
    CHECK_EQ(r.value.filesScanned, uint64_t(20000));
    CHECK_EQ(r.value.storeRequests, uint64_t(0));
    CHECK_EQ(r.value.putsJournaled, uint64_t(0));
    // A few seconds later: that second look made fresh records, now well after the writes.
    std::this_thread::sleep_for(std::chrono::seconds(3));
    auto t3 = std::chrono::steady_clock::now();
    r = dev.publish();
    auto t4 = std::chrono::steady_clock::now();
    CHECK(r.ok());
    CHECK_EQ(r.value.storeRequests, uint64_t(0));
    r = dev.publish();
    auto t5 = std::chrono::steady_clock::now();
    CHECK(r.ok());
    CHECK_EQ(r.value.filesRechecked, uint64_t(0));
    CHECK_EQ(r.value.storeRequests, uint64_t(0));
    std::printf("  speed: first publish of 20000 small files %.2f s; unchanged-tree publish right after %.3f s, "
                "3 s later %.3f s, then %.3f s (Release build only means anything)\n",
                std::chrono::duration<double>(t1 - t0).count(), std::chrono::duration<double>(t2 - t1).count(),
                std::chrono::duration<double>(t4 - t3).count(), std::chrono::duration<double>(t5 - t4).count());
}

namespace {
// Makes the system answer "unknown" for the paths the test names, and stops doing so at the end.
struct FactsFault {
    explicit FactsFault(std::function<bool(const fs::path &)> f) { setFactsFault(std::move(f)); }
    ~FactsFault() { setFactsFault(nullptr); }
};
}  // namespace

TEST(device_publish_never_journals_a_delete_for_what_the_system_refuses_to_show) {
    Rig a("dev_unk_pub");
    MemStore mem;
    Device da(mem, a.root, a.state, smallReserve());
    writeFile(a.root / "keep.txt", randomBytes(1, 500));
    writeFile(a.root / "dir/inner/deep.txt", randomBytes(2, 500));
    writeFile(a.root / "dir/side.txt", randomBytes(3, 500));
    CHECK(da.publish().ok());
    {
        // The system refuses to say anything about one file and about one folder.
        FactsFault fault([&](const fs::path &p) { return p == a.root / "keep.txt" || p == a.root / "dir"; });
        auto r = da.publish();
        CHECK(r.ok());
        CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
        CHECK_EQ(r.value.batchesWritten, uint64_t(0));
        CHECK(r.value.skipped >= 2);
    }
    // The system answers again: nothing changed, so nothing is journaled, and the drive still has all three.
    auto r = da.publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.putsJournaled + r.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(stateOf(mem).files.size(), size_t(3));
}

TEST(device_publish_leaves_out_the_paths_it_is_told_to_and_keeps_their_old_entries) {
    Rig a("dev_leave_out");
    MemStore mem;
    Device da(mem, a.root, a.state, smallReserve());
    writeFile(a.root / "busy.txt", randomBytes(1, 500));
    writeFile(a.root / "gone.txt", randomBytes(2, 600));
    writeFile(a.root / "other.txt", randomBytes(3, 700));
    CHECK(da.publish().ok());
    const State before = stateOf(mem);
    CHECK_EQ(before.files.size(), size_t(3));
    // A known path changed, a known path vanished, a new path appeared, and one ordinary file changed.
    writeFile(a.root / "busy.txt", randomBytes(4, 900));
    fs::remove(a.root / "gone.txt");
    writeFile(a.root / "new.txt", randomBytes(5, 400));
    writeFile(a.root / "other.txt", randomBytes(6, 800));
    auto r = da.publish({"busy.txt", "gone.txt", "new.txt"});
    CHECK(r.ok());
    CHECK_EQ(r.value.putsJournaled, uint64_t(1));  // other.txt only
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    State mid = stateOf(mem);
    CHECK_EQ(mid.files.size(), size_t(3));
    CHECK(mid.files.count("busy.txt") && mid.files.count("gone.txt") && !mid.files.count("new.txt"));
    CHECK_EQ(mid.files.at("busy.txt").size, before.files.at("busy.txt").size);  // still the old version
    CHECK(mid.files.at("busy.txt").version == before.files.at("busy.txt").version);
    CHECK_EQ(mid.files.at("other.txt").size, uint64_t(800));
    // Left out is not "unchanged for good": the next call without the set takes all three.
    r = da.publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.putsJournaled, uint64_t(2));
    CHECK_EQ(r.value.deletesJournaled, uint64_t(1));
    State after = stateOf(mem);
    CHECK_EQ(after.files.size(), size_t(3));
    CHECK_EQ(after.files.at("busy.txt").size, uint64_t(900));
    CHECK(after.files.count("new.txt") && !after.files.count("gone.txt"));
}

TEST(device_publish_with_an_empty_leave_out_set_is_the_ordinary_publish) {
    Rig a("dev_leave_none"), b("dev_leave_none_b");
    MemStore ma, mb;
    Device da(ma, a.root, a.state, smallReserve());
    Device db(mb, b.root, b.state, smallReserve());
    for (Rig *r : {&a, &b}) {
        writeFile(r->root / "x.txt", randomBytes(1, 500));
        writeFile(r->root / "d/y.txt", randomBytes(2, 600));
    }
    auto ra = da.publish(std::set<std::string>());
    auto rb = db.publish();
    CHECK(ra.ok() && rb.ok());
    CHECK_EQ(ra.value.putsJournaled, rb.value.putsJournaled);
    CHECK_EQ(ra.value.filesStored, rb.value.filesStored);
    CHECK_EQ(ra.value.skipped, rb.value.skipped);
    CHECK_EQ(stateOf(ma).files.size(), size_t(2));
}

TEST(device_pull_never_replaces_or_deletes_what_the_system_refuses_to_show) {
    Rig a("dev_unk_a"), b("dev_unk_b");
    MemStore mem;
    Device da(mem, a.root, a.state, smallReserve());
    writeFile(a.root / "gone.txt", randomBytes(1, 500));
    writeFile(a.root / "new.txt", randomBytes(2, 500));
    CHECK(da.publish().ok());
    Device db(mem, b.root, b.state, smallReserve());
    CHECK(db.pull().ok());
    // The first computer changes one file and deletes the other.
    writeFile(a.root / "new.txt", randomBytes(3, 600));
    fs::remove(a.root / "gone.txt");
    CHECK(da.publish().ok());
    // On the second, the user has a file where a third path is to appear.
    writeFile(a.root / "third.txt", randomBytes(4, 100));
    CHECK(da.publish().ok());
    const Bytes mine = randomBytes(9, 77);
    writeFile(b.root / "third.txt", mine);
    const Bytes goneBytes = readFile(b.root / "gone.txt"), newBytes = readFile(b.root / "new.txt");
    {
        FactsFault fault([&](const fs::path &p) {
            return p == b.root / "gone.txt" || p == b.root / "new.txt" || p == b.root / "third.txt";
        });
        auto g = db.pull();
        CHECK(g.ok());
        CHECK_EQ(g.value.fetched, uint64_t(0));
        CHECK_EQ(g.value.deleted, uint64_t(0));
        CHECK_EQ(g.value.waiting, uint64_t(3));
    }
    CHECK(readFile(b.root / "gone.txt") == goneBytes);
    CHECK(readFile(b.root / "new.txt") == newBytes);
    CHECK(readFile(b.root / "third.txt") == mine);
    // Once the system answers, the pull goes on: two apply, and the user's own file is still safe.
    auto g = db.pull();
    CHECK(g.ok());
    CHECK_EQ(g.value.fetched, uint64_t(1));
    CHECK_EQ(g.value.deleted, uint64_t(1));
    CHECK(readFile(b.root / "third.txt") == mine);
}

TEST(device_publish_never_journals_a_delete_under_a_folder_whose_listing_broke_off) {
    Rig a("dev_brk_a"), b("dev_brk_b");
    MemStore mem;
    Device da(mem, a.root, a.state, smallReserve());
    for (int i = 0; i < 6; ++i) writeFile(a.root / "box" / ("f" + std::to_string(i)), randomBytes(uint64_t(i + 1), 300));
    writeFile(a.root / "box/sub/deep.txt", randomBytes(20, 300));
    writeFile(a.root / "other.txt", randomBytes(30, 300));
    CHECK(da.publish().ok());
    Device db(mem, b.root, b.state, smallReserve());
    CHECK(db.pull().ok());
    // The disk breaks the listing of "box" off after two names; everything not yet listed looks gone.
    da.hooks.breakListing = [](const std::string &rel, size_t listed) { return rel == "box" && listed == 2; };
    auto r = da.publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.deletesJournaled, uint64_t(0));
    CHECK(r.value.skipped >= 1);
    auto g = db.pull();
    CHECK(g.ok());
    CHECK_EQ(g.value.deleted, uint64_t(0));
    CHECK(readDisk(b.root).files.size() == 8);
    // The folder lists whole again, and a delete the user really made is still journaled.
    da.hooks.breakListing = nullptr;
    fs::remove(a.root / "box/f5");
    r = da.publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.deletesJournaled, uint64_t(1));
}

TEST(device_open_removes_only_its_own_temporary_files) {
    Rig a("dev_tmp_a");
    MemStore mem;
    std::string mine;
    {
        Device d(mem, a.root, a.state, smallReserve());
        writeFile(a.root / "f.txt", randomBytes(1, 100));
        CHECK(d.publish().ok());
        mine = toHex(d.id()).substr(0, 8);
    }
    // Leftovers of this device's own stopped pull, and things that only look like them.
    writeFile(a.root / ("sub/.jd-" + mine + "-7"), randomBytes(2, 50));
    writeFile(a.root / (".jd-" + mine + "-9.jdpart3"), randomBytes(3, 50));
    writeFile(a.root / "sub/.jd-0badf00d-4", randomBytes(4, 50));                 // another device's
    writeFile(a.root / ("keepers/.jd-" + mine + "-5/precious.txt"), randomBytes(5, 50));  // a FOLDER with such a name
    Device d(mem, a.root, a.state, smallReserve());
    CHECK(d.open().ok());
    CHECK(!fs::exists(a.root / ("sub/.jd-" + mine + "-7")));
    CHECK(!fs::exists(a.root / (".jd-" + mine + "-9.jdpart3")));
    CHECK(fs::exists(a.root / "sub/.jd-0badf00d-4"));
    CHECK(fs::exists(a.root / ("keepers/.jd-" + mine + "-5/precious.txt")));
    CHECK(fs::exists(a.root / "f.txt"));
}

// A cache entry that cannot be deleted (a folder with something in it, here; a locked file on Windows) is a damaged
// entry that stays: opening the drive must not throw.
TEST(device_a_cache_entry_it_cannot_delete_is_counted_and_opening_goes_on) {
    Rig a("dev_cache_stuck");
    MemStore mem;
    {
        Device d(mem, a.root, a.state, smallReserve());
        writeFile(a.root / "f.txt", randomBytes(1, 100));
        CHECK(d.publish().ok());
    }
    writeFile(a.state / "cache" / "j-notasegment" / "inner", randomBytes(2, 10));
    Device d(mem, a.root, a.state, smallReserve());
    const Status st = d.open();
    CHECK(st.ok());
    CHECK(d.openReport().cacheFilesDamaged > 0);
    CHECK(d.publish().ok());
    CHECK(fs::exists(a.state / "cache" / "j-notasegment" / "inner"));
}

TEST(device_pull_goes_on_past_a_folder_it_may_not_write) {
    Rig a("dev_ro_a"), b("dev_ro_b");
    MemStore mem;
    Device da(mem, a.root, a.state, smallReserve());
    writeFile(a.root / "ro/inside.txt", randomBytes(1, 400));
    writeFile(a.root / "ok1.txt", randomBytes(2, 400));
    writeFile(a.root / "ok2.txt", randomBytes(3, 400));
    CHECK(da.publish().ok());
    fs::create_directories(b.root / "ro");
    fs::permissions(b.root / "ro", fs::perms::owner_read | fs::perms::owner_exec);  // this user may not add to it
    {
        // Where taking the permission away does not stop this user, there is no unwritable folder to test: Windows (it keeps only a
        // read-only attribute on a folder, which never stops a file being made in it) and root. Anywhere else the permission must block
        // the write, so a failure there is a failure, not a skip.
        std::ofstream probe(b.root / "ro" / "probe.tmp");
        const bool stopped = !probe.is_open();
        probe.close();
        std::error_code ec;
        fs::remove(b.root / "ro" / "probe.tmp", ec);
#if defined(_WIN32)
        const bool mustStop = false;
#else
        const bool mustStop = geteuid() != 0;
#endif
        if (mustStop) CHECK(stopped);
        if (!stopped) {
            if (!mustStop) std::printf("  skipped: removing the write permission from a folder does not stop files being made in it here\n");
            fs::permissions(b.root / "ro", fs::perms::owner_all, ec);   // (so the temporary folder can be removed)
            return;
        }
    }
    Device db(mem, b.root, b.state, smallReserve());
    auto g = db.pull();
    CHECK(g.ok());
    if (!g.ok()) std::printf("  pull: %s\n", g.status.message.c_str());
    CHECK_EQ(g.value.fetched, uint64_t(2));
    CHECK_EQ(g.value.failed, uint64_t(1));
    CHECK_EQ(g.value.failures.size(), size_t(1));
    if (g.value.failures.size() == 1) CHECK(g.value.failures[0].path == "ro/inside.txt" && !g.value.failures[0].reason.empty());
    CHECK(fs::exists(b.root / "ok1.txt") && fs::exists(b.root / "ok2.txt"));
    // Once the folder can be written, the next pull brings the file.
    fs::permissions(b.root / "ro", fs::perms::owner_all);
    g = db.pull();
    CHECK(g.ok());
    CHECK_EQ(g.value.fetched, uint64_t(1));
    CHECK(fs::exists(b.root / "ro/inside.txt"));
    // nothing left behind but the files
    for (auto it = fs::recursive_directory_iterator(b.root); it != fs::recursive_directory_iterator(); ++it)
        CHECK(it->path().filename().string().compare(0, 4, ".jd-") != 0);
}

namespace {
// A time well after any file this test has just written, for the device's clock: an entry recorded
// within a moment of its file's change is read again once (the clock of the file system is coarse).
int64_t soon() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() + 10000;
}
// What `touch -r` or a restore from a backup does: the same bytes' length and
// the same modification time, with other contents.
void editKeepingSizeAndTime(const fs::path &p, uint8_t fill) {
    const FileFacts before = fileFacts(p);
    // The change time of a file comes from a coarse kernel clock (4 ms on Linux): an edit within the same tick as the write
    // before it keeps the same change time, and no program can tell it. Let one tick pass, as a person's edit always does.
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    Bytes b = readFile(p);
    for (uint8_t &x : b) x = fill;
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    setModifiedTime(p, before.mtimeMs);
}
}  // namespace

// What a failure report says about a file (the sim prints it when a pull lost a version): the snapshot's record, the disk's
// facts now, and which branch of the trust decision applies.
TEST(device_explains_a_file_by_the_branch_that_trusts_or_doubts_it) {
    Rig a("dev_explain");
    MemStore mem;
    writeFile(a.root / "f.txt", randomBytes(1, 3000));
    Device da(mem, a.root, a.state, smallReserve());
    da.hooks.clock = soon;
    CHECK(da.explainFile("f.txt").find("no entry in the snapshot") != std::string::npos);
    CHECK(da.publish().ok());
    const auto has = [&](const char *what) { return da.explainFile("f.txt").find(what) != std::string::npos; };
    if (fileFacts(a.root / "f.txt").changeNs != 0) {
        CHECK(has("trust decision: trusted"));
        editKeepingSizeAndTime(a.root / "f.txt", 'Z');
        CHECK(has("trust decision: change-time-moved"));
    }
    setNoIdentityForTest(true);
    CHECK(has("trust decision: no-change-time-or-identity"));
    setNoIdentityForTest(false);
    CHECK(has("size 3000"));
    CHECK(da.explainFile("nothing.txt").find("kind 0") != std::string::npos);  // missing, and no entry
}

TEST(device_publish_sees_an_edit_that_keeps_the_size_and_time) {
    Rig a("dev_same_pub");
    MemStore mem;
    Device da(mem, a.root, a.state, smallReserve());
    da.hooks.clock = soon;
    writeFile(a.root / "f.txt", randomBytes(1, 4000));
    writeFile(a.root / "g.txt", randomBytes(2, 4000));
    CHECK(da.publish().ok());
    editKeepingSizeAndTime(a.root / "f.txt", 'Z');
    auto r = da.publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.putsJournaled, uint64_t(1));
    CHECK_EQ(r.value.filesStored, uint64_t(1));
    CHECK_EQ(r.value.filesRechecked, uint64_t(1));  // only the file whose change time moved was read again
    State s = stateOf(mem);
    CHECK(s.files["f.txt"].recipe().pieces[0].fp == fingerprint(readFile(a.root / "f.txt").data(), 4000));
    // and the next round has nothing to do
    r = da.publish();
    CHECK_EQ(r.value.putsJournaled + r.value.filesRechecked, uint64_t(0));
}

TEST(device_pull_waits_for_an_edit_that_keeps_the_size_and_time) {
    for (int deleting = 0; deleting < 2; ++deleting) {
        Rig a(deleting ? "dev_same_pull_del_a" : "dev_same_pull_a"), b(deleting ? "dev_same_pull_del_b" : "dev_same_pull_b");
        MemStore mem;
        Device da(mem, a.root, a.state, smallReserve()), db(mem, b.root, b.state, smallReserve());
        writeFile(a.root / "f.txt", randomBytes(1, 4000));
        writeFile(a.root / "zz-keep.txt", randomBytes(99, 100));  // (a folder that loses its last file is asked about)
        CHECK(da.publish().ok());
        CHECK(db.pull().ok());
        // B's user restores an older copy: other bytes, same size and time. Meanwhile A changes the file.
        editKeepingSizeAndTime(b.root / "f.txt", 'Q');
        const Bytes mine = readFile(b.root / "f.txt");
        if (deleting) fs::remove(a.root / "f.txt");
        else writeFile(a.root / "f.txt", randomBytes(2, 4100));
        CHECK(da.publish().ok());
        auto g = db.pull();
        CHECK(g.ok());
        CHECK_EQ(g.value.waiting, uint64_t(1));
        CHECK_EQ(g.value.fetched + g.value.deleted, uint64_t(0));
        CHECK_EQ(g.value.rechecked, uint64_t(1));
        CHECK(readFile(b.root / "f.txt") == mine);
        // B publishes it as its own change; the drive's rules settle it and nothing is lost
        CHECK(db.publish().ok());
        CHECK(da.pull().ok());
        CHECK(db.pull().ok());
        bool found = false;
        for (auto it = fs::recursive_directory_iterator(b.root); it != fs::recursive_directory_iterator(); ++it)
            if (it->is_regular_file() && readFile(it->path()) == mine) found = true;
        CHECK(found);
    }
}

TEST(device_a_file_modified_just_before_it_was_recorded_is_read_again_until_it_ages) {
    Rig a("dev_racy");
    MemStore mem;
    Device da(mem, a.root, a.state, smallReserve());
    writeFile(a.root / "f.txt", randomBytes(1, 3000));
    const int64_t m = fileFacts(a.root / "f.txt").mtimeMs;
    int64_t now = m + 500;  // half a second after the file was written
    da.hooks.clock = [&]() { return now; };
    auto r = da.publish();
    CHECK_EQ(r.value.putsJournaled, uint64_t(1));
    r = da.publish();  // the record is racy: the file is read again, and found the same
    CHECK(r.ok());
    CHECK_EQ(r.value.filesRechecked, uint64_t(1));
    CHECK_EQ(r.value.putsJournaled, uint64_t(0));
    CHECK_EQ(r.value.storeRequests, uint64_t(0));
    now = std::max(m, fileFacts(a.root / "f.txt").changeNs / 1000000) + 10000;
    r = da.publish();  // still recorded too near the write; the new record is made well after it
    CHECK_EQ(r.value.filesRechecked, uint64_t(1));
    r = da.publish();
    CHECK_EQ(r.value.filesRechecked, uint64_t(0));
    CHECK_EQ(r.value.putsJournaled, uint64_t(0));
}

TEST(device_a_snapshot_from_before_change_times_loads_and_is_checked_once) {
    Rig a("dev_oldsnap");
    MemStore mem;
    {
        Device da(mem, a.root, a.state, smallReserve());
        da.hooks.oldSnapshotFormat = true;  // version 3, before the base of each own put was kept
        writeFile(a.root / "f.txt", randomBytes(1, 3000));
        CHECK(da.publish().ok());
    }
    // Rewrite the snapshot as the previous version wrote it: version byte 2, and no extra fields per file.
    Bytes snap = readFile(a.state / "snapshot");
    CHECK(snap.size() > 32);
    CHECK(snap[6] == 3);
    bool tailZero = snap.size() > 16;
    for (size_t i = snap.size() - 16; tailZero && i < snap.size(); ++i) tailZero = snap[i] == 0;  // no folders recorded
    CHECK(tailZero);
    snap.erase(snap.end() - 16 - 24, snap.end() - 16);
    snap[6] = 2;
    {
        std::ofstream o(a.state / "snapshot", std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char *>(snap.data()), std::streamsize(snap.size()));
    }
    Device db(mem, a.root, a.state, smallReserve());
    db.hooks.clock = soon;
    auto r = db.publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.filesRechecked, uint64_t(1));  // not trusted once
    CHECK_EQ(r.value.putsJournaled, uint64_t(0));
    r = db.publish();
    CHECK_EQ(r.value.filesRechecked, uint64_t(0));
    // a file edited meanwhile, size and time kept, is caught on that first use
    {
        Device dc(mem, a.root, a.state, smallReserve());
        CHECK(dc.publish().ok());
    }
    Bytes again = readFile(a.state / "snapshot");
    snap = again;
    snap.erase(snap.end() - 16 - 24, snap.end() - 16);
    snap[6] = 2;
    {
        std::ofstream o(a.state / "snapshot", std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char *>(snap.data()), std::streamsize(snap.size()));
    }
    editKeepingSizeAndTime(a.root / "f.txt", 'K');
    Device dd(mem, a.root, a.state, smallReserve());
    r = dd.publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.putsJournaled, uint64_t(1));
}

// The file system's change time comes from a coarse clock: an edit that keeps size and
// modification time, within one tick of the moment the entry was recorded, gets the same change time.
TEST(device_an_entry_recorded_within_a_clock_tick_of_the_change_is_read_again) {
    Rig a("dev_racy_ctime");
    MemStore mem;
    Device da(mem, a.root, a.state, smallReserve());
    writeFile(a.root / "f.txt", randomBytes(1, 3000));
    setModifiedTime(a.root / "f.txt", 1700000000000LL);  // old: only the change time is recent
    const int64_t changed = fileFacts(a.root / "f.txt").changeNs / 1000000;
    int64_t now = changed + 5;  // five milliseconds after the change
    da.hooks.clock = [&]() { return now; };
    auto r = da.publish();
    CHECK_EQ(r.value.putsJournaled, uint64_t(1));
    r = da.publish();
    CHECK_EQ(r.value.filesRechecked, uint64_t(1));  // read again, found the same
    CHECK_EQ(r.value.putsJournaled, uint64_t(0));
    now = changed + 10000;
    r = da.publish();
    CHECK_EQ(r.value.filesRechecked, uint64_t(1));  // and recorded again, well after the change
    r = da.publish();
    CHECK_EQ(r.value.filesRechecked, uint64_t(0));
}

// The top folder is a folder too: a listing of it that breaks off leaves most names unseen, and none of them is a delete.
TEST(device_a_top_folder_listing_that_breaks_off_journals_no_deletes) {
    Rig a("dev_top_listing");
    MemStore mem;
    Device da(mem, a.root, a.state, smallReserve());
    for (int i = 0; i < 6; ++i) writeFile(a.root / ("f" + std::to_string(i)), randomBytes(uint64_t(i), 300));
    CHECK(da.publish().ok());
    da.hooks.breakListing = [](const std::string &rel, size_t listed) { return rel.empty() && listed == 1; };
    auto p = da.publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.deletesJournaled, uint64_t(0));
    CHECK(p.value.skipped >= 1);
    da.hooks.breakListing = nullptr;
    p = da.publish();
    CHECK_EQ(p.value.deletesJournaled + p.value.putsJournaled, uint64_t(0));
    CHECK_EQ(stateOf(mem).files.size(), size_t(6));
}

// Names are read in name order, so a listing that breaks off leaves the same names unseen on every file system.
TEST(device_a_listing_that_breaks_off_leaves_the_names_last_in_name_order_unseen) {
    Rig a("dev_listing_order");
    MemStore mem;
    Device da(mem, a.root, a.state, smallReserve());
    for (int i = 11; i >= 0; --i) writeFile(a.root / ("f" + std::string(i < 10 ? "0" : "") + std::to_string(i)), randomBytes(uint64_t(i), 300));
    da.hooks.breakListing = [](const std::string &rel, size_t listed) { return rel.empty() && listed == 3; };
    auto p = da.publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.putsJournaled, uint64_t(3));
    const State s = stateOf(mem);
    CHECK_EQ(s.files.size(), size_t(3));
    for (const char *n : {"f00", "f01", "f02"}) CHECK(s.files.count(n) == 1);
}

// ---- names written by a device: what its puts and deletes replace (docs/format.md, "Heads") ----

namespace {

constexpr int64_t kForgedTime = 1700000000000LL;

DeviceId forgedId(uint8_t n) {
    DeviceId d{};
    d[0] = n;
    return d;
}
Change forgedPut(const std::string &path, const Recipe &r, VersionId base = {}) {
    Change c;
    c.kind = Change::Put;
    c.path = path;
    c.base = base;
    c.recipe = r;
    c.mtimeMs = kForgedTime;
    return c;
}
Change forgedDelete(const std::string &path, VersionId base) {
    Change c;
    c.kind = Change::Delete;
    c.path = path;
    c.base = base;
    return c;
}
VersionId versionOf(const State &s, const std::string &path) {
    auto it = s.files.find(path);
    return it == s.files.end() ? VersionId{} : it->second.version;
}
Recipe recipeOf(const State &s, const std::string &path) {
    auto it = s.files.find(path);
    return it == s.files.end() ? Recipe{} : it->second.recipe();
}
// Every batch of one computer, oldest first.
std::vector<Batch> journalOf(ObjectStore &store, const DeviceId &dev) {
    JournalReader reader(store);
    auto got = reader.readAfter(dev, 0);
    CHECK(got.ok());
    return got.ok() ? got.value : std::vector<Batch>();
}
const Change *changeAt(const std::vector<Batch> &bs, const std::string &path, Change::Kind kind, size_t nth = 0) {
    for (const Batch &b : bs)
        for (const Change &c : b.changes)
            if (c.path == path && c.kind == kind && nth-- == 0) return &c;
    return nullptr;
}
const Change *changeAt(std::vector<Batch> &&, const std::string &, Change::Kind, size_t = 0) = delete;  // would point into a destroyed vector
std::vector<VersionId> idList(std::initializer_list<VersionId> l) { return std::vector<VersionId>(l); }
size_t copiesIn(const State &s) {
    size_t n = 0;
    for (const auto &kv : s.files) n += kv.second.conflictCopy;
    return n;
}

}  // namespace

namespace {
struct NoExecutableFlag {
    NoExecutableFlag() { setNoExecutableFlag(true); }
    ~NoExecutableFlag() { setNoExecutableFlag(false); }
};
bool driveExecutable(MemStore &mem, const std::string &path) {
    State s = stateOf(mem);
    auto it = s.files.find(path);
    CHECK(it != s.files.end());
    return it != s.files.end() && it->second.executable;
}
}  // namespace

TEST(device_edit_on_a_system_with_no_executable_flag_keeps_the_flag) {
    Rig a("dev_noexec_a"), b("dev_noexec_b");
    MemStore mem;
    Device da(mem, a.root, a.state, smallReserve());
    writeFile(a.root / "run.sh", randomBytes(1, 300));
    fs::last_write_time(a.root / "run.sh", fs::file_time_type::clock::now() - std::chrono::hours(5));
    CHECK(da.publish().ok());
    // The flag comes from a computer that has one (a system with none, such as Windows, cannot make an executable file to
    // publish): another computer's journal puts the same bytes, marked executable.
    const State s0 = stateOf(mem);
    JournalWriter w(mem, forgedId(0x77), "Unix");
    w.observe(10);
    Change flagged = forgedPut("run.sh", recipeOf(s0, "run.sh"), versionOf(s0, "run.sh"));
    flagged.executable = true;
    CHECK(w.append({flagged}, kForgedTime).ok());
    CHECK(driveExecutable(mem, "run.sh"));
    {
        NoExecutableFlag none;  // the second computer has no such flag (as on Windows)
        Device db(mem, b.root, b.state, smallReserve());
        CHECK(db.pull().ok());
        CHECK(fs::exists(b.root / "run.sh"));
        // an unchanged file stays unchanged
        auto p = db.publish();
        CHECK(p.ok());
        CHECK_EQ(p.value.putsJournaled, uint64_t(0));
        // an edit there
        writeFile(b.root / "run.sh", randomBytes(2, 350));
        p = db.publish();
        CHECK(p.ok());
        CHECK_EQ(p.value.putsJournaled, uint64_t(1));
        // and a new file at a path nobody had stays a plain file
        writeFile(b.root / "plain.txt", randomBytes(3, 50));
        CHECK(db.publish().ok());
    }
    CHECK(driveExecutable(mem, "run.sh"));
    CHECK(!driveExecutable(mem, "plain.txt"));
    // The first computer gets the edit; if its system has the flag, the file is executable there.
    CHECK(da.pull().ok());
    CHECK_EQ(readFile(a.root / "run.sh").size(), size_t(350));
    if (hasExecutableFlag()) CHECK(fileFacts(a.root / "run.sh").executable);
}

// Case 22: A and C hold X (V). C makes Y (base V) and then R, a restore of X (base Y). D deletes V (base V) without having read
// Y or R, so its delete does not name R, and R stays the shown head on every computer.
TEST(device_a_delete_does_not_beat_a_restore_it_did_not_see) {
    Rig a("dev_d1"), b("dev_d1b");
    MemStore mem;
    const Bytes fBytes = randomBytes(101, 800);
    writeFile(a.root / "f.txt", fBytes);
    writeFile(a.root / "y.txt", randomBytes(102, 700));
    Device da(mem, a.root, a.state, smallReserve());
    CHECK(da.publish().ok());
    const State s0 = stateOf(mem);
    const VersionId v = versionOf(s0, "f.txt");
    const DeviceId other = forgedId(0x77);
    JournalWriter w(mem, other, "C");
    w.observe(10);
    CHECK(w.append({forgedPut("f.txt", recipeOf(s0, "y.txt"), v)}, kForgedTime).ok());
    CHECK(w.append({forgedPut("f.txt", recipeOf(s0, "f.txt"), VersionId{other, 1, 0})}, kForgedTime).ok());
    JournalWriter wd(mem, forgedId(0x88), "D");  // read V, never read C's batches
    wd.observe(100);
    CHECK(wd.append({forgedDelete("f.txt", v)}, kForgedTime).ok());
    const State s = stateOf(mem);
    CHECK(versionOf(s, "f.txt") == (VersionId{other, 2, 0}));
    CHECK(da.pull().ok());
    CHECK(fs::exists(a.root / "f.txt"));
    Device db(mem, b.root, b.state, smallReserve());
    CHECK(db.pull().ok());
    CHECK(fs::exists(b.root / "f.txt"));
    CHECK(readFile(b.root / "f.txt") == fBytes);
}

// Cases 18 and 18d: A takes V to S and A2 (shown). B, offline, made S' (S's bytes, base V; hidden) and now edits or deletes it.
// The edit or delete does not name A2, whose bytes differ from S'.
namespace {
struct Case18 {
    Rig rig;
    MemStore mem;
    Device dev;
    VersionId s1;  // S', this computer's
    DeviceId other = forgedId(0x77);
    explicit Case18(const std::string &name) : rig(name), dev(mem, rig.root, rig.state, smallReserve()) {
        writeFile(rig.root / "f.txt", randomBytes(201, 800));
        writeFile(rig.root / "s.txt", randomBytes(202, 700));
        writeFile(rig.root / "a2.txt", randomBytes(203, 650));
        CHECK(dev.publish().ok());
        const State s0 = stateOf(mem);
        const VersionId v = versionOf(s0, "f.txt");
        writeFile(rig.root / "f.txt", randomBytes(202, 700));  // S's bytes
        CHECK(dev.publish().ok());
        s1 = versionOf(stateOf(mem), "f.txt");
        JournalWriter w(mem, other, "A");
        w.observe(10);
        CHECK(w.append({forgedPut("f.txt", recipeOf(s0, "s.txt"), v)}, kForgedTime).ok());
        CHECK(w.append({forgedPut("f.txt", recipeOf(s0, "a2.txt"), VersionId{other, 1, 0})}, kForgedTime).ok());
    }
};
}  // namespace

TEST(device_an_edit_does_not_supersede_the_head_a_hidden_base_hides) {
    Case18 c("dev_d2");
    writeFile(c.rig.root / "f.txt", randomBytes(204, 900));
    CHECK(c.dev.publish().ok());
    const std::vector<Batch> mine = journalOf(c.mem, c.dev.id());
    const Change *e = changeAt(mine, "f.txt", Change::Put, 2);
    CHECK(e != nullptr);
    if (e) {
        CHECK(e->base == c.s1);
        CHECK(e->replaces.empty());
    }
    const State s = stateOf(c.mem);
    CHECK_EQ(copiesIn(s), size_t(1));  // A2 and the edit are both kept
}

TEST(device_a_delete_does_not_supersede_the_head_a_hidden_base_hides) {
    Case18 c("dev_d2d");
    fs::remove(c.rig.root / "f.txt");
    CHECK(c.dev.publish().ok());
    const std::vector<Batch> mine = journalOf(c.mem, c.dev.id());
    const Change *d = changeAt(mine, "f.txt", Change::Delete);
    CHECK(d != nullptr);
    if (d) {
        CHECK(d->base == c.s1);
        CHECK(d->replaces.empty());
    }
    const State s = stateOf(c.mem);
    CHECK(versionOf(s, "f.txt") == (VersionId{c.other, 2, 0}));  // A2 stays: the file returns to this computer
}

// Case 16: V (shown) and T, a no-base copy of V's bytes from another computer (hidden). The delete names T, so the file is gone.
TEST(device_a_delete_names_the_hidden_twin_it_read) {
    Rig a("dev_d3");
    MemStore mem;
    writeFile(a.root / "f.txt", randomBytes(301, 800));
    writeFile(a.root / "zz-keep.txt", randomBytes(99, 100));  // (a folder that loses its last file is asked about)
    Device da(mem, a.root, a.state, smallReserve());
    CHECK(da.publish().ok());
    const State s0 = stateOf(mem);
    const VersionId v = versionOf(s0, "f.txt");
    const DeviceId other = forgedId(0x77);
    JournalWriter w(mem, other, "B");
    w.observe(10);
    CHECK(w.append({forgedPut("f.txt", recipeOf(s0, "f.txt"))}, kForgedTime).ok());
    fs::remove(a.root / "f.txt");
    CHECK(da.publish().ok());
    const std::vector<Batch> mine = journalOf(mem, da.id());
    const Change *d = changeAt(mine, "f.txt", Change::Delete);
    CHECK(d != nullptr);
    if (d) {
        CHECK(d->base == v);
        CHECK(d->replaces == idList({VersionId{other, 1, 0}}));
    }
    CHECK(stateOf(mem).files.count("f.txt") == 0);
}

// A restore of a deleted path takes the earliest delete head as its base, and is still reported as added.
TEST(device_a_restore_of_a_deleted_path_has_the_earliest_delete_as_base_and_reports_added) {
    Rig a("dev_d4");
    MemStore mem;
    const Bytes x = randomBytes(401, 800);
    writeFile(a.root / "f.txt", x);
    writeFile(a.root / "zz-keep.txt", randomBytes(99, 100));  // (a folder that loses its last file is asked about)
    Device da(mem, a.root, a.state, smallReserve());
    std::vector<std::pair<std::string, Device::Note>> notes;
    da.observer.published = [&](const std::string &path, Device::Note n) { notes.push_back({path, n}); };
    CHECK(da.publish().ok());
    const VersionId v = versionOf(stateOf(mem), "f.txt");
    fs::remove(a.root / "f.txt");
    CHECK(da.publish().ok());
    const DeviceId other = forgedId(0x77);
    JournalWriter w(mem, other, "B");
    w.observe(10);
    CHECK(w.append({forgedDelete("f.txt", v)}, kForgedTime).ok());  // a later delete of the same version
    writeFile(a.root / "f.txt", x);
    notes.clear();
    CHECK(da.publish().ok());
    const std::vector<Batch> mine = journalOf(mem, da.id());
    const Change *c = changeAt(mine, "f.txt", Change::Put, 1);
    CHECK(c != nullptr);
    if (c) {
        CHECK(c->base == (VersionId{da.id(), 2, 0}));  // this computer's delete, the lower key
        CHECK(c->replaces.empty());
    }
    CHECK_EQ(notes.size(), size_t(1));
    if (notes.size() == 1) {
        CHECK(notes[0].first == "f.txt");
        CHECK(notes[0].second == Device::Note::Added);
    }
    const State s = stateOf(mem);
    CHECK(s.files.count("f.txt") == 1);
    CHECK_EQ(copiesIn(s), size_t(0));
    CHECK_EQ(s.files.size(), size_t(2));  // (f.txt and the file that keeps the folder from being emptied)
}

// Three puts name four hidden twins each; with at most 5 ids to a batch, each goes in a batch of its own.
TEST(device_splitter_counts_ids) {
    Rig a("dev_d5");
    MemStore mem;
    for (int i = 1; i <= 3; ++i) writeFile(a.root / ("f" + std::to_string(i) + ".txt"), randomBytes(500 + uint64_t(i), 600));
    Device::Options o = smallReserve();
    o.maxReplacesPerBatch = 5;
    Device da(mem, a.root, a.state, o);
    CHECK(da.publish().ok());
    const State s0 = stateOf(mem);
    const DeviceId other = forgedId(0x77);
    JournalWriter w(mem, other, "B");
    w.observe(10);
    for (int i = 1; i <= 3; ++i)
        for (int j = 0; j < 4; ++j) {
            const std::string f = "f" + std::to_string(i) + ".txt";
            CHECK(w.append({forgedPut(f, recipeOf(s0, f))}, kForgedTime).ok());
        }
    for (int i = 1; i <= 3; ++i) writeFile(a.root / ("f" + std::to_string(i) + ".txt"), randomBytes(600 + uint64_t(i), 650));
    auto r = da.publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.batchesWritten, 3);
    const std::vector<Batch> mine = journalOf(mem, da.id());
    CHECK_EQ(mine.size(), size_t(4));
    size_t named = 0;
    for (size_t i = 1; i < mine.size(); ++i) {
        size_t ids = 0;
        for (const Change &c : mine[i].changes) ids += c.replaces.size();
        CHECK(ids <= 5);
        named += ids;
    }
    CHECK_EQ(named, size_t(12));
}

// The edit of p names a conflict copy K (equal bytes to its base, a lower key); the user also edited K's file, a put at the
// copy's name that sorts before p, so it is written first (one change to a batch). Names are chosen before that batch is
// written: after it K would not be a head and p's edit would name nothing.
TEST(device_names_are_chosen_before_the_first_batch_is_written) {
    Rig a("dev_d6");
    MemStore mem;
    const Bytes b1 = randomBytes(701, 800);
    writeFile(a.root / "z.txt", randomBytes(702, 500));
    writeFile(a.root / "g.txt", randomBytes(703, 600));
    writeFile(a.root / "h.txt", b1);
    Device::Options o = smallReserve();
    o.changesPerBatch = 1;
    Device da(mem, a.root, a.state, o);
    CHECK(da.publish().ok());
    const State s0 = stateOf(mem);
    // this computer's clock goes up, so its f.txt below has a higher key than the two forged puts
    for (const char *n : {"k1.txt", "k2.txt"}) {
        writeFile(a.root / n, randomBytes(706, 300));
        CHECK(da.publish().ok());
    }
    writeFile(a.root / "f.txt", b1);  // this computer's f.txt: K's bytes, no base (nothing shows at f.txt yet)
    CHECK(da.publish().ok());
    const VersionId base{da.id(), journalOf(mem, da.id()).back().sequence, 0};
    const DeviceId other = forgedId(0x77);
    JournalWriter w(mem, other, "B");
    w.observe(base.sequence - 3);  // one change to a batch: this computer's lamport equals its sequence; the forged puts sort below it, above z.txt's
    CHECK(w.append({forgedPut("f.txt", recipeOf(s0, "g.txt"))}, kForgedTime).ok());                              // S0, shown
    CHECK(w.append({forgedPut("f.txt", recipeOf(s0, "h.txt"), versionOf(s0, "z.txt"))}, kForgedTime).ok());      // K, a copy
    writeFile(a.root / "f.txt", randomBytes(704, 900));  // an edit, left unpublished
    CHECK(da.pull().ok());                                 // brings K's file, leaves the edited f.txt alone
    std::string q;
    const State s1 = stateOf(mem);
    for (const auto &kv : s1.files)
        if (kv.second.conflictCopy) q = kv.first;
    CHECK(!q.empty());
    CHECK(q < "f.txt");
    CHECK(fs::exists(a.root / q));
    const Bytes qBytes = randomBytes(705, 750);
    writeFile(a.root / q, qBytes);  // the user's edit of the copy's file
    // what names should be, from the drive as it is before this publish
    DriveState before;
    for (const DeviceId &d : [&] {
             JournalReader r(mem);
             return r.devices().value;
         }())
        for (Batch &bt : journalOf(mem, d)) before.addBatch(std::move(bt));
    Change expect = forgedPut("f.txt", Recipe{}, base);
    chooseNames(before, before.state(), expect);
    CHECK_EQ(expect.replaces.size(), size_t(1));
    auto r = da.publish();
    CHECK(r.ok());
    CHECK_EQ(r.value.batchesWritten, 2);
    const std::vector<Batch> mine = journalOf(mem, da.id());
    const Change *p = changeAt(mine, "f.txt", Change::Put, 1);
    CHECK(p != nullptr);
    if (p) CHECK(p->replaces == expect.replaces);
    const State s = stateOf(mem);
    auto it = s.files.find(q);
    CHECK(it != s.files.end());  // the copy's file survives, as a file of its own
    if (it != s.files.end()) CHECK(!it->second.conflictCopy && it->second.size == qBytes.size());
}

// A computer with no entry for a file whose delete it never read does not put it again: it has no snapshot, so its bytes
// are an older version the drive holds, and it follows the drive: nothing is journaled, and its file goes (the bytes stay
// in History). (Before the doubt marker this was a limit: the put took the delete as its base and the file returned.)
TEST(device_a_stale_rescan_after_a_delete_follows_the_drive_and_does_not_bring_the_file_back) {
    Rig a("dev_d7a"), b("dev_d7b"), b2("dev_d7c");
    MemStore mem;
    writeFile(a.root / "f.txt", randomBytes(801, 800));
    writeFile(a.root / "zz-keep.txt", randomBytes(99, 100));  // (a folder that loses its last file is asked about)
    Device da(mem, a.root, a.state, smallReserve()), db(mem, b.root, b.state, smallReserve());
    CHECK(da.publish().ok());
    CHECK(db.pull().ok());
    CHECK(fs::exists(b.root / "f.txt"));
    fs::remove(a.root / "f.txt");
    CHECK(da.publish().ok());
    const VersionId del = [&] {
        const std::vector<Batch> mine = journalOf(mem, da.id());
        const Change *d = changeAt(mine, "f.txt", Change::Delete);
        CHECK(d != nullptr);
        return VersionId{da.id(), 2, 0};
    }();
    // b's disk still has the file; this computer's state is gone, so it is a new computer that rescans everything
    Device stale(mem, b.root, b2.state, smallReserve());
    CHECK(stale.publish().ok());
    const std::vector<Batch> staleJournal = journalOf(mem, stale.id());
    CHECK(changeAt(staleJournal, "f.txt", Change::Put) == nullptr);
    CHECK(stateOf(mem).files.count("f.txt") == 0);
    CHECK(stale.pull().ok());
    CHECK(!fs::exists(b.root / "f.txt"));
    (void)del;
}

// Whether this disk treats Q.dat and q.dat as one name. Windows and macOS disks do: the test fails there if the probe says otherwise,
// so the clash tests cannot be skipped without anyone seeing. One plain line says which happened (the CI log shows it).
static bool foldsCaseHere(const fs::path &dir, const char *label) {
    std::error_code ec;
    std::ofstream(dir / "case-probe-a") << 'x';
    const bool folds = fs::exists(dir / "CASE-PROBE-A", ec);
    fs::remove(dir / "case-probe-a", ec);
#if defined(_WIN32) || defined(__APPLE__)
    CHECK(folds);
#endif
    std::printf("%s: %s\n", label, folds ? "RAN (disk folds case)" : "SKIPPED (disk keeps case)");
    return folds;
}

// ---- a drive name that this computer's disk cannot hold beside another (a case pair on a disk that ignores letter case)

// Something unexpected in the way (here a folder where the drive has a file) is left alone, and is not a name clash.
TEST(device_a_file_in_the_way_of_a_drive_file_is_not_a_name_clash) {
    Rig a("dev_nc_plain_a"), b("dev_nc_plain_b");
    MemStore mem;
    writeFile(a.root / "x", randomBytes(1, 300));
    fs::last_write_time(a.root / "x", fs::file_time_type::clock::now() - std::chrono::hours(5));
    Device da(mem, a.root, a.state, smallReserve());
    CHECK(da.publish().ok());
    writeFile(b.root / "x/inner.txt", randomBytes(2, 100));
    Device db(mem, b.root, b.state, smallReserve());
    auto r = db.pull();
    CHECK(r.ok());
    if (!r.ok()) return;
    CHECK_EQ(r.value.waiting, uint64_t(1));
    CHECK_EQ(r.value.nameClashTotal, uint64_t(0));
    CHECK(r.value.nameClashes.empty());
}

TEST(device_a_name_that_differs_only_in_case_is_reported_and_nothing_else_changes) {
    Rig a("dev_nc_case_a"), b("dev_nc_case_b");
    if (!foldsCaseHere(a.scratch, "name-clash end-to-end")) return;
    MemStore mem;
    const Bytes first = randomBytes(11, 500);
    writeFile(a.root / "Q.dat", first);
    fs::last_write_time(a.root / "Q.dat", fs::file_time_type::clock::now() - std::chrono::hours(5));
    Device da(mem, a.root, a.state, smallReserve());
    CHECK(da.publish().ok());
    // A computer whose disk tells the two names apart puts a second file under the other spelling.
    const State s0 = stateOf(mem);
    JournalWriter w(mem, forgedId(0x77), "Unix");
    w.observe(10);
    CHECK(w.append({forgedPut("q.dat", recipeOf(s0, "Q.dat"))}, kForgedTime).ok());
    Device db(mem, b.root, b.state, smallReserve());
    std::string clashed, held;
    for (int pass = 0; pass < 2; ++pass) {   // (every pull says it again)
        auto r = db.pull();
        CHECK(r.ok());
        if (!r.ok()) return;
        CHECK_EQ(r.value.waiting, uint64_t(1));
        CHECK_EQ(r.value.nameClashTotal, uint64_t(1));
        CHECK_EQ(r.value.nameClashes.size(), size_t(1));
        if (r.value.nameClashes.size() == 1) {   // (whichever of the two was written first holds the place)
            const NameClash &c = r.value.nameClashes[0];
            CHECK((c.path == "q.dat" && c.held == "Q.dat") || (c.path == "Q.dat" && c.held == "q.dat"));
            clashed = c.path;
            held = c.held;
        }
    }
    CHECK(!clashed.empty() && readFile(b.root / held) == first);
    auto p = db.publish();   // nothing is published because of it
    CHECK(p.ok());
    if (p.ok()) {
        CHECK_EQ(p.value.putsJournaled, uint64_t(0));
        CHECK_EQ(p.value.deletesJournaled, uint64_t(0));
    }
    CHECK_EQ(stateOf(mem).files.count("Q.dat"), size_t(1));
    CHECK_EQ(stateOf(mem).files.count("q.dat"), size_t(1));
    // The other spelling goes from the drive: the clash is gone.
    const State s1 = stateOf(mem);
    CHECK(w.append({forgedDelete(clashed, versionOf(s1, clashed))}, kForgedTime).ok());
    auto r = db.pull();
    CHECK(r.ok());
    if (r.ok()) {
        CHECK_EQ(r.value.nameClashTotal, uint64_t(0));
        CHECK(r.value.nameClashes.empty());
        CHECK_EQ(r.value.waiting, uint64_t(0));
    }
    CHECK(readFile(b.root / held) == first);
    CHECK_EQ(stateOf(mem).files.count(held), size_t(1));
}

// Two folders of the drive whose names differ only in letter case: the second one's files are one clash, at the folder.
TEST(device_a_folder_name_that_differs_only_in_case_is_one_clash_at_the_folder) {
    Rig a("dev_nc_dir_a"), b("dev_nc_dir_b");
    if (!foldsCaseHere(a.scratch, "name-clash folder")) return;
    MemStore mem;
    writeFile(a.root / "Docs/a.txt", randomBytes(21, 400));
    writeFile(a.root / "Docs/b.txt", randomBytes(22, 400));
    fs::last_write_time(a.root / "Docs/a.txt", fs::file_time_type::clock::now() - std::chrono::hours(5));
    fs::last_write_time(a.root / "Docs/b.txt", fs::file_time_type::clock::now() - std::chrono::hours(5));
    Device da(mem, a.root, a.state, smallReserve());
    CHECK(da.publish().ok());
    const State s0 = stateOf(mem);
    JournalWriter w(mem, forgedId(0x77), "Unix");
    w.observe(10);
    CHECK(w.append({forgedPut("docs/a.txt", recipeOf(s0, "Docs/a.txt")), forgedPut("docs/b.txt", recipeOf(s0, "Docs/b.txt"))}, kForgedTime).ok());
    Device db(mem, b.root, b.state, smallReserve());
    auto r = db.pull();
    CHECK(r.ok());
    if (!r.ok()) return;
    CHECK_EQ(r.value.nameClashTotal, uint64_t(1));   // one folder, not one per file
    if (r.value.nameClashes.size() == 1) {
        const NameClash &c = r.value.nameClashes[0];
        CHECK((c.path == "docs" && c.held == "Docs") || (c.path == "Docs" && c.held == "docs"));
    }
    CHECK_EQ(stateOf(mem).files.size(), size_t(4));
}
