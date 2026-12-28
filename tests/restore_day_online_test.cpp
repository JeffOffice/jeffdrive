// Online-only files, restore of the whole folder to a day (design 4.8, S7c): the files that did not exist then and are online-only here are taken out of
// the drive with deleteOnline, a chunk at a time; a stop loses nothing and a resume finishes it.
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <set>
#include "check.h"
#include "device.h"
#include "drivestate.h"
#include "freedindex.h"
#include "history.h"
#include "memstore.h"
#include "pack.h"
#include "platform.h"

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
    Device::Options options;
    std::unique_ptr<Device> dev;
    Node(const fs::path &base, const std::string &name, ObjectStore &s, bool folderChoice, size_t perBatch)
        : root(base / name / "folder"), state(base / name / "state"), store(&s) {
        options.displayName = name;
        options.reserveBytes = 1 << 20;
        options.packTarget = 1 << 20;
        options.folderChoice = folderChoice;
        options.changesPerBatch = perBatch;
        fs::create_directories(root);
        restart();
    }
    void restart() { dev.reset(new Device(*store, root, state, options)); }
    void sync() {
        CHECK(dev->publish().ok());
        CHECK(dev->pull().ok());
    }
};

int64_t g_now = 0;
constexpr int64_t kMoment = 1500000;

size_t deletesBy(ObjectStore &store, const DeviceId &id, size_t *batchesWithDeletes = nullptr) {
    JournalReader reader(store);
    size_t n = 0, batches = 0;
    for (const Batch &b : reader.readAfter(id, 0).value) {
        size_t k = 0;
        for (const Change &c : b.changes) k += c.kind == Change::Delete;
        n += k;
        batches += k != 0;
    }
    if (batchesWithDeletes) *batchesWithDeletes = batches;
    return n;
}

bool deletedListed(Node &n, const std::string &path) {
    History h(*n.dev);
    DeletedCursor cur;
    auto page = h.deleted("", cur, 500);
    CHECK(page.ok());
    for (const DeletedFile &f : page.value.items)
        if (f.path == path) return true;
    return false;
}

const Bytes kPlan = randomBytes(1, 20000);
const Bytes kA = randomBytes(2, 90000);
const Bytes kB = randomBytes(3, 70000);
const Bytes kZ = randomBytes(4, 50000);
const Bytes kNote = randomBytes(5, 3000);

// A keeps everything; B chooses folders and keeps Work. Before the moment only Work/plan.txt existed. After it A wrote Photos/a.bin, Photos/b.bin and
// Photos/z.bin (online-only on B) and Work/new.txt (resident on B).
struct Day {
    fs::path base;
    MemStore mem;
    std::unique_ptr<Node> a, b;
    explicit Day(const std::string &name, size_t perBatch = 50) {
        base = freshDir(name);
        a.reset(new Node(base, "A", mem, false, 50));
        b.reset(new Node(base, "B", mem, true, perBatch));
        for (Node *n : {a.get(), b.get()}) n->dev->hooks.clock = [] { return g_now; };
        g_now = 1000000;
        writeFile(a->root / "Work" / "plan.txt", kPlan);
        a->sync();
        CHECK(b->dev->setPolicy(FolderPolicy::chooseFolders({"Work"})).ok());
        b->sync();
        g_now = 2000000;
        writeFile(a->root / "Photos" / "a.bin", kA);
        writeFile(a->root / "Photos" / "b.bin", kB);
        writeFile(a->root / "Photos" / "z.bin", kZ);
        writeFile(a->root / "Work" / "new.txt", kNote);
        a->sync();
        b->sync();
        for (const char *p : {"Photos/a.bin", "Photos/b.bin", "Photos/z.bin"}) CHECK(b->dev->isOnlineOnly(p));
        CHECK(fs::exists(b->root / "Work" / "new.txt"));
        g_now = 3000000;
    }
    void hooks() { b->dev->hooks.clock = [] { return g_now; }; }
};
}  // namespace

TEST(day_restore_plan_marks_online_only_newer_files_and_never_unsaved) {
    Day d("rday_plan");
    History h(*d.b->dev);
    std::map<std::string, DiffItem> items;
    auto t = h.diffAsOf(kMoment, "", true, [&](const DiffItem &i) { items[i.path] = i; return true; });
    CHECK(t.ok());
    CHECK_EQ(t.value.newerFiles, uint64_t(4));
    CHECK_EQ(t.value.newerOnlineFiles, uint64_t(3));
    CHECK_EQ(t.value.newerUnsavedFiles, uint64_t(0));
    for (const char *p : {"Photos/a.bin", "Photos/b.bin", "Photos/z.bin"}) {
        CHECK(items[p].kind == DiffItem::Newer && items[p].onlineOnly && !items[p].unsaved);
    }
    CHECK(!items["Work/new.txt"].onlineOnly);
}

TEST(day_restore_takes_online_only_newer_files_out_of_the_drive_without_downloading_them) {
    Day d("rday_all");
    Node &b = *d.b;
    History h(*b.dev);
    ApplyOptions ao;
    ao.removeNewer = true;
    std::vector<RestoreOutcome> seen;
    RestoreControl rc;
    rc.onFile = [&](const RestoreOutcome &o) { seen.push_back(o); };
    const uint64_t got0 = b.dev->storeBytesDownloaded();
    FolderRestore f = h.applyAsOf(kMoment, "", ao, rc);
    CHECK(f.status.ok());
    CHECK_EQ(f.movedToDeleted, uint64_t(4));
    CHECK_EQ(f.newerKept, uint64_t(0));
    CHECK_EQ(seen.size(), size_t(4));
    CHECK(b.dev->storeBytesDownloaded() - got0 < 20000);  // (no file of the folder was read: only lists)
    CHECK(!fs::exists(b.root / "Photos"));
    CHECK(!fs::exists(b.root / "Work" / "new.txt"));
    for (const char *p : {"Photos/a.bin", "Photos/b.bin", "Photos/z.bin"}) {
        CHECK(deletedListed(b, p));
        CHECK(!b.dev->isOnlineOnly(p));
    }
    CHECK_EQ(b.dev->onlineList().total, uint64_t(0));
    CHECK(b.dev->publish().ok());   // the resident file's Delete
    d.a->sync();
    CHECK(!fs::exists(d.a->root / "Photos" / "a.bin"));
    CHECK(!fs::exists(d.a->root / "Work" / "new.txt"));
    CHECK(fs::exists(d.a->root / "Work" / "plan.txt"));
    // The bytes are in the drive: Deleted Files brings one back.
    History ha(*d.a->dev);
    CHECK(ha.restoreDeleted("Photos/b.bin").result == RestoreResult::Restored);
    CHECK(readFile(d.a->root / "Photos" / "b.bin") == kB);
}

TEST(day_restore_writes_online_only_deletes_one_batch_at_a_time) {
    Day d("rday_chunks", 2);
    Node &b = *d.b;
    History h(*b.dev);
    ApplyOptions ao;
    ao.removeNewer = true;
    FolderRestore f = h.applyAsOf(kMoment, "", ao);
    CHECK(f.status.ok());
    CHECK_EQ(f.movedToDeleted, uint64_t(4));
    size_t batches = 0;
    const size_t n = deletesBy(d.mem, b.dev->id(), &batches);
    CHECK_EQ(n, size_t(3));        // (the resident file's Delete goes with the next publish)
    CHECK_EQ(batches, size_t(2));  // 3 names, 2 at most to a batch
}

TEST(day_restore_stopped_between_chunks_resumes_after_the_last_durable_name) {
    Day d("rday_resume", 2);
    Node &b = *d.b;
    History h(*b.dev);
    ApplyOptions ao;
    ao.removeNewer = true;
    h.killAt = [](const std::string &where, const std::string &path) { return where == "removing" && path == "Photos/z.bin"; };
    FolderRestore f = h.applyAsOf(kMoment, "", ao);
    CHECK(f.cancelled);
    CHECK(f.resumeInRemovals);
    CHECK_EQ(f.resumeAfter, std::string("Photos/b.bin"));   // a.bin and b.bin are one durable batch
    CHECK_EQ(f.movedToDeleted, uint64_t(2));
    CHECK_EQ(deletesBy(d.mem, b.dev->id()), size_t(2));
    CHECK(b.dev->isOnlineOnly("Photos/z.bin"));
    b.restart();
    History again(*b.dev);
    ApplyOptions rest = ao;
    rest.after = f.resumeAfter;
    rest.afterInRemovals = f.resumeInRemovals;
    FolderRestore g = again.applyAsOf(kMoment, "", rest);
    CHECK(g.status.ok() && !g.cancelled);
    CHECK_EQ(g.movedToDeleted, uint64_t(2));   // z.bin and the resident new.txt
    CHECK_EQ(deletesBy(d.mem, b.dev->id()), size_t(3));
    CHECK(!b.dev->isOnlineOnly("Photos/z.bin"));
    CHECK(deletedListed(b, "Photos/z.bin"));
}

TEST(day_restore_resume_point_does_not_pass_an_online_only_name_that_is_not_durable) {
    Day d("rday_pending");
    Node &b = *d.b;
    History h(*b.dev);
    ApplyOptions ao;
    ao.removeNewer = true;
    // The chunk (all three online-only names) is still waiting when the resident file is reached: a stop there has written nothing.
    h.killAt = [](const std::string &where, const std::string &path) { return where == "removing" && path == "Work/new.txt"; };
    FolderRestore f = h.applyAsOf(kMoment, "", ao);
    CHECK(f.cancelled);
    CHECK_EQ(f.resumeAfter, std::string());
    CHECK_EQ(deletesBy(d.mem, b.dev->id()), size_t(0));
    b.restart();
    History again(*b.dev);
    ApplyOptions rest = ao;
    rest.after = f.resumeAfter;
    rest.afterInRemovals = f.resumeInRemovals;
    FolderRestore g = again.applyAsOf(kMoment, "", rest);
    CHECK(g.status.ok() && !g.cancelled);
    CHECK_EQ(g.movedToDeleted, uint64_t(4));
    CHECK(!b.dev->isOnlineOnly("Photos/a.bin") && deletedListed(b, "Photos/a.bin"));
}

TEST(day_restore_killed_around_a_chunk_s_batch_loses_nothing_and_writes_each_delete_once) {
    for (int where = 0; where < 2; ++where) {
        Day d(where == 0 ? "rday_killbefore" : "rday_killafter", 2);
        Node &b = *d.b;
        int calls = 0;
        if (where == 0) b.dev->hooks.beforeDeleteOnlineBatch = [&] { return ++calls == 2; };
        else b.dev->hooks.afterDeleteOnlineBatch = [&] { return ++calls == 1; };
        History h(*b.dev);
        ApplyOptions ao;
        ao.removeNewer = true;
        FolderRestore f = h.applyAsOf(kMoment, "", ao);
        CHECK(f.cancelled);
        CHECK(!f.status.ok());
        b.restart();
        CHECK(b.dev->open().ok());
        History again(*b.dev);
        FolderRestore g = again.applyAsOf(kMoment, "", ao);
        CHECK(g.status.ok() && !g.cancelled);
        for (const char *p : {"Photos/a.bin", "Photos/b.bin", "Photos/z.bin"}) {
            CHECK(!b.dev->isOnlineOnly(p));
            CHECK(deletedListed(b, p));
        }
        CHECK_EQ(deletesBy(d.mem, b.dev->id()), size_t(3));   // none twice, none lost
        d.a->sync();
        CHECK(!fs::exists(d.a->root / "Photos" / "a.bin"));
        CHECK(!fs::exists(d.a->root / "Photos" / "z.bin"));
    }
}

TEST(day_restore_leaves_a_name_whose_head_another_computer_changed_after_the_plan_and_says_so) {
    Day d("rday_moved");
    Node &b = *d.b;
    History h(*b.dev);
    ApplyOptions ao;
    ao.removeNewer = true;
    // The head of Photos/b.bin changes on the drive after B's last look: B's apply reads the drive again (deleteOnline) and finds the version it listed is not the head.
    g_now = 2500000;
    writeFile(d.a->root / "Photos" / "b.bin", randomBytes(9, 60000));
    CHECK(d.a->dev->publish().ok());
    FolderRestore f = h.applyAsOf(kMoment, "", ao);
    CHECK(f.status.ok());
    CHECK_EQ(f.newerKept, uint64_t(1));
    CHECK_EQ(f.movedToDeleted, uint64_t(3));
    CHECK(!deletedListed(b, "Photos/b.bin"));   // still the drive's file, with the other computer's edit
    CHECK(deletedListed(b, "Photos/a.bin"));
    // Whatever happened to b.bin, its newest bytes are in the drive: either deleted from them or still the head.
    JournalReader reader(d.mem);
    bool headIsNew = false;
    for (const Batch &bt : reader.readAfter(d.a->dev->id(), 0).value)
        for (const Change &c : bt.changes) headIsNew = headIsNew || (c.kind == Change::Put && c.path == "Photos/b.bin" && !c.base.none());
    CHECK(headIsNew);
}
