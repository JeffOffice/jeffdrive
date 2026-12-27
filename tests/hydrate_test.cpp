// Online-only files, hydrate and the placement write-ahead (design 4.7, 4.4 "H write-ahead", 9): a file the person opens is brought by the pull's own
// steps; with oo() every group's H lines are in the index of the reserved folder, flushed, before its first rename; a crash after the lines, or
// after a rename with the state folder rewound, loses no file and makes no stale put; a held folder refuses; with oo() false nothing is written.
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <set>
#include "check.h"
#include "device.h"
#include "drivestate.h"
#include "freedindex.h"
#include "memstore.h"
#include "pack.h"
#include "platform.h"

namespace jd {
struct DeviceHydrateAccess {
    static bool hasEntry(Device &d, const std::string &p) { return d.snap_.files.count(p) != 0; }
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
    Device::Options options;
    std::unique_ptr<Device> dev;
    Node(const fs::path &base, const std::string &name, ObjectStore &s, bool folderChoice = false)
        : root(base / name / "folder"), state(base / name / "state"), store(&s) {
        options.displayName = name;
        options.reserveBytes = 1 << 20;
        options.packTarget = 1 << 20;
        options.folderChoice = folderChoice;
        fs::create_directories(root);
        restart();
    }
    void restart() { dev.reset(new Device(*store, root, state, options)); }
    PullSummary sync() {
        auto p = dev->publish();
        CHECK(p.ok());
        auto g = dev->pull();
        CHECK(g.ok());
        return g.value;
    }
};

std::vector<SpareLine> indexOf(Node &n) { return readFreedIndex(freedIndexPath(n.root, n.dev->id())).lines; }

// The newest line of the path (0: none).
char newestKind(Node &n, const std::string &path) {
    char k = 0;
    for (const SpareLine &l : indexOf(n))
        if (l.path == path && l.kind != 'R') k = l.kind;
    return k;
}

size_t ownPuts(ObjectStore &store, const DeviceId &id) {
    JournalReader reader(store);
    size_t n = 0;
    for (const Batch &b : reader.readAfter(id, 0).value)
        for (const Change &c : b.changes) n += c.kind == Change::Put;
    return n;
}

const Bytes kPlan = randomBytes(1, 20000);
const Bytes kBig = randomBytes(2, 300000);
const Bytes kNew = randomBytes(3, 40000);
const Bytes kOther = randomBytes(4, 5000);

// A on a keep-everything computer with Work/plan.txt and Photos/big.bin; B chooses folders, keeps Work, and has pulled: Photos/big.bin is online-only.
struct Pair {
    fs::path base;
    MemStore mem;
    std::unique_ptr<Node> a, b;
    explicit Pair(const std::string &name) {
        base = freshDir(name);
        a.reset(new Node(base, "A", mem));
        writeFile(a->root / "Work" / "plan.txt", kPlan);
        writeFile(a->root / "Photos" / "big.bin", kBig);
        a->sync();
        b.reset(new Node(base, "B", mem, true));
        CHECK(b->dev->setPolicy(FolderPolicy::chooseFolders({"Work"})).ok());
        b->sync();
        CHECK(!fs::exists(b->root / "Photos" / "big.bin"));
    }
};

}  // namespace

TEST(hydrate_brings_an_online_only_file_and_it_stays_current) {
    Pair p("hydrate_basic");
    auto r = p.b->dev->hydrate({"Photos/big.bin"});
    CHECK(r.ok());
    CHECK(r.value.refused.empty());
    CHECK_EQ(r.value.hydrated, uint64_t(1));
    CHECK(readFile(p.b->root / "Photos" / "big.bin") == kBig);
    CHECK_EQ(p.b->dev->onlineList().total, uint64_t(0));
    CHECK(DeviceHydrateAccess::hasEntry(*p.b->dev, "Photos/big.bin"));
    // Placed by the pull's steps: nothing to publish, and a later edit by A arrives as for any resident file.
    auto pub = p.b->dev->publish();
    CHECK(pub.ok() && pub.value.batchesWritten == 0);
    writeFile(p.a->root / "Photos" / "big.bin", kNew);
    p.a->sync();
    p.b->sync();
    CHECK(readFile(p.b->root / "Photos" / "big.bin") == kNew);
}

TEST(hydrate_brings_only_the_asked_files_of_the_online_ones) {
    Pair p("hydrate_only_asked");
    writeFile(p.a->root / "Photos" / "two.bin", kOther);
    p.a->sync();
    p.b->sync();
    CHECK_EQ(p.b->dev->onlineList().total, uint64_t(2));
    auto r = p.b->dev->hydrate({"Photos/two.bin", "Photos/nothing-like-it.bin"});
    CHECK(r.ok());
    CHECK_EQ(r.value.hydrated, uint64_t(1));
    CHECK(fs::exists(p.b->root / "Photos" / "two.bin"));
    CHECK(!fs::exists(p.b->root / "Photos" / "big.bin"));
    CHECK_EQ(p.b->dev->onlineList().total, uint64_t(1));
    CHECK(r.value.onlineOnly == 1);  // (the other one is still held back)
}

TEST(hydrate_writes_the_h_line_and_flushes_it_before_the_first_rename) {
    Pair p("hydrate_h_first");
    Node &b = *p.b;
    bool seen = false, lineThere = false, fileThere = true;
    b.dev->hooks.beforeRename = [&](const std::string &path) {
        if (path != "Photos/big.bin") return;
        seen = true;
        fileThere = fs::exists(b.root / "Photos" / "big.bin");
        for (const SpareLine &l : readFreedIndex(freedIndexPath(b.root, b.dev->id())).lines)
            if (l.kind == 'H' && l.path == path && l.size == kBig.size() && l.mtimeMs != 0) lineThere = true;
    };
    CHECK(b.dev->hydrate({"Photos/big.bin"}).ok());
    CHECK(seen);
    CHECK(lineThere);
    CHECK(!fileThere);
    // The line names the version the drive has.
    SpareLine h;
    for (const SpareLine &l : indexOf(b))
        if (l.kind == 'H') h = l;
    CHECK(h.kind == 'H');
    CHECK_EQ(h.path, std::string("Photos/big.bin"));
    CHECK(h.mtimeMs == fileFacts(b.root / "Photos" / "big.bin").mtimeMs);
    // state/placing is written as before, too (two records).
    CHECK(h.version.device == p.a->dev->id());
}

TEST(hydrate_a_pull_of_a_kept_folder_writes_h_lines_too) {
    Pair p("hydrate_pull_h");
    writeFile(p.a->root / "Work" / "more.txt", kOther);
    p.a->sync();
    p.b->sync();
    CHECK(fs::exists(p.b->root / "Work" / "more.txt"));
    CHECK_EQ(newestKind(*p.b, "Work/more.txt"), 'H');  // (written before the rename, settled at the next open)
    p.b->restart();
    CHECK(p.b->dev->open().ok());
    CHECK_EQ(newestKind(*p.b, "Work/more.txt"), 'C');
}

TEST(hydrate_killed_after_the_h_line_places_nothing_and_a_new_try_works) {
    Pair p("hydrate_kill_h");
    Node &b = *p.b;
    b.dev->hooks.afterHLine = [] { return true; };
    auto r = b.dev->hydrate({"Photos/big.bin"});
    CHECK(!r.ok());
    CHECK_EQ(newestKind(b, "Photos/big.bin"), 'H');
    CHECK(!fs::exists(b.root / "Photos" / "big.bin"));
    b.restart();
    CHECK(b.dev->open().ok());
    CHECK(!DeviceHydrateAccess::hasEntry(*b.dev, "Photos/big.bin"));
    CHECK_EQ(newestKind(b, "Photos/big.bin"), 'C');  // the line is dropped: nothing was placed
    CHECK_EQ(b.dev->onlineList().total, uint64_t(1));
    CHECK(b.dev->hydrate({"Photos/big.bin"}).ok());
    CHECK(readFile(b.root / "Photos" / "big.bin") == kBig);
}

// Killed right after the first rename, and the state folder is the one from before the pull: no `placing`, no snapshot of the file. The index
// is in the data folder; it alone says what was placed. The drive's version has moved on meanwhile: a file taken for a person's new one would
// be put with no base and replace the new version.
TEST(hydrate_killed_after_the_rename_with_the_state_folder_rewound_loses_nothing_and_puts_nothing) {
    Pair p("hydrate_kill_rename");
    Node &b = *p.b;
    const fs::path old = p.base / "B" / "state-before";
    fs::copy(b.state, old, fs::copy_options::recursive);
    b.dev->hooks.afterDiskChange = [](const std::string &) { return true; };
    CHECK(!b.dev->hydrate({"Photos/big.bin"}).ok());
    CHECK(fs::exists(b.root / "Photos" / "big.bin"));
    b.dev.reset();
    fs::remove_all(b.state);
    fs::copy(old, b.state, fs::copy_options::recursive);  // the state folder rewound
    CHECK(!fs::exists(b.state / "placing"));
    writeFile(p.a->root / "Photos" / "big.bin", kNew);    // the drive moves on
    p.a->sync();
    b.restart();
    CHECK(b.dev->open().ok());
    CHECK(DeviceHydrateAccess::hasEntry(*b.dev, "Photos/big.bin"));  // made from the H line: the file is the drive's old version, never a new one
    CHECK_EQ(newestKind(b, "Photos/big.bin"), 'C');
    b.sync();
    CHECK_EQ(ownPuts(p.mem, b.dev->id()), size_t(0));
    CHECK(readFile(b.root / "Photos" / "big.bin") == kNew);
}

TEST(hydrate_an_h_line_does_not_replace_the_entry_of_a_left_out_name_the_drive_then_deleted) {
    Pair p("hydrate_h_parked");
    Node &b = *p.b;
    const std::string path = "Work/more.txt";
    const Bytes mine = randomBytes(7, kOther.size());  // the same size as the drive's file
    writeFile(p.a->root / path, kOther);
    p.a->sync();
    b.sync();
    CHECK_EQ(newestKind(b, path), 'H');  // (settled at the next open, which comes below)
    // A person changes the file in place and keeps its size and time: the H line's facts still fit it.
    const int64_t mtime = fileFacts(b.root / path).mtimeMs;
    {
        std::ofstream o(b.root / path, std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char *>(mine.data()), std::streamsize(mine.size()));
    }
    setModifiedTime(b.root / path, mtime);
    b.sync();  // journals the edit; the entry is B's own version
    p.a->sync();
    CHECK(readFile(p.a->root / path) == mine);
    b.dev->setLeaveOut({"more.txt"});
    b.sync();  // the entry is set aside
    CHECK(fs::remove(p.a->root / path));
    p.a->sync();
    b.sync();  // left out: the drive's delete does nothing here
    CHECK(readFile(b.root / path) == mine);
    b.options.leaveOut = {"more.txt"};
    b.restart();
    CHECK(b.dev->open().ok());  // the H line of the first pull still stands; its version is the one the edit replaced
    b.sync();  // the name is still left out
    CHECK(readFile(b.root / path) == mine);
    b.dev->setLeaveOut({});
    const size_t before = ownPuts(p.mem, b.dev->id());
    b.sync();
    p.a->sync();
    b.sync();
    // B never changed the file after its own edit, so the drive's delete stands: nothing is put back.
    CHECK_EQ(ownPuts(p.mem, b.dev->id()), before);
    CHECK(!fs::exists(b.root / path));
    CHECK(!fs::exists(p.a->root / path));
}

TEST(hydrate_an_h_line_without_its_facts_is_dropped_and_a_persons_file_is_left_alone) {
    Pair p("hydrate_h_dropped");
    Node &b = *p.b;
    const DeviceId id = b.dev->id();
    b.dev.reset();
    writeFile(b.root / "Photos" / "big.bin", kOther);  // the person's own file at the name
    SpareLine h;
    h.kind = 'H';
    h.atMs = 1700000100000;
    h.path = "Photos/big.bin";
    h.version.device = p.a->dev->id();
    h.version.sequence = 1;
    h.size = kBig.size();
    h.mtimeMs = 1700000000000;
    CHECK(appendFreedIndex(b.root, id, {h}).ok());
    b.restart();
    CHECK(b.dev->open().ok());
    CHECK(!DeviceHydrateAccess::hasEntry(*b.dev, "Photos/big.bin"));
    CHECK_EQ(newestKind(b, "Photos/big.bin"), 'C');
    CHECK(readFile(b.root / "Photos" / "big.bin") == kOther);
}

TEST(hydrate_a_taken_name_waits_and_its_h_line_is_cancelled) {
    Pair p("hydrate_name_taken");
    Node &b = *p.b;
    // A person's file takes the name after the pull's first look and before the rename (the group is skipped for it).
    b.dev->hooks.beforeRename = [&](const std::string &path) { writeFile(b.root / path, kOther); };
    auto r = b.dev->hydrate({"Photos/big.bin"});
    CHECK(r.ok());
    CHECK_EQ(r.value.hydrated, uint64_t(0));
    CHECK(readFile(b.root / "Photos" / "big.bin") == kOther);
    CHECK_EQ(newestKind(b, "Photos/big.bin"), 'C');
}

TEST(hydrate_is_refused_while_the_folder_is_held_and_pull_says_why) {
    Pair p("hydrate_held");
    Node &b = *p.b;
    const size_t linesBefore = indexOf(b).size();
    fs::remove(b.root / "Work" / "plan.txt");  // the folder is empty where files are recorded
    auto r = b.dev->hydrate({"Photos/big.bin"});
    CHECK(r.ok());
    CHECK(r.value.held);
    CHECK(!r.value.refused.empty());
    CHECK_EQ(r.value.hydrated, uint64_t(0));
    CHECK(!fs::exists(b.root / "Photos"));
    CHECK_EQ(indexOf(b).size(), linesBefore);
    auto g = b.dev->pull();
    CHECK(g.ok() && g.value.held);
    CHECK(!g.value.refused.empty());
}

TEST(hydrate_a_left_out_name_is_not_brought_and_is_listed) {
    Pair p("hydrate_leftout");
    Node &b = *p.b;
    b.dev->setLeaveOut({"*.bin"});
    auto r = b.dev->hydrate({"Photos/big.bin"});
    CHECK(r.ok());
    CHECK_EQ(r.value.hydrated, uint64_t(0));
    CHECK(r.value.hydrateLeftOut == std::vector<std::string>{"Photos/big.bin"});
    CHECK(!fs::exists(b.root / "Photos" / "big.bin"));
}

TEST(hydrate_with_the_feature_off_is_refused_and_a_pull_writes_no_h_line_and_no_folder) {
    fs::path base = freshDir("hydrate_off");
    MemStore mem;
    Node a(base, "A", mem);
    writeFile(a.root / "Work" / "plan.txt", kPlan);
    writeFile(a.root / "Photos" / "big.bin", kBig);
    a.sync();
    Node b(base, "B", mem, true);  // may choose folders, and has not
    CHECK(!b.dev->oo());
    b.sync();
    CHECK(readFile(b.root / "Photos" / "big.bin") == kBig);
    CHECK(!b.dev->oo());
    CHECK(!fs::exists(freedFolder(b.root)));
    CHECK(!fs::exists(freedIndexPath(b.root, b.dev->id())));
    auto r = b.dev->hydrate({"Photos/big.bin"});
    CHECK(r.ok());
    CHECK(!r.value.refused.empty());
    CHECK_EQ(r.value.hydrated, uint64_t(0));
    CHECK(!fs::exists(freedFolder(b.root)));
}
